/*
 * ps5_shim_host.c - host harness for the PS5 entry shims, the staged bring-up and the PS5 import/ABI tables.
 *
 * Built for firmware-table-aware staged cores:
 *   PS5_CORE_STAGES=1 validates through INIT; PS5_CORE_STAGES=2 covers BOOT/HALT.
 *   Both variants compile the real core/entry (entry.S, blob_header.c, keep.c, vec.c, ctl.c),
 *                   the real vec_build.c, the real log ring (host_log.c, host_str.c), ps5_stage.c, ps5_tables.c and the shims,
 *                   over a fake kernel: td -> proc -> sysentvec -> table as plain structs, filled with the 10.60 offsets.
 * The rest of the core (BOOT, host layer, processes) is replaced by stubs that fail the test if they run.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "ps5_abi.h"

static int checks, failures;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b); checks++; \
    if (_a != _b) { failures++; printf("FAIL %s:%d: %s == %s (%#llx != %#llx)\n", __FILE__, __LINE__, #a, #b, _a, _b); } } while (0)

int ps5_init(const struct ps5_module_ctx *ctx, unsigned long a, unsigned long b);
int ps5_dispatch(const struct ps5_module_ctx *ctx, unsigned op, void *td, const unsigned long long *uap);

#define TD_BYTES 0x800

#include "lkl_keep.h"
#include "lkl_host.h"
#include "ps5_tables.h"
#include "ps5_fw_golden.h"

#define PS5_TD_RETVAL0 ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_RETVAL)
#define PS5_TD_RETVAL1 (PS5_TD_RETVAL0 + sizeof(unsigned long long))
#define PS5_TD_PROC ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC)
#define PS5_PROC_SYSENT ps5_fw(PS5_FW_KABI_OFFSET_PROC_P_SYSENT)
#define PS5_SV_FETCH ps5_fw(PS5_FW_KABI_OFFSET_SYSENTVEC_SV_FETCH_SYSCALL_ARGS)
#define PS5_TEXT_FETCH_RAW ps5_fw(PS5_FW_PS5_FUNC_FETCH_SYSCALL_ARGS)
#define PS5_TEXT_FETCH_THUNK ps5_fw(PS5_FW_PS5_FUNC_FETCH_SYSCALL_ARGS_THUNK)
#define PS5_RAW_DMEM_UNITS ps5_fw(PS5_FW_PS5_DATA_DMEM_UNITS)
#define PS5_RAW_DMEM_AVAILABLE ps5_fw(PS5_FW_PS5_FUNC_DMEM_AVAILABLE)
#define PS5_RAW_DMAP_PML4_IDX ps5_fw(PS5_FW_PS5_DATA_DMAP_PML4_IDX)
#define PS5_RAW_DMAP_PDP_IDX ps5_fw(PS5_FW_PS5_DATA_DMAP_PDP_IDX)
#define PS5_DMEM_UNIT_STRIDE ps5_fw(PS5_FW_PS5_CONST_DMEM_UNIT_STRIDE)
#define PS5_DMEM_NUNITS ps5_fw(PS5_FW_PS5_CONST_DMEM_NUNITS)


typedef lkl_u16 u16;
typedef lkl_u64 u64;
#include "host_log_layout.h"

int lkl_blob_ctl(void *td, unsigned op, void *arg, unsigned cf);
int lkl_ctl_entry(void *td, struct lkl_sys_ctl_args *uap);
extern volatile ps5_u32 ps5_sealed;
extern volatile ps5_u32 ps5_fini_partial;
int lkl_target_boot_blocked(void);
extern struct lkl_log_ring lkl_core_log;

/* ---- stubs for the parts of the core the staged bring-up must not reach ---- */
void *ps5_host_curthread;                      /* %gs:0 stand-in for ps5_adapt.c */
extern int ps5_stub_called;                     /* tests/ps5_shim_stubs.c: bumped by every stub of BOOT/host/process code */
#define stub_called ps5_stub_called
/* Stage-1/2 link the real PS5 RAM and ctl code, but never start a guest. */
struct lkl_host_operations lkl_core_host_ops = {
    .mem_alloc = malloc,
    .mem_free = free,
};
int (*lkl_win_phys_hook)(lkl_u64 addr, lkl_u32 prot, lkl_u64 *pa);
lkl_u64 lkl_host_gpu_guest_bytes;        /* core/host/host.c: ps5_ram.c releases no guest RAM while the GPU server may map some (no GPU device in the staged bring-up) */
lkl_u32 lkl_host_donor_exiting;          /* core/host/host.c: set by ps5_exit.c while the controller's exit waits for HALT */
int lkl_win_is_phys(lkl_u64 addr) { (void)addr; return 0; }
void lkl_core_sync_dead(void) {}
void lkl_core_ctl_mark(int on) { (void)on; }
void lkl_core_counts(struct lkl_core_counts *c)         /* the real one sums the host layer's registrations; here the test sets them */
{
    memset(c, 0, sizeof(*c));
    c->nproc_vec = lkl_keep.life[LKL_LIFE_PROC_VEC];
    c->nkthread = lkl_keep.life[LKL_LIFE_KTHREAD];
    c->ncallout = lkl_keep.life[LKL_LIFE_CALLOUT];
    c->nupcall = lkl_keep.life[LKL_LIFE_UPCALL];
}
void lkl_guard_report(void) {}
void lkl_host_dead(lkl_u32 r) { (void)r; stub_called++; abort(); }
void lkl_host_dead_nounwind(lkl_u32 r) { (void)r; stub_called++; }

/* Scripted fakes of the core's BOOT/HALT/host code for the stage-3 and FINI tests.  Every call still bumps stub_called: the stage <= 2 tests assert it stayed zero. */
static int fake_fail_n;                  /* the next N halt/drain calls fail with EBUSY: a guest that does not stop at once */
static int fake_boot_err, fake_boot_dead, fake_boot_calls, fake_halt_err, fake_halt_calls, fake_halt_boot_calls, fake_teardown_calls, fake_leave_err, fake_leave_calls;
static lkl_u32 fake_halt_timeout, fake_bound, fake_bound_in_halt, fake_leave_timeout;
static lkl_u64 fake_boot_ram;
static lkl_u32 fake_boot_flags, fake_boot_ndisks, fake_boot_netdev;
static int fake_order[16], fake_norder;
#define ORDER(x) do { if (fake_norder < 16) fake_order[fake_norder++] = (x); } while (0)
enum { O_BOOT = 1, O_HALT, O_HALT_BOOT, O_TEARDOWN, O_LEAVE, O_PROC, O_PREP, O_LAD };
#include "ps5_proctest.h"
#include "ps5_blkprobe.h"
#include "ps5_exit.h"
static ps5_u32 fake_blkprobe_result;
static int fake_blkprobe_calls;
ps5_u32 ps5_blkprobe(void *td_) { (void)td_; stub_called++; fake_blkprobe_calls++; return fake_blkprobe_result; }
static ps5_u32 fake_proctest_result;
static int fake_proctest_calls;
static int fake_proctest_noreap;
ps5_u32 ps5_proctest(void *td_, int noreap) { (void)td_; fake_proctest_noreap = noreap; stub_called++; fake_proctest_calls++; ORDER(O_PROC); return fake_proctest_result; }
#include "ps5_epladder.h"
static ps5_u32 fake_epladder_result;
static int fake_epladder_calls, fake_epladder_prepared;
static unsigned fake_epladder_rung;
static unsigned long long fake_epladder_text;
ps5_u32 ps5_epladder(void *td_, unsigned rung) { (void)td_; stub_called++; fake_epladder_calls++; fake_epladder_rung = rung; fake_epladder_prepared = (int)lkl_keep.prepared; ORDER(O_LAD); return fake_epladder_result; }
void ps5_epladder_bases(const struct ps5_bases *b) { fake_epladder_text = b->text; }
#include "ps5_netprobe.h"
#include "ps5_cfi.h"
static ps5_u32 fake_netprobe_result;
static int fake_netprobe_calls, fake_netprobe_prepared;
static unsigned long long fake_netprobe_upcall_thunk;
ps5_u32 ps5_netprobe(void *td_) { (void)td_; stub_called++; fake_netprobe_calls++; fake_netprobe_prepared = (int)lkl_keep.prepared; fake_netprobe_upcall_thunk = ps5_cfi_thunk(PS5_ROUTE_UPCALL); return fake_netprobe_result; }
void ps5_hwdiag_report(const char *why) { (void)why; }              /* ps5_hwdiag.c executes RDMSR: real hardware only (host test: tests/ps5_hwdiag_host.py) */

static int fake_prepare_err, fake_prepare_calls;
static lkl_u32 fake_donor_exiting_in_teardown;
int lkl_core_prepare(void *td, void *arg, unsigned cf)
{
    (void)td; (void)arg; (void)cf;
    stub_called++; fake_prepare_calls++; ORDER(O_PREP);
    if (fake_prepare_err)
        return fake_prepare_err;
    lkl_keep.prepared = 1;
    lkl_keep.host_up = 1;
    return 0;
}

int lkl_core_boot(void *td, void *arg, unsigned cf)
{
    const struct lkl_ctl_boot_args *a = arg;

    (void)td; (void)cf;
    stub_called++; fake_boot_calls++; ORDER(O_BOOT);
    fake_boot_ram = a->ram_bytes; fake_boot_flags = a->flags; fake_boot_ndisks = a->ndisks; fake_boot_netdev = a->netdev;
    lkl_keep.booted = 1;
    if (fake_boot_err) {
        if (fake_boot_dead)
            lkl_st32(&lkl_keep.state, LKL_STATE_DEAD);
        else
            lkl_keep.booted = 0;                        /* an early failure releases the claim and stays BOOTING */
        return fake_boot_err;
    }
    lkl_st32(&lkl_keep.state, LKL_STATE_RUNNING);
    return 0;
}
int lkl_core_halt(void *td, lkl_u32 timeout_ms)
{
    (void)td;
    stub_called++; fake_halt_calls++; ORDER(O_HALT);
    fake_halt_timeout = timeout_ms;
    fake_bound_in_halt = fake_bound;
    if (fake_halt_err)
        return fake_halt_err;
    lkl_st32(&lkl_keep.state, LKL_STATE_HALTED);
    return 0;
}
int lkl_core_halt_boot(lkl_u32 timeout_ms)
{
    stub_called++; fake_halt_boot_calls++; ORDER(O_HALT_BOOT);
    fake_halt_timeout = timeout_ms;
    if (fake_fail_n > 0) {
        fake_fail_n--;
        return LKL_EBUSY;
    }
    return fake_halt_err;
}
static lkl_u32 fake_storage_calls, fake_storage_cmd, fake_storage_dead, fake_storage_err;
int lkl_core_storage(lkl_u32 cmd, lkl_u32 timeout_ms)
{
    (void)timeout_ms;
    fake_storage_calls++;
    fake_storage_cmd = cmd;
    fake_storage_dead = lkl_keep.dead_reason;
    return fake_storage_err;
}
int lkl_core_storage_ctl(lkl_u32 cmd, lkl_u32 timeout_ms) { (void)cmd; (void)timeout_ms; return 0; }
int lkl_core_teardown(lkl_u32 timeout_ms)
{
    stub_called++; fake_teardown_calls++; ORDER(O_TEARDOWN);
    fake_donor_exiting_in_teardown = lkl_host_donor_exiting;
    fake_halt_timeout = timeout_ms;
    if (fake_fail_n > 0) {
        fake_fail_n--;
        return LKL_EBUSY;
    }
    return fake_halt_err;
}
void lkl_core_halt_body_bound(lkl_u32 ms) { fake_bound = ms; }
int lkl_host_leavers_gone(lkl_u32 timeout_ms)
{
    stub_called++; fake_leave_calls++; ORDER(O_LEAVE);
    fake_leave_timeout = timeout_ms;
    return fake_leave_err;
}
const struct lkl_host_leaver *lkl_host_leaver_stuck(void)
{
    static const struct lkl_host_leaver one = { .tid = 100, .state = 4, .alive = 1, .name = "fake-leaver" };

    return &one;
}
static void fakes_reset(void)
{
    fake_boot_err = fake_boot_dead = fake_boot_calls = fake_halt_err = fake_halt_calls = fake_halt_boot_calls = fake_teardown_calls = 0;
    fake_leave_err = fake_leave_calls = 0;
    fake_halt_timeout = fake_bound = fake_bound_in_halt = fake_leave_timeout = 0;
    fake_boot_ram = fake_boot_flags = fake_boot_ndisks = fake_boot_netdev = 0;
    fake_norder = 0;
    fake_prepare_err = fake_prepare_calls = 0;
    fake_blkprobe_result = fake_blkprobe_calls = 0;
    fake_proctest_result = 0;
    fake_proctest_calls = 0;
    fake_epladder_result = 0;
    fake_epladder_calls = fake_epladder_prepared = 0;
    fake_epladder_rung = 0;
    fake_epladder_text = 0;
    fake_netprobe_result = 0;
    fake_netprobe_calls = fake_netprobe_prepared = 0;
}

/* ---- the fake kernel: 10.60 layout (docs/PS5_RESEARCH_ANSWERS.md 3, 4) ---- */
#define TEXT_BASE  0x10000000ull
#define DATA_BASE  0x20000000ull
#define NSYSCALL   734
#define SYSENT     48
static unsigned char td[TD_BYTES], proc[0xc00], vec[0x120], table[NSYSCALL * SYSENT];
static unsigned char scratch[0x1a000] __attribute__((aligned(4096)));

static struct ps5_module_ctx ctx;
static unsigned long long uap[8];

/* The harness stands in for the loader's published RW pages and the first-entry relocation: the host binary is already a
 * linked image, so mark it relocated exactly as lkl_core_relocate would. */
static void core_reset(void)
{
    memset((void *)&lkl_keep, 0, sizeof(lkl_keep));
    memset(&lkl_core_imports, 0, sizeof(lkl_core_imports));
    memset(&lkl_core_kabi, 0, sizeof(lkl_core_kabi));
    memset(&lkl_core_log, 0, sizeof(lkl_core_log));
    lkl_keep.reloc_state = 2;
    lkl_blob_header.relocated_base = (unsigned long long)(unsigned long)&lkl_blob_header;
    ps5_sealed = 0;
    ps5_fini_partial = 0;
    stub_called = 0;
    fakes_reset();
}

static void kernel_reset(void)
{
    memset(td, 0xA5, sizeof(td));
    memset(proc, 0, sizeof(proc));
    memset(vec, 0, sizeof(vec));
    memset(table, 0, sizeof(table));
    *(unsigned long long *)(td + PS5_TD_PROC) = (unsigned long long)(unsigned long)proc;
    *(unsigned long long *)(proc + PS5_PROC_SYSENT) = (unsigned long long)(unsigned long)vec;
    *(int *)(vec + 0) = NSYSCALL;                                         /* sv_size */
    *(void **)(vec + 8) = table;                                          /* sv_table */
    *(unsigned long long *)(vec + PS5_SV_FETCH) = TEXT_BASE + PS5_TEXT_FETCH_RAW;
    *(unsigned long long *)(vec + 0x108) = (unsigned long long)(unsigned long)vec;
    for (int i = 0; i < NSYSCALL; i++)
        *(void **)(table + i * SYSENT + 8) = (void *)(unsigned long)(0xdead0000ull + i);
    ctx.abi_version = PS5_CTX_ABI;
    ctx.size = PS5_CTX_SIZE;
    ctx.generation = PS5_GENERATION;
    ctx.module_base = (unsigned long long)(unsigned long)&lkl_blob_header;
    ctx.image_size = 64ull << 20;
    ctx.scratch_base = (unsigned long long)(unsigned long)scratch;
    ctx.scratch_size = sizeof(scratch);
    ctx.allowed_operations = 1ull << PS5_OP_HELLO;
    uap[PS5_UAP_OP] = PS5_OP_HELLO;
    uap[PS5_UAP_TEXT] = TEXT_BASE;
    uap[PS5_UAP_STAGE] = 0;
    uap[PS5_UAP_FWTABLE] = (unsigned long long)(unsigned long)ps5_fw_golden_table();
    uap[PS5_UAP_PID] = 4242;
    uap[PS5_UAP_MAGIC] = PS5_ARG_MAGIC;
}

static unsigned long long retval0(void) { return *(unsigned long long *)(td + PS5_TD_RETVAL0); }
static unsigned long long retval1(void) { return *(unsigned long long *)(td + PS5_TD_RETVAL1); }

static unsigned long long run_stage(unsigned long long stage)
{
    uap[PS5_UAP_STAGE] = stage;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_HELLO, td, uap), 0);
    return retval1();
}

#define MAXS (PS5_CORE_STAGES >= 2 ? PS5_STAGE_LADDER : PS5_STAGE_INIT)
#if PS5_CORE_STAGES >= 2
#define MAXS_STR "6"
#else
#define MAXS_STR "2"
#endif
static unsigned long long ST(unsigned done, unsigned req, unsigned long long code) { return PS5_STATUS(MAXS, done, req, code); }

/* the ring as one string */
static char ring[1 << 16];
static void read_ring(void)
{
    lkl_u64 cursor = 0;
    lkl_u32 lost = 0, n = lkl_host_log_read(&cursor, ring, sizeof(ring) - 1, &lost);

    ring[n] = 0;
}

static void test_args_stage(void)
{
    core_reset();
    kernel_reset();
    /* The pre-table loader has no validated retval offset: reject without storing. */
    uap[PS5_UAP_MAGIC] = 0x1234;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_HELLO, td, uap), 22);
    CHECK_EQ(retval0(), 0xA5A5A5A5A5A5A5A5ull);
    CHECK_EQ(retval1(), 0xA5A5A5A5A5A5A5A5ull);
    CHECK_EQ(lkl_keep.reloc_state, 2);                  /* nothing else changed */
    CHECK_EQ(lkl_keep.state, LKL_STATE_NONE);

    kernel_reset();
    CHECK_EQ(run_stage(0), ST(0, 0, PS5_E_OK));
    CHECK_EQ(retval0(), PS5_HELLO_RESULT);
    CHECK_EQ(lkl_keep.state, LKL_STATE_NONE);
    CHECK_EQ(lkl_core_imports.magic, 0);                /* ARGS builds nothing */
    read_ring();
    CHECK_EQ(strlen(ring), 0);                          /* and logs nothing */

    /* rejections, each with its own code, each still a successful hello (the loader decides from the status word) */
    kernel_reset(); uap[PS5_UAP_STAGE] = 7;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_HELLO, td, uap), 0);
    CHECK_EQ(retval1(), ST(0, 7, PS5_E_STAGE));
    kernel_reset(); ctx.abi_version = PS5_CTX_ABI - 1;
    CHECK_EQ(run_stage(0), ST(0, 0, PS5_E_CTX));
    kernel_reset(); ctx.size = 39;
    CHECK_EQ(run_stage(0), ST(0, 0, PS5_E_CTX));
    kernel_reset(); ctx.generation++;
    CHECK_EQ(run_stage(0), ST(0, 0, PS5_E_CTX));
    kernel_reset(); ctx.allowed_operations = 0;
    CHECK_EQ(run_stage(0), ST(0, 0, PS5_E_CTX));
    kernel_reset(); uap[PS5_UAP_TEXT] = 0;
    CHECK_EQ(run_stage(0), ST(0, 0, PS5_E_BASES));
    kernel_reset(); uap[PS5_UAP_TEXT] = TEXT_BASE + 0x800;                 /* not page aligned */
    CHECK_EQ(run_stage(0), ST(0, 0, PS5_E_BASES));
    kernel_reset(); uap[PS5_UAP_FWTABLE] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_HELLO, td, uap), PS5_E_FWTABLE);
    CHECK_EQ(retval1(), 0xA5A5A5A5A5A5A5A5ull);
    {
        unsigned char corrupted[PS5_FW_TABLE_MAX];
        kernel_reset();
        memcpy(corrupted, ps5_fw_golden_table(), (size_t)ps5_fw_golden_size());
        corrupted[16] ^= 1; /* ID-set digest must match this core's generated header. */
        uap[PS5_UAP_FWTABLE] = (unsigned long long)(unsigned long)corrupted;
        CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_HELLO, td, uap), PS5_E_FWTABLE);
        CHECK_EQ(retval1(), 0xA5A5A5A5A5A5A5A5ull);
        CHECK_EQ(lkl_core_imports.magic, 0);
    }
    kernel_reset(); *(unsigned long long *)(td + PS5_TD_PROC) = 0;
    CHECK_EQ(run_stage(0), ST(0, 0, PS5_E_TD));
    kernel_reset(); *(unsigned long long *)(proc + PS5_PROC_SYSENT) = 0;
    CHECK_EQ(run_stage(0), ST(0, 0, PS5_E_TD));
    kernel_reset(); *(unsigned long long *)(vec + PS5_SV_FETCH) += 0x1000;     /* the text base disagrees with the live kernel */
    CHECK_EQ(run_stage(0), ST(0, 0, PS5_E_FETCH | ((unsigned long long)((PS5_TEXT_FETCH_RAW + 0x1000) & 0xffff) << 8)));
    /* the 10.60 retail slot holds the CFI thunk (`e9 rel32` to the function), observed on the console: accepted only when the thunk really jumps to the stock function */
    {
        unsigned char *t = (unsigned char *)(unsigned long)(TEXT_BASE + PS5_TEXT_FETCH_THUNK);
        int rel = (int)((TEXT_BASE + PS5_TEXT_FETCH_RAW) - (TEXT_BASE + PS5_TEXT_FETCH_THUNK + 5));
        void *pg = mmap((void *)(unsigned long)(TEXT_BASE + (PS5_TEXT_FETCH_THUNK & ~0xfffull)), 0x1000, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);

        CHECK(pg != MAP_FAILED);
        if (pg != MAP_FAILED) {
            t[0] = 0xe9;
            memcpy(t + 1, &rel, 4);
            kernel_reset(); *(unsigned long long *)(vec + PS5_SV_FETCH) = TEXT_BASE + PS5_TEXT_FETCH_THUNK;
            CHECK_EQ(run_stage(0), ST(0, 0, PS5_E_OK));
            rel += 0x10;                                                        /* jumps somewhere else: not the stock function */
            memcpy(t + 1, &rel, 4);
            kernel_reset(); *(unsigned long long *)(vec + PS5_SV_FETCH) = TEXT_BASE + PS5_TEXT_FETCH_THUNK;
            CHECK_EQ(run_stage(0), ST(0, 0, PS5_E_FETCH | ((unsigned long long)(PS5_TEXT_FETCH_THUNK & 0xffff) << 8)));
            rel -= 0x10;
            memcpy(t + 1, &rel, 4);
            t[0] = 0x90;                                                        /* not a jump at all */
            kernel_reset(); *(unsigned long long *)(vec + PS5_SV_FETCH) = TEXT_BASE + PS5_TEXT_FETCH_THUNK;
            CHECK_EQ(run_stage(0), ST(0, 0, PS5_E_FETCH | ((unsigned long long)(PS5_TEXT_FETCH_THUNK & 0xffff) << 8)));
            munmap(pg, 0x1000);
        }
    }
    kernel_reset(); *(unsigned long long *)(vec + PS5_SV_FETCH) = TEXT_BASE + PS5_TEXT_FETCH_THUNK + 8;   /* a slot that is neither the function nor its thunk */
    CHECK_EQ(run_stage(0), ST(0, 0, PS5_E_FETCH | ((unsigned long long)((PS5_TEXT_FETCH_THUNK + 8) & 0xffff) << 8)));
    kernel_reset(); ctx.module_base += 0x1000;
    CHECK_EQ(run_stage(0), ST(0, 0, PS5_E_ALIGN));
    kernel_reset(); ctx.module_base = 0;
    CHECK_EQ(run_stage(0), ST(0, 0, PS5_E_CTX));
    CHECK_EQ(lkl_keep.state, LKL_STATE_NONE);
    CHECK_EQ(lkl_core_imports.magic, 0);
}

static void expect_raw(const char *name, unsigned long long got, char space, unsigned long long raw)
{
    unsigned long long want = TEXT_BASE + raw;                      /* code AND data offsets: the survey's raw offsets are image offsets (KNOWN_FACTS 55) */
    (void)space;

    checks++;
    if (got != want) {
        failures++;
        printf("FAIL import %s = %#llx, want %#llx\n", name, got, want);
    }
}

#define P(x) ((unsigned long long)(unsigned long)(x))

static void test_tables(void)
{
    struct ps5_bases bases = { TEXT_BASE, TEXT_BASE };                /* what ps5_stage.c passes: data offsets are image-relative, DATA_BASE only validated */
    static struct lkl_kimports imp;
    static struct lkl_kabi abi;
    struct ps5_table_stats st;
    const char *names[200];
    unsigned n, one_to_one_raw = 0, required = 0;
    volatile int *stathz = (void *)(TEXT_BASE + ps5_fw(PS5_FW_SYMBOL_STATHZ));

    core_reset();
    {   /* the i386 entries ps5_ad_gdt / ps5_ad_ldt bind only over their prologue bytes (docs/ps5_ad/gdt.md, ldt.md), and max_ldt_segment (data 0x1aa2018) which k_LDT_MAX reads */
        static const unsigned char gp[14] = { 0x65, 0x48, 0x8b, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00, 0x48, 0x39, 0xf8, 0x74, 0x01 };
        static const unsigned char lap[8] = { 0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56 }, lsp[8] = { 0x55, 0x48, 0x89, 0xe5, 0x48, 0x8b, 0x47, 0x08 };
        unsigned char *g = mmap((void *)(unsigned long)(TEXT_BASE + 0x4b8000ull), 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        unsigned char *m = mmap((void *)(unsigned long)(TEXT_BASE + 0x1aa2000ull), 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);

        CHECK(g != MAP_FAILED && m != MAP_FAILED);
        if (g != MAP_FAILED && m != MAP_FAILED) {
            memcpy(g + 0xcf0, gp, sizeof(gp));
            memcpy(g + 0xc80, gp, sizeof(gp));
            memcpy(g + 0x1390, lap, sizeof(lap));           /* 0x4b9390 */
            memcpy(g + 0x1620, lsp, sizeof(lsp));           /* 0x4b9620 */
            *(int *)(m + 0x18) = 1024;
        }
    }
    *stathz = 127;
    ps5_tables_build(&bases, &imp, &abi, &st);
    CHECK_EQ(abi.k_UTICK_NS, 7874015);
    *stathz = 0;
    ps5_tables_build(&bases, &imp, &abi, &st);
    CHECK_EQ(abi.k_UTICK_NS, 0);
    *stathz = 1000;
    ps5_tables_build(&bases, &imp, &abi, &st);
    CHECK_EQ(lkl_tables_validate(&imp, &abi), 0);
    CHECK_EQ(imp.magic, LKL_KIMPORTS_MAGIC);
    CHECK_EQ(abi.magic, LKL_KABI_MAGIC);
    CHECK_EQ(abi.k_UTICK_NS, 1000000);
    /* Check every registry-backed raw import against the golden table. */
    {
        static const struct { const char *name; enum ps5_fw_id id; } ids[] = {
#define X(id, name) { name, id },
            PS5_FW_ID_NAMES(X)
#undef X
        };
        const struct { const char *name; unsigned long long value; } imports[] = {
#define X(f) { #f, P(imp.f) },
            LKL_KIMPORTS_REQUIRED(X)
            LKL_KIMPORTS_OPTIONAL(X)
#undef X
        };
        unsigned a, b;
        for (a = 0; a < sizeof(imports) / sizeof(imports[0]); a++) {
            if (!imports[a].value || imports[a].value < TEXT_BASE ||
                imports[a].value >= TEXT_BASE + 0x10000000ull)
                continue;
            for (b = 0; b < sizeof(ids) / sizeof(ids[0]); b++) {
                if (strncmp(ids[b].name, "kimports.", 9) ||
                    strcmp(ids[b].name + 9, imports[a].name))
                    continue;
                expect_raw(imports[a].name, imports[a].value, 'T', ps5_fw(ids[b].id));
                one_to_one_raw++;
                break;
            }
        }
    }
    printf("info: %u golden raw imports checked\n", one_to_one_raw);
    CHECK(one_to_one_raw > 50);
    /* the reviewed present_different entries are raw too; they are listed with reasons in ps5_tables.c */
    expect_raw("copyin", P(imp.copyin), 'T', ps5_fw(PS5_FW_KIMPORTS_COPYIN));
    expect_raw("_sleep", P(imp._sleep), 'T', ps5_fw(PS5_FW_KIMPORTS__SLEEP));
    expect_raw("mtx_lock_flags_", P(imp.mtx_lock_flags_), 'T', ps5_fw(PS5_FW_KIMPORTS_MTX_LOCK_FLAGS_));
    expect_raw("hz", P(imp.hz), 'D', ps5_fw(PS5_FW_KIMPORTS_HZ));
    expect_raw("ticks", P(imp.ticks), 'D', ps5_fw(PS5_FW_KIMPORTS_TICKS));
    expect_raw("mp_ncpus", P(imp.mp_ncpus), 'D', ps5_fw(PS5_FW_KIMPORTS_MP_NCPUS));
    expect_raw("kernel_arena", P(imp.kernel_arena), 'D', ps5_fw(PS5_FW_KIMPORTS_KERNEL_ARENA));
    expect_raw("m_lkl(M_TEMP)", P(imp.m_lkl), 'D', ps5_fw(PS5_FW_PS5_DATA_M_TEMP));
    /* adapters and refusals live in the blob, far below the fake kernel bases; the survey's one_to_one pmap_qenter/qremove are NOT raw: they count 16 KiB groups */
    CHECK(P(imp.pmap_qenter) < TEXT_BASE && P(imp.pmap_qremove) < TEXT_BASE && P(imp.page_block_alloc) < TEXT_BASE &&
          P(imp.page_block_free) < TEXT_BASE && P(imp.pause_sbt) < TEXT_BASE && P(imp.thread_unwind_safe) != 0 && P(imp.thread_unwind_safe) < TEXT_BASE);
    expect_raw("PHYS_TO_VM_PAGE", P(imp.PHYS_TO_VM_PAGE), 'T', ps5_fw(PS5_FW_KIMPORTS_PHYS_TO_VM_PAGE));
    CHECK(P(imp.pmap_qenter) != TEXT_BASE + 0x8e3da0 && P(imp.pmap_qremove) != TEXT_BASE + 0x8e3ed0);
    CHECK(P(imp.kmem_malloc) && P(imp.kmem_malloc) < TEXT_BASE);
    CHECK(P(imp.free_soname) && P(imp.free_soname) < TEXT_BASE);
    CHECK(P(imp.kmem_malloc) != TEXT_BASE + 0x52a940);          /* the raw six-argument entry is never exposed */
    n = ps5_tables_refused(&imp, names, 200);
    CHECK_EQ(n, st.refused);
    CHECK_EQ(n, 2);                                      /* pmap_remove, pmap_protect: every other required import is raw or adapted (the ps5_ad packages) */
    {
        int saw_page = 0, saw_fget = 0, saw_pause = 0, saw_unadapted_boot = 0;
        for (unsigned i = 0; i < n && i < 200; i++) {
            saw_page += !strcmp(names[i], "pmap_remove");
            saw_fget += !strcmp(names[i], "fget");
            saw_pause += !strcmp(names[i], "kern_socket");
            saw_unadapted_boot += !strcmp(names[i], "page_block_alloc") || !strcmp(names[i], "pause_sbt") || !strcmp(names[i], "PHYS_TO_VM_PAGE") ||
                                  !strcmp(names[i], "pmap_qenter") || !strcmp(names[i], "pmap_qremove");
            CHECK(strcmp(names[i], "copyin") && strcmp(names[i], "malloc") && strcmp(names[i], "kmem_free"));
        }
        CHECK(saw_page && !saw_fget && !saw_pause && !saw_unadapted_boot);
        CHECK(!strcmp(names[0], "pmap_remove") && !strcmp(names[1], "pmap_protect"));
    }
    /* optional imports without a proven address stay NULL (the i386 imports update_gdt_*base and ldt_set are bound over their prologue bytes); printf stays NULL in production */
#if LKL_PS5_I386
    CHECK(imp.printf == NULL && imp.shm_map != NULL && imp.shm_unmap != NULL && imp.update_gdt_fsbase != NULL && imp.update_gdt_gsbase != NULL &&
          imp.ldt_set != NULL && imp.ia32_syscall == NULL && imp.cpuset_setthread == NULL);
    CHECK(imp.arc4rand != NULL && imp.m_freem != NULL);
    CHECK_EQ(abi.k_LDT_MAX, 1024);                                    /* max_ldt_segment, read live */
#else
    CHECK(imp.printf == NULL && imp.shm_map != NULL && imp.shm_unmap != NULL && imp.update_gdt_fsbase == NULL && imp.update_gdt_gsbase == NULL &&
          imp.ldt_set == NULL && imp.ia32_syscall == NULL && imp.cpuset_setthread == NULL);      /* the default blob binds nothing of the i386 set */
    CHECK(imp.arc4rand != NULL && imp.m_freem != NULL);
    CHECK_EQ(abi.k_LDT_MAX, 0);
#endif
    /* The GPU device, its Wayland presenter (dev_gpu_wl.c), the socket bridge, the shm window and the audio device enable only when every import of their gates is bound and the kabi has
     * the fields they read (core/dev/dev_gpu.c:1835-1842, dev_gpu_wl.c:418, dev_snd.c:1578-1583, core/bridge/bridge.c:1363-1366, window.c:256 and :676): on the PS5 these are the
     * ps5_ad_fdnet / bridgenet / shmkq / shmmap adapters and the one_to_one raw entries.  A NULL here silently disables a whole device on the console. */
#define GATE(f) do { if (!imp.f) { failures++; printf("FAIL presenter/bridge gate: import %s is NULL on the PS5\n", #f); } } while (0)
    GATE(kq_op); GATE(shm_map); GATE(shm_unmap); GATE(pmap_kextract); GATE(shm_file_info); GATE(m_freem); GATE(kern_socket); GATE(kern_connectat); GATE(kern_sendit); GATE(soreceive);
    GATE(kern_setsockopt); GATE(kern_close); GATE(fget); GATE(fdrop); GATE(finstall);                                          /* GPU device (dev_gpu.c:1835) */
    GATE(shm_create); GATE(kern_ftruncate); GATE(PHYS_TO_VM_PAGE);                                                             /* window objects, presenter pool (window.c:676, dev_gpu_wl.c:418) */
    GATE(nanouptime);                                                                                                          /* audio device (dev_snd.c:1578) */
    GATE(kern_shutdown); GATE(soupcall_set); GATE(soupcall_clear); GATE(kern_socketpair); GATE(kern_writev); GATE(kern_readv); GATE(m_get2);   /* bridge (bridge.c:1363) + the pipe relay */
#undef GATE
    CHECK(abi.sizeof_msghdr == 48 && abi.sizeof_iovec == 16 && abi.sizeof_uio <= 160 && abi.k_UIO_SYSSPACE != 0);
    CHECK(abi.thread_td_retval != LKL_KABI_ABSENT && abi.file_f_data != LKL_KABI_ABSENT && abi.uio_uio_iov != LKL_KABI_ABSENT && abi.uio_uio_iovcnt != LKL_KABI_ABSENT &&
          abi.uio_uio_offset != LKL_KABI_ABSENT && abi.uio_uio_resid != LKL_KABI_ABSENT && abi.uio_uio_segflg != LKL_KABI_ABSENT && abi.uio_uio_rw != LKL_KABI_ABSENT &&
          abi.uio_uio_td != LKL_KABI_ABSENT && abi.mbuf_m_next != LKL_KABI_ABSENT && abi.mbuf_m_data != LKL_KABI_ABSENT && abi.mbuf_m_len != LKL_KABI_ABSENT);
#define X(f) required++; CHECK(imp.f != NULL);
    LKL_KIMPORTS_REQUIRED(X)
#undef X
    printf("info: required=%u raw=%u adapted=%u refused=%u optional bound=%u null=%u\n", required, st.raw, st.adapted, st.refused, st.optional_bound, st.optional_null);
    CHECK_EQ(st.raw + st.adapted + st.refused, required);
    CHECK_EQ(st.adapted, 41);       /* includes the fd-free socket calls: sosend and the four of kimports v9 */
    /* kabi: proven values, hand-decided values with their documented reasons, ABSENT where the survey says absent */
    CHECK_EQ(abi.thread_td_proc, 8);
    CHECK_EQ(abi.proc_p_sysent, 0xa00);
    CHECK_EQ(abi.k_PCATCH, 0x1000);
    CHECK_EQ(abi.k_UCODESEL, 0x43);
    CHECK_EQ(abi.sizeof_sysentvec, 0x120);
    CHECK_EQ(abi.sizeof_sysent, 48);
    CHECK_EQ(abi.sizeof_trapframe, 272);
    CHECK_EQ(abi.mtx_mtx_lock, 24);
    CHECK_EQ(abi.sysentvec_sv_fetch_syscall_args, PS5_SV_FETCH);
    CHECK_EQ(abi.thread_td_emuldata, 0x518);
    CHECK_EQ(abi.proc_p_emuldata, 0xbb8);
    CHECK_EQ(abi.thread_td_sa, LKL_KABI_ABSENT);
    CHECK_EQ(abi.fork_req_fr_flags2, LKL_KABI_ABSENT);
    CHECK_EQ(abi.proc_p_handler, LKL_KABI_ABSENT);
    CHECK_EQ(abi.sysentvec_sv_onexit, LKL_KABI_ABSENT);
    CHECK_EQ(abi.capabilities, LKL_KABI_CAP_STACK_SYSCALL_ARGS);
    CHECK_EQ(abi.target_flags, LKL_KABI_T_PS5);
    CHECK_EQ(abi.k_SYSENT_FLAGS_SIZE, 4);
    CHECK_EQ(ps5_tables_refusal_calls(), 0);
    abi.sockbuf_sb_lowat = LKL_KABI_ABSENT;
    CHECK_EQ(lkl_tables_validate(&imp, &abi), 0); /* native poll is the safe fallback */
}

static void test_bind_and_init(void)
{
    const lkl_u8 *ctl_table;

    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(1), ST(1, 1, PS5_E_OK));
    CHECK_EQ(retval0(), PS5_HELLO_RESULT);
    CHECK_EQ(lkl_keep.state, LKL_STATE_NONE);          /* BIND validates, it does not INIT */
    CHECK_EQ(lkl_keep.init_state, 0);
    read_ring();
    CHECK(strstr(ring, "ps5: stage 1/" MAXS_STR " text=10000000 base="));
    CHECK(strstr(ring, "ps5: tables raw="));
    CHECK(!strstr(ring, "UNADAPTED import"));           /* nothing called an import */

    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(2), ST(2, 2, PS5_E_OK));
    CHECK_EQ(lkl_keep.state, LKL_STATE_BOOTING);
    /* the loader passes DATA_BASE (0x20000000 here, 0xcc0000 above TEXT on the console); the survey's data offsets are image-relative, so every data import is TEXT_BASE + raw */
    CHECK_EQ((unsigned long long)(unsigned long)lkl_core_imports.hz, TEXT_BASE + 0x37a4030);
    CHECK_EQ((unsigned long long)(unsigned long)lkl_core_imports.m_lkl, TEXT_BASE + 0x2ad5670);
    CHECK_EQ((unsigned long long)(unsigned long)lkl_core_imports.mp_ncpus, TEXT_BASE + 0x3b73d1c);
    CHECK_EQ(lkl_keep.init_state, 2);
    CHECK_EQ(lkl_keep.sys_ctl_num, LKL_SYS_CTL);
    CHECK_EQ(lkl_keep.native_vec, P(vec));
    /* the real vec_build cloned the fake kernel's vector and table into the blob's static storage */
    CHECK(lkl_keep.ctl_vec == P(lkl_keep.ctl_mem.vec));
    CHECK_EQ(*(int *)(lkl_keep.ctl_mem.vec + 0), NSYSCALL);
    CHECK(*(void **)(lkl_keep.ctl_mem.vec + 8) == (void *)lkl_keep.ctl_mem.table);
    CHECK_EQ(*(unsigned long long *)(lkl_keep.ctl_mem.vec + PS5_SV_FETCH), TEXT_BASE + PS5_TEXT_FETCH_RAW);   /* native fetch kept */
    ctl_table = lkl_keep.ctl_mem.table;
    CHECK(*(void **)(ctl_table + 210 * SYSENT + 8) == (void *)&lkl_ctl_entry);
    CHECK_EQ(ctl_table[210 * SYSENT + 0], 2);          /* narg */
    CHECK_EQ(*(unsigned long long *)(ctl_table + 211 * SYSENT + 8), 0xdead0000ull + 211);   /* other slots copied */
    CHECK_EQ(*(unsigned long long *)(table + 210 * SYSENT + 8), 0xdead0000ull + 210);        /* the kernel's own table is untouched */
    CHECK_EQ(*(unsigned long long *)(proc + PS5_PROC_SYSENT), P(vec));                        /* the process vector is not replaced */
    read_ring();
    CHECK(strstr(ring, "ps5: INIT ok state=1"));
    printf("info: ring after stage 2:\n%s", ring);
    CHECK(strstr(ring, "BOOT imports: all bound (0 unadapted)"));
    CHECK(!strstr(ring, "BOOT needs unadapted import"));
    CHECK(!strstr(ring, "UNADAPTED import"));
    CHECK_EQ(ps5_tables_refusal_calls(), 0);
    CHECK_EQ(stub_called, 0);                          /* nothing of BOOT, the host layer or the process layer ran */

    /* a second INIT is the core's own EALREADY path: reported as an INIT refusal, state unchanged */
    {
        unsigned long long s = run_stage(2);
        CHECK_EQ(s >> 48, PS5_STATUS_TAG);
        CHECK_EQ(s & 0xff, PS5_E_INIT);
        CHECK_EQ(lkl_keep.state, LKL_STATE_BOOTING);
    }
}

static void test_init_refusal(void)
{
    unsigned long long s;

    core_reset();
    kernel_reset();
    *(int *)(vec + 0) = 5000;                           /* sv_size above the core's clone bound: vec_build refuses */
    s = run_stage(2);
    CHECK_EQ(s >> 48, PS5_STATUS_TAG);
    CHECK_EQ(s & 0xff, PS5_E_INIT);
    CHECK_EQ((s >> 32) & 0xff, PS5_STAGE_BIND);
    CHECK_EQ(lkl_keep.state, LKL_STATE_NONE);
    read_ring();
    CHECK(strstr(ring, "INIT refused"));
}

static void test_fini(void)
{
    struct lkl_ctl_state_args sa;
    struct lkl_ctl_prepare_args pa = { .size = sizeof(pa) };
    struct lkl_ctl_boot_args ba = { .size = sizeof(ba) };

    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(2), ST(2, 2, PS5_E_OK));
    /* A guest endpoint still on the blob vector blocks loader re-init even
     * if no process-exit controller was registered in this staged run. */
    lkl_keep.life[LKL_LIFE_PROC_VEC] = 1;
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
    CHECK_EQ(ps5_sealed, 0);
    CHECK_EQ(lkl_keep.state, LKL_STATE_BOOTING);
    lkl_keep.life[LKL_LIFE_PROC_VEC] = 0;
    /* BOOT and PREPARE cannot enter while FINI owns the gate.  A BOOT still
     * inside ctl must likewise make FINI refuse before its HALT/teardown. */
    lkl_keep.boot_fini_gate = 2;
    CHECK_EQ(lkl_blob_ctl(td, LKL_CTL_BOOT, &ba, LKL_CALL_KERNEL), LKL_EBUSY);
    CHECK_EQ(lkl_blob_ctl(td, LKL_CTL_PREPARE, &pa, LKL_CALL_KERNEL), LKL_EBUSY);
    CHECK_EQ(lkl_keep.boot_fini_gate, 2);
    lkl_keep.boot_fini_gate = 1;
    lkl_keep.booted = 1;
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    uap[PS5_UAP_MAGIC] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
    CHECK_EQ(lkl_keep.fini_step, 18);
    CHECK_EQ(lkl_keep.boot_fini_gate, 1);
    CHECK_EQ(lkl_keep.state, LKL_STATE_BOOTING);
    CHECK_EQ(ps5_sealed, 0);
    lkl_keep.boot_fini_gate = 0;
    lkl_keep.booted = 0;
    /* a live kthread: refused, nothing changes, the module stays enterable */
    lkl_keep.life[LKL_LIFE_KTHREAD] = 1;
    {
        /* the core's own LIFECYCLE reads its counters from lkl_core_counts (stubbed to zero) and lkl_keep.life */
        CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
        CHECK_EQ(retval1() & 0xffffff, PS5_E_FINI_BUSY | ((unsigned long long)LKL_STATE_BOOTING << 8));
        CHECK_EQ(ps5_sealed, 0);
        CHECK_EQ(lkl_keep.state, LKL_STATE_BOOTING);
    }
    lkl_keep.life[LKL_LIFE_KTHREAD] = 0;
    memset(td, 0xA5, sizeof(td));
    {
        /* after an update the loader's table is for another ID set: a core that has its own finishes all the same */
        unsigned char newer[PS5_FW_TABLE_MAX];
        memcpy(newer, ps5_fw_golden_table(), (size_t)ps5_fw_golden_size());
        newer[16] ^= 1;
        uap[PS5_UAP_FWTABLE] = (unsigned long long)(unsigned long)newer;
        CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
        uap[PS5_UAP_FWTABLE] = (unsigned long long)(unsigned long)ps5_fw_golden_table();
    }
    CHECK_EQ(retval0(), PS5_FINI_RESULT);
    CHECK_EQ(retval1(), ST(0, 0, PS5_E_OK));
    CHECK_EQ(ps5_sealed, 1);
    CHECK_EQ(lkl_keep.state, LKL_STATE_SEALED);
    /* sealed: every later entry is ENXIO and stores nothing */
    memset(td, 0xA5, sizeof(td));
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_HELLO, td, uap), 6);
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 6);
    CHECK_EQ(retval0(), 0xA5A5A5A5A5A5A5A5ull);
    memset(&sa, 0, sizeof(sa));
    sa.size = sizeof(sa);
    CHECK_EQ(lkl_blob_ctl(td, LKL_CTL_STATE, &sa, LKL_CALL_KERNEL), LKL_ENXIO);
    read_ring();
    CHECK(strstr(ring, "FINI refused"));
    CHECK(strstr(ring, "FINI ok (sealed)"));

    /* FINI of a run that never entered the core (reloc_state 0): nothing to quiesce, sealed without touching the core */
    core_reset();
    kernel_reset();
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    lkl_keep.reloc_state = 0;
    memset(td, 0xA5, sizeof(td));
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(retval0(), PS5_FINI_RESULT);
    CHECK_EQ(ps5_sealed, 1);
    CHECK_EQ(lkl_keep.state, LKL_STATE_NONE);
    CHECK_EQ(lkl_keep.reloc_state, 0);                  /* the core was never entered, never relocated */
    /* FINI without a bound accessor still validates the loader's table before writing td_retval. */
    core_reset();
    kernel_reset();
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    lkl_keep.reloc_state = 0;
    uap[PS5_UAP_FWTABLE] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), PS5_E_FWTABLE);
    CHECK_EQ(retval0(), 0xA5A5A5A5A5A5A5A5ull);
    CHECK_EQ(ps5_sealed, 0);
    {
        unsigned char corrupted[PS5_FW_TABLE_MAX];
        memcpy(corrupted, ps5_fw_golden_table(), (size_t)ps5_fw_golden_size());
        corrupted[16] ^= 1;
        uap[PS5_UAP_FWTABLE] = (unsigned long long)(unsigned long)corrupted;
        CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), PS5_E_FWTABLE);
        CHECK_EQ(retval0(), 0xA5A5A5A5A5A5A5A5ull);
        CHECK_EQ(ps5_sealed, 0);
    }
    uap[PS5_UAP_FWTABLE] = (unsigned long long)(unsigned long)ps5_fw_golden_table();
    /* a bad td or uap[0] is a contract error, not a success */
    ps5_sealed = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, NULL, uap), 22);
    uap[PS5_UAP_OP] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 22);
    CHECK_EQ(ps5_sealed, 0);
}

/* FINI over a core that ran: HALT (bounded), the leaver wait, then the seal; every refusal leaves the module enterable and retryable. */
static void fini_start(void)
{
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(2), ST(2, 2, PS5_E_OK));
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    uap[PS5_UAP_MAGIC] = 0;
    fakes_reset();
    stub_called = 0;
    memset(td, 0xA5, sizeof(td));
}

static void test_fini_halt(void)
{
    /* RUNNING (a booted guest): HALT with the PS5 bounds, then the leaver wait, then the seal */
    fini_start();
    lkl_keep.state = LKL_STATE_RUNNING;
    lkl_keep.booted = 1;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(retval0(), PS5_FINI_RESULT);
    CHECK_EQ(ps5_sealed, 1);
    CHECK_EQ(lkl_keep.state, LKL_STATE_SEALED);
    CHECK_EQ(fake_halt_calls, 1);
    CHECK_EQ(fake_halt_timeout, PS5_FINI_HALT_MS);
    CHECK_EQ(fake_bound_in_halt, PS5_FINI_HALT_MS);         /* LKL_HALT_F_BOUND_BODY: the Linux halt body is bounded too */
    CHECK_EQ(fake_bound, 0);                                /* and the bound is back to the default afterwards */
    CHECK_EQ(fake_leave_calls, 1);
    CHECK_EQ(fake_leave_timeout, PS5_FINI_LEAVE_MS);
    CHECK_EQ(fake_norder, 2);
    CHECK_EQ(fake_order[0], O_HALT);                        /* HALT first, only then the wait for the last threads ... */
    CHECK_EQ(fake_order[1], O_LEAVE);                       /* ... and the seal last (the state is SEALED above) */
    CHECK(PS5_FINI_HALT_MS * 2 + 2000 + PS5_FINI_LEAVE_MS <= 9500);    /* drain + Linux halt body + the core's quiesce + leavers: inside the loader's 10 s */

    /* HALT fails: EBUSY, nothing sealed, no leaver wait; the retry (HALT works now) seals */
    fini_start();
    lkl_keep.state = LKL_STATE_RUNNING;
    lkl_keep.booted = 1;
    fake_halt_err = LKL_EBUSY;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
    CHECK_EQ(retval0(), 0);
    CHECK_EQ(retval1() & 0xffffff, PS5_E_FINI_HALT | ((unsigned long long)LKL_EBUSY << 8));
    CHECK_EQ(ps5_sealed, 0);
    CHECK_EQ(lkl_keep.state, LKL_STATE_RUNNING);
    CHECK_EQ(fake_leave_calls, 0);
    fake_halt_err = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(ps5_sealed, 1);
    read_ring();
    CHECK(strstr(ring, "FINI: HALT failed errno 16"));

    /* a core that is already HALTED (stage 3 halts in its own call) is not halted again; a thread still leaving refuses, the retry succeeds */
    fini_start();
    lkl_keep.state = LKL_STATE_HALTED;
    lkl_keep.booted = 1;
    fake_leave_err = LKL_EBUSY;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
    CHECK_EQ(retval1() & 0xffffff, PS5_E_FINI_LEAVERS | ((unsigned long long)LKL_EBUSY << 8));
    CHECK_EQ(ps5_sealed, 0);
    CHECK_EQ(lkl_keep.state, LKL_STATE_HALTED);
    CHECK_EQ(fake_halt_calls + fake_teardown_calls + fake_halt_boot_calls, 0);
    fake_leave_err = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(ps5_sealed, 1);
    CHECK_EQ(fake_halt_calls + fake_teardown_calls + fake_halt_boot_calls, 0);
    CHECK_EQ(fake_leave_calls, 2);

    /* a DEAD core is drained through teardown, then sealed (DEAD is an accepted unload state once everything is released) */
    fini_start();
    lkl_keep.state = LKL_STATE_DEAD;
    lkl_keep.booted = 1;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(fake_teardown_calls, 1);
    CHECK_EQ(fake_halt_timeout, PS5_FINI_HALT_MS);
    CHECK_EQ(ps5_sealed, 1);
    CHECK_EQ(lkl_keep.state, LKL_STATE_SEALED);

    /* A BOOT that has not completed is refused BEFORE FINI's HALT/teardown. */
    fini_start();
    lkl_keep.state = LKL_STATE_BOOTING;
    lkl_keep.booted = 1;
    fake_halt_err = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
    CHECK_EQ(fake_halt_boot_calls, 0);
    CHECK_EQ(lkl_keep.fini_step, 18);
    CHECK_EQ(ps5_sealed, 0);

    /* INIT done, BOOT never ran: no HALT at all, only the leaver wait and the seal */
    fini_start();
    CHECK_EQ(lkl_keep.state, LKL_STATE_BOOTING);
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(fake_halt_calls + fake_teardown_calls + fake_halt_boot_calls, 0);
    CHECK_EQ(fake_leave_calls, 1);
    CHECK_EQ(ps5_sealed, 1);

    /* PREPAREd, BOOT never ran (an app failed before BOOT; HALT of such a core is a no-op under LKL_TARGET_HALT_UNBOOTED_READY): the controller's exit leaves it alone, FINI finalises its host layer
     * (HALT with LKL_HALT_F_FINALISE) and seals: without that the seal refused with EBUSY because the host layer's kthreads were still counted (g24 m3bj re-arm) */
    fini_start();
    lkl_keep.prepared = 1;
    lkl_keep.host_up = 1;
    CHECK_EQ(lkl_keep.state, LKL_STATE_BOOTING);
    CHECK_EQ(ps5_exit_teardown(td), 0);
    CHECK_EQ(fake_teardown_calls + fake_halt_calls + fake_halt_boot_calls, 0);
    CHECK_EQ(lkl_keep.state, LKL_STATE_BOOTING);
    CHECK_EQ(lkl_keep.dead_reason, 0);
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(fake_teardown_calls, 1);
    CHECK_EQ(ps5_sealed, 1);

    /* FINI refused by its PRECHECK changes nothing: no destructive step ran, so the core is not half-finalized and BIND/BOOT stay possible (g24: a refusal after the routes were removed left a core
     * that BOOTed into a kernel panic) */
    fini_start();
    lkl_keep.state = LKL_STATE_HALTED;
    lkl_keep.booted = 1;
    lkl_keep.life[LKL_LIFE_CALLOUT] = 1;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
    CHECK_EQ(ps5_fini_partial, 0);
    CHECK_EQ(lkl_target_boot_blocked(), 0);
    CHECK_EQ(fake_leave_calls, 0);                                     /* the leaver wait comes after the precheck */
    lkl_keep.life[LKL_LIFE_CALLOUT] = 0;

    /* FINI refused because upcall records are armed that no layer holds (R29: 18 of them, left by sockets the kernel destroyed): taken by the precheck, nothing destructive ran, so the core stays usable */
    {
        extern void ps5_ad_fdnet_test_set_live(unsigned n);

        fini_start();
        lkl_keep.state = LKL_STATE_HALTED;
        lkl_keep.booted = 1;
        ps5_ad_fdnet_test_set_live(18);
        CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
        CHECK_EQ(ps5_fini_partial, 0);
        CHECK_EQ(lkl_target_boot_blocked(), 0);
        CHECK_EQ(fake_leave_calls, 0);
        read_ring();
        CHECK(strstr(ring, "FINI refused: 18 socket upcall record(s) still armed"));
        ps5_ad_fdnet_test_set_live(0);
    }
    /* FINI refused AFTER its first destructive step (a leaver still on a CPU): the core is half-finalized: BIND/ATTACH and BOOT refuse until a FINI seals it */
    fini_start();
    lkl_keep.state = LKL_STATE_HALTED;
    lkl_keep.booted = 1;
    fake_leave_err = LKL_EBUSY;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
    CHECK_EQ(ps5_fini_partial, 1);
    CHECK_EQ(lkl_target_boot_blocked(), 1);
    CHECK_EQ(ps5_sealed, 0);
#if PS5_CORE_STAGES >= 2
    {
        const unsigned saved_op = (unsigned)uap[PS5_UAP_OP];

        uap[PS5_UAP_OP] = PS5_OP_HELLO;
        uap[PS5_UAP_MAGIC] = PS5_ARG_MAGIC;
        kernel_reset();                                                 /* a canonical td -> proc -> sysentvec chain for the stage call */
        CHECK_EQ(run_stage(5 | ((unsigned long long)PS5_STAGE_F_ATTACH << PS5_STAGE_FLAG_SHIFT)) & 0xff, PS5_E_HALF_FINALIZED);
        uap[PS5_UAP_OP] = saved_op;
        uap[PS5_UAP_MAGIC] = 0;
        memset(td, 0xA5, sizeof(td));
    }
    read_ring();
    CHECK(strstr(ring, "ATTACH/BIND refused: the core is half-finalized"));
#endif
    fake_leave_err = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);              /* the retry completes the FINI */
    CHECK_EQ(ps5_sealed, 1);
    CHECK_EQ(lkl_target_boot_blocked(), 0);                            /* sealed: every entry answers ENXIO anyway */

    /* the seal itself still refuses while anything is registered (a callout the core forgot): EBUSY, nothing sealed, the ring says what */
    fini_start();
    lkl_keep.state = LKL_STATE_HALTED;
    lkl_keep.booted = 1;
    lkl_keep.life[LKL_LIFE_CALLOUT] = 1;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
    CHECK_EQ(retval1() & 0xffffff, PS5_E_FINI_BUSY | ((unsigned long long)LKL_STATE_HALTED << 8));
    CHECK_EQ(ps5_sealed, 0);
    lkl_keep.life[LKL_LIFE_CALLOUT] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    read_ring();
    CHECK(strstr(ring, "callout=1"));
}

/* MEMSURVEY / DMEMWALK: the page-allocator survey (stubbed raw entry that always answers NULL), the read-only dump of the four dmem units and the bounded tree walk, over fake kernel memory mapped at the
 * survey's image offsets.  The dump must read exactly what is there and follow no pointer except through DMEMWALK. */
static unsigned char *avail_page;
static int fake_avail(int unit, unsigned long long *start, unsigned long long end, unsigned long long align, unsigned long long *size)
{
    CHECK_EQ(end, 0x5000000000ull);
    if (unit != 0)
        return 12;
    if (align == 0x200000) {
        *start = 0x200000; *size = 0x10000000;
        return 0;
    }
    CHECK_EQ(align, 0x4000);
    if (*start <= 0x100000) { *start = 0x100000; *size = 0x10000; return 0; }
    if (*start <= 0x400000) { *start = 0x400000; *size = 0x8000; return 0; }
    return 12;
}

static void test_memsurvey(void)
{
    unsigned char *units, *dmap, *code, *nodes, *vmc, *vmv, *gl1, *gl2, *ptp;
    static unsigned long long node_a[24], node_b[24], node_c[24];
    const unsigned long long ubase = TEXT_BASE + PS5_RAW_DMEM_UNITS;
    unsigned long long *u0;
    unsigned i;

    units = mmap((void *)(unsigned long)(TEXT_BASE + (PS5_RAW_DMEM_UNITS & ~0xfffull)), 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    dmap = mmap((void *)(unsigned long)(TEXT_BASE + (PS5_RAW_DMAP_PML4_IDX & ~0xfffull)), 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    vmc = mmap((void *)(unsigned long)(TEXT_BASE + (0x33e96a0ull & ~0xfffull)), 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    vmv = mmap((void *)(unsigned long)(TEXT_BASE + (0x3579a10ull & ~0xfffull)), 0xa000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(vmc != MAP_FAILED && vmv != MAP_FAILED);
    if (vmc == MAP_FAILED || vmv == MAP_FAILED)
        return;
    *(unsigned *)(unsigned long)(TEXT_BASE + 0x33e96a0ull + 0x74) = 0x111;
    *(unsigned *)(unsigned long)(TEXT_BASE + 0x33e96a0ull + 0x80) = 0x2222;
    *(unsigned *)(unsigned long)(TEXT_BASE + 0x33e96a0ull + 0x9c) = 0x33;
    *(unsigned long long *)(unsigned long)(TEXT_BASE + 0x3579a10ull + 0x10) = 0xfffff00012345000ull;
    *(unsigned *)(unsigned long)(TEXT_BASE + 0x3579a10ull + 0x8b4) = 1;
    *(unsigned *)(unsigned long)(TEXT_BASE + 0x3579a10ull + 0x8b8) = 7;

    ptp = mmap((void *)(unsigned long)(TEXT_BASE + 0x39af000ull), 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(ptp != MAP_FAILED);
    if (ptp == MAP_FAILED)
        return;
    *(int *)(unsigned long)(TEXT_BASE + 0x39afd90ull + 0x50) = 0x1234;
    gl1 = mmap((void *)(unsigned long)(TEXT_BASE + 0x3a15000ull), 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    gl2 = mmap((void *)(unsigned long)(TEXT_BASE + 0x3a1c000ull), 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(gl1 != MAP_FAILED && gl2 != MAP_FAILED);
    if (gl1 == MAP_FAILED || gl2 == MAP_FAILED)
        return;
    *(unsigned long long *)(unsigned long)(TEXT_BASE + 0x3a15fb8ull) = 0x80000000ull;
    *(unsigned long long *)(unsigned long)(TEXT_BASE + 0x3a1c0b8ull) = 0x42d600000ull;
    code = mmap((void *)(unsigned long)(TEXT_BASE + (0xb82ca0ull & ~0xfffull)), 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(units != MAP_FAILED && dmap != MAP_FAILED && code != MAP_FAILED);
    if (units == MAP_FAILED || dmap == MAP_FAILED || code == MAP_FAILED)
        return;
    nodes = (unsigned char *)node_a;
    (void)nodes;
    {   /* dmem_available: unit 0 has two free runs (0x10000 at 0x100000, 0x8000 at 0x400000), the others none; 2 MiB aligned: only the first run qualifies */
        unsigned char *av = mmap((void *)(unsigned long)(TEXT_BASE + (PS5_RAW_DMEM_AVAILABLE & ~0xfffull)), 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);

        CHECK(av != MAP_FAILED);
        if (av != MAP_FAILED) {
            avail_page = av;
            memcpy(av + (PS5_RAW_DMEM_AVAILABLE & 0xfff), "\x48\xb8", 2);      /* movabs rax, &fake_avail; jmp rax */
            *(unsigned long long *)(av + (PS5_RAW_DMEM_AVAILABLE & 0xfff) + 2) = (unsigned long long)(unsigned long)fake_avail;
            memcpy(av + (PS5_RAW_DMEM_AVAILABLE & 0xfff) + 10, "\xff\xe0", 2);
        }
    }
    code[0xb82ca0 & 0xfff] = 0x31; code[(0xb82ca0 & 0xfff) + 1] = 0xc0; code[(0xb82ca0 & 0xfff) + 2] = 0xc3;      /* vm_page_alloc_contig: xor eax,eax; ret (always NULL) */
    *(unsigned *)(dmap + (PS5_RAW_DMAP_PML4_IDX & 0xfff)) = 0x1ff;
    *(int *)(dmap + (PS5_RAW_DMAP_PDP_IDX & 0xfff)) = -3;
    for (i = 0; i < PS5_DMEM_NUNITS; i++)
        memset((void *)(unsigned long)(ubase + (unsigned long long)i * PS5_DMEM_UNIT_STRIDE), 0, PS5_DMEM_UNIT_STRIDE);
    u0 = (unsigned long long *)(unsigned long)ubase;
    *(signed char *)((char *)u0 + 0x8e) = 2;
    u0[0x98 / 8] = 0x1000; u0[0xa0 / 8] = 0x80000000ull; u0[0xa8 / 8] = 0x10000000ull;
    u0[0xb8 / 8] = 0x20000000ull; u0[0xc0 / 8] = 0x90000000ull; u0[0xc8 / 8] = 0x30000000ull;
    u0[0x48 / 8] = (unsigned long long)(unsigned long)node_a;
    node_a[0] = (unsigned long long)(unsigned long)node_b; node_a[1] = (unsigned long long)(unsigned long)node_c; node_a[9] = 0x1000; node_a[10] = 0x2000;
    node_b[0] = (unsigned long long)(unsigned long)node_a;               /* a cycle back to the root: visited once */
    node_b[9] = 0x2000; node_b[10] = 0x3000;
    node_c[9] = 0x3000; node_c[10] = 0x4000;

    core_reset();
    kernel_reset();
    uap[PS5_UAP_STAGE] = 2 | ((unsigned long long)PS5_STAGE_F_MEMSURVEY << PS5_STAGE_FLAG_SHIFT);
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_HELLO, td, uap), 0);
    CHECK_EQ(retval1(), ST(2, 2, PS5_E_OK));
    read_ring();
    CHECK(strstr(ring, "memsurvey NORMAL class: 0 MiB in 1 MiB runs, then 0 single 16 KiB pages (0 MiB)"));
    CHECK(strstr(ring, "memsurvey SYSTEM class: 0 MiB"));
    CHECK(strstr(ring, "vm domain 0 struct at "));
    CHECK(strstr(ring, "array=fffff00012345000 valid=1 id=7 flags=0"));
    CHECK(strstr(ring, "vm domain struct +0e0"));
    CHECK(strstr(ring, "vm pt pool +040 "));
    CHECK(strstr(ring, "0000000000001234"));
    CHECK(strstr(ring, "vm domain 0 before: valid=1 reserve=111 free=2222 +94=0 thresh=33 (16 KiB pages)"));
    CHECK(strstr(ring, "vm domain 0 after: valid=1 reserve=111"));
    CHECK(strstr(ring, "memsurvey SYSTEM+domain10 class: 0 MiB"));
    CHECK(strstr(ring, "first page domain byte ff"));
    CHECK(strstr(ring, "dmap idx pml4=1ff pdp=fffffffd"));
    CHECK(strstr(ring, "dmem pool globals: 80000000(0x3a15fb8) 42d600000(0x3a1c0b8) 0(0x3a1c0c0) 0(0x3a1c208)"));
    CHECK(strstr(ring, "dmem unit 0 at "));
    CHECK(strstr(ring, "areas=2 root="));
    CHECK(strstr(ring, "dmem unit 0 area 0: offset=1000 pa=80000000 len=10000000"));
    CHECK(strstr(ring, "dmem unit 0 area 1: offset=20000000 pa=90000000 len=30000000"));
    CHECK(strstr(ring, "dmem unit 3 at "));
    CHECK(strstr(ring, "dmem unit raw +120"));
    CHECK(strstr(ring, "dmem unit 0 available (16 KiB aligned): end rc=12 runs=2 total=18000 largest=10000 at offset 100000"));
    CHECK(strstr(ring, "dmem unit 0 available (2 MiB aligned): rc=0 largest=10000000 at offset 200000"));
    CHECK(strstr(ring, "dmem unit 1 available (16 KiB aligned): end rc=12 runs=0 total=0 largest=0 at offset 0"));
    CHECK(strstr(ring, "dmem unit 1 available (2 MiB aligned): rc=12 largest=0 at offset 0"));
    CHECK(!strstr(ring, "dmem node"));                                    /* without DMEMWALK no node is touched */
    /* DMEMWALK: root -> b, c (b points back at the root, which is not queued twice); three nodes; units 1..3 have a null root and are skipped */
    core_reset();
    kernel_reset();
    uap[PS5_UAP_STAGE] = 2 | ((unsigned long long)(PS5_STAGE_F_MEMSURVEY | PS5_STAGE_F_DMEMWALK) << PS5_STAGE_FLAG_SHIFT);
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_HELLO, td, uap), 0);
    CHECK_EQ(retval1(), ST(2, 2, PS5_E_OK));
    read_ring();
    CHECK(strstr(ring, "dmem walk unit 0: 3 nodes"));
    CHECK(strstr(ring, "dmem walk unit 1: root 0 is not a kernel pointer, skipped"));
    {
        const char *p = ring;
        int nodes_seen = 0;

        while ((p = strstr(p, "dmem node unit 0 depth")) != NULL) {
            nodes_seen++;
            p++;
        }
        CHECK_EQ(nodes_seen, 3);
    }
    munmap(units, 0x2000);
    munmap(dmap, 0x1000);
    munmap(vmc, 0x2000);
    munmap(vmv, 0xa000);
    munmap(ptp, 0x2000);
    munmap(gl1, 0x1000);
    munmap(gl2, 0x1000);
    munmap(code, 0x1000);
    if (avail_page != NULL)
        munmap(avail_page, 0x1000);
}

/* ROUTE stage + FINI over the fake kernel of tests/ps5_cfi_fake.h: every route (PS5_ROUTE_COUNT = 7) installed with the probe handler, read back, removed with the stock bytes verified; a stock-thunk refusal ends the run with
 * PS5_E_ROUTE and leaves nothing routed; FINI removes routes that are still installed and refuses (EBUSY, status 19) when one cannot be verified removed or while a socket upcall is still armed (all routes kept). */
extern void cfi_fake_setup(unsigned long long text);
extern void cfi_fake_unset(void);
extern int cfi_fake_landing(unsigned id, unsigned long long *handler);
extern int cfi_fake_mapping_stock(void);
extern void cfi_fake_break_thunk(unsigned id);
#include "ps5_cfi.h"
#include "ps5_ad_fdnet.h"

/* The fdnet adapter's raw entries for the FINI-with-armed-upcalls test below: the sockbuf mutex is a no-op, the Sony clear (0x534cc0) zeroes the slot and the flag. */
static void upc_lock(void *w, int opts, const char *file, int line) { (void)w; (void)opts; (void)file; (void)line; }
static void upc_raw_clear(void *so, int which)
{
    unsigned char *sb = (unsigned char *)so + (which == 1 ? 0x88 : 0x1d0);

    *(unsigned long long *)(sb + 0x108) = 0;
    *(unsigned long long *)(sb + 0x110) = 0;
    sb[0xf0] &= 0xdf;
}
static int upc_handler(void *so, void *arg, int waitflag) { (void)so; (void)arg; (void)waitflag; return 0; }
static unsigned char upc_so[150][0x400] __attribute__((aligned(16)));

static void test_route_stage(void)
{
    unsigned id;
    unsigned long long h;

    cfi_fake_setup(TEXT_BASE);
    core_reset();
    kernel_reset();
    uap[PS5_UAP_STAGE] = 2 | ((unsigned long long)PS5_STAGE_F_ROUTE << PS5_STAGE_FLAG_SHIFT);
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_HELLO, td, uap), 0);
    CHECK_EQ(retval1(), ST(2, 2, PS5_E_OK));
    for (id = 0; id < PS5_ROUTE_COUNT; id++)
        CHECK_EQ(cfi_fake_landing(id, &h), 2);                          /* every landing is stock again */
    CHECK(cfi_fake_mapping_stock());
    CHECK_EQ(ps5_cfi_routed(), 0);
    read_ring();
    CHECK(strstr(ring, "route 0 rc=0 thunk="));
    CHECK(strstr(ring, "route 5 rc=0 thunk="));
    CHECK(strstr(ring, "route 6 rc=0 thunk="));
    CHECK(strstr(ring, "route test ok: 7 routes installed, read back, removed"));
    /* a patched thunk: the install refuses (4), the test ends with PS5_E_ROUTE | id << 8 | code << 16 ... and nothing stays routed */
    cfi_fake_setup(TEXT_BASE);
    cfi_fake_break_thunk(PS5_ROUTE_TRAP);
    core_reset();
    kernel_reset();
    uap[PS5_UAP_STAGE] = 2 | ((unsigned long long)PS5_STAGE_F_ROUTE << PS5_STAGE_FLAG_SHIFT);
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_HELLO, td, uap), 0);
    CHECK_EQ(retval1(), ST(2, 2, PS5_E_ROUTE | ((unsigned long long)(PS5_ROUTE_TRAP | (4u << 8)) << 8)));
    CHECK_EQ(ps5_cfi_routed(), 0);
    for (id = 0; id < PS5_ROUTE_COUNT; id++)
        CHECK(id == PS5_ROUTE_TRAP || cfi_fake_landing(id, &h) == 2);
    CHECK(cfi_fake_mapping_stock());
    /* FINI with a route still installed (a run that was interrupted after installing): removed before the seal */
    cfi_fake_setup(TEXT_BASE);
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(2), ST(2, 2, PS5_E_OK));
    {
        const struct ps5_bases b = { TEXT_BASE, TEXT_BASE };

        CHECK_EQ(ps5_cfi_route(&b, PS5_ROUTE_SYSCALL, 0x1234), 0);
        CHECK_EQ(ps5_cfi_route(&b, PS5_ROUTE_SENDSIG, 0x5678), 0);
    }
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    uap[PS5_UAP_MAGIC] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(ps5_cfi_routed(), 0);
    CHECK_EQ(ps5_sealed, 1);
    CHECK_EQ(cfi_fake_landing(PS5_ROUTE_SYSCALL, &h), 2);
    CHECK(cfi_fake_mapping_stock());
    /* FINI beside a newer core: refused without a change while anything of the core runs; then only the landings that still lead into its own image become stock again */
    cfi_fake_setup(TEXT_BASE);
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(2), ST(2, 2, PS5_E_OK));
    {
        const struct ps5_bases b = { TEXT_BASE, TEXT_BASE };

        CHECK_EQ(ps5_cfi_route(&b, PS5_ROUTE_SYSCALL, ctx.module_base + 0x40), 0);
        CHECK_EQ(ps5_cfi_route(&b, PS5_ROUTE_SENDSIG, ctx.module_base + ctx.image_size), 0);    /* the newer core's: just past this image */
        CHECK_EQ(ps5_cfi_route(&b, PS5_ROUTE_TRAP, ctx.module_base - 8), 0);
    }
    uap[PS5_UAP_MAGIC] = 0;
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI_BESIDE, td, uap), 22);
    uap[PS5_UAP_OP] = PS5_OP_FINI_BESIDE;
    lkl_keep.life[LKL_LIFE_KTHREAD] = 1;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI_BESIDE, td, uap), LKL_EBUSY);
    CHECK_EQ(cfi_fake_landing(PS5_ROUTE_SYSCALL, &h), 1);
    CHECK_EQ(ps5_fini_partial, 0);
    lkl_keep.life[LKL_LIFE_KTHREAD] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI_BESIDE, td, uap), 0);
    CHECK_EQ(retval0(), PS5_FINI_RESULT);
    CHECK_EQ(ps5_sealed, 1);
    CHECK_EQ(ps5_cfi_routed(), 0);
    CHECK_EQ(cfi_fake_landing(PS5_ROUTE_SYSCALL, &h), 2);
    CHECK_EQ(cfi_fake_landing(PS5_ROUTE_SENDSIG, &h), 0);                        /* the gated stub, not stock */
    CHECK_EQ(cfi_fake_landing(PS5_ROUTE_TRAP, &h), 1);
    /* FINI with socket upcalls still armed: refused (EBUSY, PS5_E_FINI_ROUTES, detail 0x100 | min(live, 0xff), the ring line), the route stays installed and nothing is sealed (removing it would leave the armed
     * sockbufs on the stock thunk, whose landing is Sony's stripped int3 stub); once they are cleared FINI succeeds and removes the route */
    cfi_fake_setup(TEXT_BASE);
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(2), ST(2, 2, PS5_E_OK));
    {
        const struct ps5_bases b = { TEXT_BASE, TEXT_BASE };
        struct ps5_fdnet_raw raw;
        struct ps5_fdnet_stats fs;
        unsigned i;

        memset(&raw, 0, sizeof(raw));
        raw.mtx_lock = upc_lock;
        raw.mtx_unlock = upc_lock;
        raw.soupcall_clear = upc_raw_clear;
        raw.upcall_lo = TEXT_BASE + 0x2b7670;
        raw.upcall_n = 0xa5;
        ps5_ad_fdnet_bind_raw(&raw);
        memset(upc_so, 0, sizeof(upc_so));
        CHECK_EQ(ps5_cfi_route(&b, PS5_ROUTE_UPCALL, (unsigned long long)(unsigned long)&ps5_upcall_dispatch), 0);
        ps5_ki_soupcall_set(upc_so[0], 1, upc_handler, NULL);
        ps5_ad_fdnet_stats(&fs);
        CHECK_EQ(fs.upcall_live, 1);
        uap[PS5_UAP_OP] = PS5_OP_FINI;
        uap[PS5_UAP_MAGIC] = 0;
        CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
        CHECK_EQ(retval0(), 0);
        CHECK_EQ(retval1() & 0xffffff, PS5_E_FINI_ROUTES | (0x101ull << 8));
        CHECK_EQ(ps5_sealed, 0);
        CHECK_EQ(ps5_cfi_routed(), 1u << PS5_ROUTE_UPCALL);
        CHECK_EQ(cfi_fake_landing(PS5_ROUTE_UPCALL, &h), 1);                        /* the route is still there */
        read_ring();
        CHECK(strstr(ring, "ps5: FINI refused: 1 socket upcall record(s) still armed"));
        CHECK_EQ(ps5_fini_partial, 0);                                              /* taken by the precheck: nothing destructive ran, the core stays usable (R29) */
        /* 300 armed: the count in the status is clamped to 0xff, the ring line has the exact number */
        ps5_ki_soupcall_set(upc_so[0], 2, upc_handler, NULL);
        for (i = 1; i < 150; i++) {
            ps5_ki_soupcall_set(upc_so[i], 1, upc_handler, NULL);
            ps5_ki_soupcall_set(upc_so[i], 2, upc_handler, NULL);
        }
        ps5_ad_fdnet_stats(&fs);
        CHECK_EQ(fs.upcall_live, 300);
        CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
        CHECK_EQ(retval1() & 0xffffff, PS5_E_FINI_ROUTES | (0x1ffull << 8));
        CHECK_EQ(ps5_sealed, 0);
        CHECK_EQ(ps5_cfi_routed(), 1u << PS5_ROUTE_UPCALL);
        read_ring();
        CHECK(strstr(ring, "ps5: FINI refused: 300 socket upcall record(s) still armed"));
        CHECK_EQ(ps5_fini_partial, 0);
        for (i = 0; i < 150; i++) {
            ps5_ki_soupcall_clear(upc_so[i], 1);
            ps5_ki_soupcall_clear(upc_so[i], 2);
        }
        ps5_ad_fdnet_stats(&fs);
        CHECK_EQ(fs.upcall_live, 0);
    }
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);                           /* retry after the clear: succeeds, the route is removed */
    CHECK_EQ(ps5_cfi_routed(), 0);
    CHECK_EQ(ps5_sealed, 1);
    CHECK_EQ(cfi_fake_landing(PS5_ROUTE_UPCALL, &h), 2);
    CHECK(cfi_fake_mapping_stock());
    cfi_fake_unset();
}

/* ATTACH: route syscall 210 through a CFI thunk to lkl_ctl_entry, patch the ctl vector's slot with the thunk, attach it to the calling process; FINI restores the process vector and removes the route. */
extern int ps5_attach_run(void *td, const struct ps5_bases *b, unsigned long long *detail);
extern void ps5_detach_run(void *td);
extern int lkl_ctl_entry(void *td, struct lkl_sys_ctl_args *uap);
static int mtx_calls;
static void fake_mtx(void *lw, int opts, const char *file, int line) { (void)lw; (void)opts; (void)file; (void)line; mtx_calls++; }

/* A model of what 10.60's amd64_syscall (raw 0x42cfb0) does with the process vector's syscall slot before and around sy_call, from its disassembly: p_sysent -> sv_fetch_syscall_args must lie in the
 * CFI thunk table (raw 0x2b5980, 0x39c entries, "(f - table) ror 3 <= 0x39b", else the kernel panics); the slot's sy_thrcnt goes to syscall_thread_enter (raw 0x901fa0): bit 0 = static, ok;
 * bits 1/2 = absent/draining, ENOSYS; none of them = the stripped dynamic path, which panics (ud2); sy_call must lie in the same table.  Returns 0 or a reason. */
enum { SONY_OK = 0, SONY_FETCH_CFI = 1, SONY_THRCNT_PANIC = 2, SONY_THRCNT_ENOSYS = 3, SONY_CALL_CFI = 4, SONY_RANGE = 5 };
static int sony_dispatch_model(const unsigned char *v, unsigned code)
{
    const unsigned long long tb = TEXT_BASE + 0x2b5980ull;
    unsigned long long f, c, x;
    const unsigned char *callp, *table;
    unsigned thr;
    int size;

    f = *(const unsigned long long *)(v + lkl_core_kabi.sysentvec_sv_fetch_syscall_args);
    x = f - tb;
    if (((x >> 3) | (x << 61)) > 0x39b)
        return SONY_FETCH_CFI;
    size = *(const int *)(v + lkl_core_kabi.sysentvec_sv_size);
    table = *(const unsigned char *const *)(v + lkl_core_kabi.sysentvec_sv_table);
    if (code >= (unsigned)size)
        return SONY_RANGE;
    callp = table + (unsigned long long)code * lkl_core_kabi.sizeof_sysent;
    thr = *(const unsigned *)(callp + lkl_core_kabi.sysent_sy_thrcnt);
    if (!(thr & 1))
        return (thr & 6) ? SONY_THRCNT_ENOSYS : SONY_THRCNT_PANIC;
    c = *(const unsigned long long *)(callp + lkl_core_kabi.sysent_sy_call);
    x = c - tb;
    if (((x >> 3) | (x << 61)) > 0x39b)
        return SONY_CALL_CFI;
    return SONY_OK;
}

static void stock_fetch_slot(void)
{
    *(unsigned long long *)(lkl_keep.ctl_mem.vec + lkl_core_kabi.sysentvec_sv_fetch_syscall_args) = TEXT_BASE + PS5_TEXT_FETCH_THUNK;   /* the real stock vector's fetch slot (the fake kernel's is a plain function) */
}

static void test_attach(void)
{
    unsigned long long detail = 0, h;
    const struct ps5_bases b = { TEXT_BASE, TEXT_BASE };
    unsigned char *vec_now;

    cfi_fake_setup(TEXT_BASE);
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(2), ST(2, 2, PS5_E_OK));
    lkl_core_imports.mtx_lock_flags_ = (void *)fake_mtx;                 /* the proc lock imports are raw kernel entries: not callable in the host harness */
    lkl_core_imports.mtx_unlock_flags_ = (void *)fake_mtx;
    stock_fetch_slot();
    mtx_calls = 0;
    CHECK_EQ(*(unsigned long long *)(proc + PS5_PROC_SYSENT), (unsigned long long)(unsigned long)vec);                   /* native vector */
    CHECK_EQ(ps5_attach_run(td, &b, &detail), 0);
    CHECK_EQ(mtx_calls, 2);
    CHECK_EQ(cfi_fake_landing(PS5_ROUTE_SYSCALL, &h), 1);
    CHECK_EQ(h, (unsigned long long)(unsigned long)&lkl_ctl_entry);                                                   /* the landing jumps into lkl_ctl_entry */
    CHECK_EQ(ps5_cfi_routed(), 1u << PS5_ROUTE_SYSCALL);
    CHECK_EQ(*(unsigned long long *)(proc + PS5_PROC_SYSENT), lkl_keep.ctl_vec);                                         /* the process runs on the ctl vector */
    vec_now = (unsigned char *)(unsigned long)lkl_keep.ctl_vec;
    CHECK_EQ(*(unsigned long long *)(lkl_keep.ctl_mem.table + (unsigned long long)lkl_keep.sys_ctl_num * lkl_core_kabi.sizeof_sysent + lkl_core_kabi.sysent_sy_call),
             ps5_cfi_thunk(PS5_ROUTE_SYSCALL));                                                                       /* slot 210 = the THUNK, not the function */
    CHECK(vec_now != NULL && ps5_cfi_thunk(PS5_ROUTE_SYSCALL) == TEXT_BASE + 0x2b5aa8);
    /* the attached process's syscall 210 must survive Sony's dispatcher: the first console use died here with sy_thrcnt = 0 (syscall_thread_enter panics) */
    CHECK_EQ(sony_dispatch_model(vec_now, lkl_keep.sys_ctl_num), SONY_OK);
    CHECK_EQ(*(unsigned *)(lkl_keep.ctl_mem.table + (unsigned long long)lkl_keep.sys_ctl_num * lkl_core_kabi.sizeof_sysent + lkl_core_kabi.sysent_sy_thrcnt), 1u);
    CHECK_EQ(*(lkl_u8 *)(lkl_keep.ctl_mem.table + (unsigned long long)lkl_keep.sys_ctl_num * lkl_core_kabi.sizeof_sysent + lkl_core_kabi.sysent_sy_narg), 2);
    read_ring();
    CHECK(strstr(ring, "attach route rc=0 thunk="));
    CHECK(strstr(ring, "attach rc=0 already=0 syscall=210"));
    /* LKL_CTL_DETACH (syscall 210 op 15): hands the caller's vector back, idempotent, and refuses a vector that is neither ours nor the native one */
    {
        struct lkl_ctl_detach_args da;

        memset(&da, 0, sizeof(da));
        da.size = sizeof(da);
        CHECK_EQ(lkl_blob_ctl(td, LKL_CTL_DETACH, &da, LKL_CALL_KERNEL), 0);
        CHECK_EQ(da.out_was_attached, 1);
        CHECK_EQ(*(unsigned long long *)(proc + PS5_PROC_SYSENT), (unsigned long long)(unsigned long)vec);
        CHECK_EQ(lkl_blob_ctl(td, LKL_CTL_DETACH, &da, LKL_CALL_KERNEL), 0);
        CHECK_EQ(da.out_was_attached, 0);                                       /* already native */
        *(unsigned long long *)(proc + PS5_PROC_SYSENT) = 0xfeedf00dull * 8;
        CHECK_EQ(lkl_blob_ctl(td, LKL_CTL_DETACH, &da, LKL_CALL_KERNEL), LKL_EINVAL);
        CHECK_EQ(*(unsigned long long *)(proc + PS5_PROC_SYSENT), 0xfeedf00dull * 8);   /* untouched */
        *(unsigned long long *)(proc + PS5_PROC_SYSENT) = lkl_keep.ctl_vec;      /* back to attached for the FINI checks below */
    }
    /* a second attach is idempotent */
    CHECK_EQ(ps5_attach_run(td, &b, &detail), 0);                       /* the route exists already (PREPARE or an earlier attach): reused, not installed twice */
    CHECK_EQ(ps5_cfi_routed(), 1u << PS5_ROUTE_SYSCALL);
    /* FINI: vector back, route removed, sealed */
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    uap[PS5_UAP_MAGIC] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(*(unsigned long long *)(proc + PS5_PROC_SYSENT), (unsigned long long)(unsigned long)vec);
    CHECK_EQ(ps5_cfi_routed(), 0);
    CHECK_EQ(cfi_fake_landing(PS5_ROUTE_SYSCALL, &h), 2);
    CHECK_EQ(ps5_sealed, 1);
    /* a process that already put its own vector back (the loader's normal exit): FINI leaves its vector alone */
    cfi_fake_setup(TEXT_BASE);
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(2), ST(2, 2, PS5_E_OK));
    lkl_core_imports.mtx_lock_flags_ = (void *)fake_mtx;
    lkl_core_imports.mtx_unlock_flags_ = (void *)fake_mtx;
    stock_fetch_slot();
    CHECK_EQ(ps5_attach_run(td, &b, &detail), 0);
    *(unsigned long long *)(proc + PS5_PROC_SYSENT) = 0xfeedf00dull * 8;
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    uap[PS5_UAP_MAGIC] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(*(unsigned long long *)(proc + PS5_PROC_SYSENT), 0xfeedf00dull * 8);
    /* a slot the 10.60 kernel would panic on (sy_thrcnt without SY_THR_STATIC) is refused before any process carries the vector; the route is taken back */
    cfi_fake_setup(TEXT_BASE);
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(2), ST(2, 2, PS5_E_OK));
    lkl_core_imports.mtx_lock_flags_ = (void *)fake_mtx;
    lkl_core_imports.mtx_unlock_flags_ = (void *)fake_mtx;
    stock_fetch_slot();
    *(unsigned *)(lkl_keep.ctl_mem.table + (unsigned long long)lkl_keep.sys_ctl_num * lkl_core_kabi.sizeof_sysent + lkl_core_kabi.sysent_sy_thrcnt) = 0;
    CHECK_EQ(ps5_attach_run(td, &b, &detail), 22);
    CHECK_EQ(ps5_cfi_routed(), 0);
    CHECK_EQ(*(unsigned long long *)(proc + PS5_PROC_SYSENT), (unsigned long long)(unsigned long)vec);
    read_ring();
    CHECK(strstr(ring, "attach refused"));
    cfi_fake_unset();
}

#if PS5_CORE_STAGES >= 2
#include "ps5_exit.h"
/* BIND / process_exit: the core's lifetime is the controller process's.  A fake eventhandler list stands in for the kernel's. */
static struct {
    void (*fn)(void *, void *);
    void *arg, *tag;
    int prio, regs, deregs, finds, unlocks, locked, reg_fail, dead;
    char name[32];
    unsigned runcount, pauses, runcount_drop_after;          /* the runcount reaches 0 after that many pauses (0xffff: never) */
    void (*reboot_fn)(void *, void *);                       /* the second event, shutdown_pre_sync */
    int reboot_locked;
} feh;
static char feh_list[16], feh_entry[16], feh_reboot_list[16], feh_reboot_entry[16];
static void *feh_reg(const char *name, void (*fn)(void *, void *), const char *meta, void *arg, int prio)
{
    (void)meta;
    if (feh.reg_fail)
        return NULL;
    if (!strcmp(name, "shutdown_pre_sync")) {
        CHECK(feh.reboot_fn == NULL);
        feh.reboot_fn = fn;
        return feh_reboot_entry;
    }
    feh.regs++; feh.fn = fn; feh.arg = arg; feh.prio = prio; feh.dead = 0;
    strncpy(feh.name, name, sizeof(feh.name) - 1);
    return feh_entry;
}
static void *feh_find(const char *name)
{
    if (!strcmp(name, "shutdown_pre_sync")) { feh.reboot_locked = 1; return feh_reboot_list; }
    feh.finds++; if (strcmp(name, "process_exit")) return NULL; feh.locked = 1; return feh_list;
}
/* 10.60's eventhandler_deregister (raw 0x7593d0): list locked by the caller; it UNLOCKS it at its end; with runcount != 0 it marks the entry dead and SLEEPS until the runcount is 0 (modelled: a
 * call with runcount != 0 is a test failure, the code under test must not reach it: it would sleep inside FINI, and a self-deregistration from inside the handler would never wake). */
static void feh_dereg(void *list, void *tag)
{
    if (list == feh_reboot_list) {
        CHECK(tag == feh_reboot_entry && feh.reboot_locked && feh.reboot_fn != NULL);
        feh.reboot_fn = NULL;
        feh.reboot_locked = 0;
        return;
    }
    CHECK(list == feh_list && tag == feh_entry && feh.locked);
    CHECK_EQ(feh.runcount, 0);
    feh.deregs++;
    feh.dead = 1;
    feh.locked = 0;                                                     /* consumed */
}
static unsigned feh_runcount(void *list) { if (list == feh_reboot_list) return 0; CHECK(list == feh_list && feh.locked); return feh.runcount; }
static void feh_unlock(void *list) { CHECK(list == feh_list && feh.locked); feh.locked = 0; feh.unlocks++; }
static void feh_pause(void) { if (++feh.pauses >= feh.runcount_drop_after) feh.runcount = 0; }
static const struct ps5_exit_env feh_env = { feh_reg, feh_find, feh_dereg, feh_runcount, feh_unlock, feh_pause };
extern volatile void *ps5_teardown_td;

extern int lkl_dispatch(void *td, void *uap);

static void test_exit_bind(void)
{
    static unsigned char other_proc[16];
    const unsigned long long bind = (unsigned long long)PS5_STAGE_F_BIND << PS5_STAGE_FLAG_SHIFT;

    ps5_exit_set_env(&feh_env);
    /* BIND at stage 3 + KEEP: registered once, below the generic handlers, before BOOT */
    memset(&feh, 0, sizeof(feh));
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(3 | bind | ((unsigned long long)PS5_STAGE_F_KEEP << PS5_STAGE_FLAG_SHIFT)), ST(3, 3, PS5_E_OK));
    CHECK_EQ(feh.regs, 1);
    CHECK_EQ(strcmp(feh.name, "process_exit"), 0);
    CHECK(feh.prio > 0 && feh.prio < 0x2710);
    CHECK_EQ(feh.arg != NULL, 1);
    CHECK_EQ(ps5_exit_bound(), 1);
    CHECK_EQ(lkl_keep.state, LKL_STATE_RUNNING);                      /* KEEP: the guest runs on */
    /* A loader re-init must not HALT a still-bound controller or its guest. */
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    uap[PS5_UAP_MAGIC] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
    CHECK_EQ(fake_halt_calls + fake_teardown_calls, 0);
    CHECK_EQ(ps5_sealed, 0);
    CHECK_EQ(ps5_exit_bound(), 1);
    CHECK_EQ(lkl_keep.state, LKL_STATE_RUNNING);
    read_ring();
    CHECK(strstr(ring, "process_exit handler bound"));
    /* every process exit calls the handler: another process changes nothing */
    feh.fn(feh.arg, other_proc);
    CHECK_EQ(lkl_keep.state, LKL_STATE_RUNNING);
    CHECK_EQ(fake_halt_calls, 0);
    CHECK_EQ(ps5_exit_ran(), 0);
    feh.fn(feh.arg, NULL);
    CHECK_EQ(fake_halt_calls, 0);
    /* power off: the disks are frozen and the guest stays as it is; a panic (RB_NOSYNC) must not sleep */
    fake_storage_calls = 0;
    CHECK(feh.reboot_fn != NULL);
    feh.reboot_fn(feh.arg, (void *)0x104ul);
    CHECK_EQ(fake_storage_calls, 0);
    feh.reboot_fn(feh.arg, (void *)0x4000ul);
    CHECK_EQ(fake_storage_calls, 1);
    CHECK_EQ(fake_storage_cmd, LKL_STORAGE_FREEZE);
    CHECK_EQ(lkl_keep.state, LKL_STATE_RUNNING);
    /* the controller's exit: DEAD (reason CONTROLLER) first, then the bounded HALT with the exiting thread; its pauses are not interruptible while it runs */
    fake_halt_calls = fake_teardown_calls = fake_storage_calls = 0;
    fake_storage_err = LKL_EBUSY;                                      /* a freeze that does not end in time does not hold the exit up for ever */
    feh.fn(feh.arg, proc);
    CHECK_EQ(fake_storage_calls, 1);
    CHECK_EQ(fake_storage_cmd, LKL_STORAGE_FREEZE);
    CHECK_EQ(fake_storage_dead, 0);                                    /* while Linux still runs: DEAD stops it */
    CHECK_EQ(lkl_keep.dead_reason, LKL_HOST_DEAD_CONTROLLER);
    CHECK_EQ(fake_halt_calls, 0);                                      /* a DEAD core goes through the drain (no orderly Linux halt body: a power cut) */
    CHECK_EQ(fake_teardown_calls, 1);
    CHECK_EQ(fake_halt_timeout, PS5_EXIT_HALT_MS);
    CHECK_EQ(lkl_keep.state, LKL_STATE_DEAD);                          /* (the fake drain leaves the state; the real one ends HALTED) */
    CHECK_EQ(ps5_exit_ran(), 1);
    CHECK_EQ(ps5_exit_last_errno(), 0);
    CHECK(ps5_teardown_td == NULL);
    CHECK_EQ(fake_donor_exiting_in_teardown, 1);                       /* the GPU device's teardown must not wait for a server that was threads of this process */
    CHECK_EQ(lkl_host_donor_exiting, 0);
    read_ring();
    CHECK(strstr(ring, "process_exit: the controller process"));
    CHECK(strstr(ring, "HALT returned errno 0"));
    {   /* the exit-outcome channel: the policy counters are written into the core ring AFTER the HALT (the 9530 forwarder dies with the controller; the next loader session reads the ring out of the image) */
        extern int ps5_pri_exit_dump_calls;
        const char *dump = strstr(ring, "ps5: pri exit stub"), *halt = strstr(ring, "process_exit: HALT returned errno 0"), *first = strstr(ring, "process_exit: the controller process");

        CHECK_EQ(ps5_pri_exit_dump_calls, 1);
        CHECK(dump != NULL && first != NULL && halt != NULL && first < dump && dump < halt);
    }
    feh.fn(feh.arg, proc);                                            /* the handler fired once: a second call (another thread of the process, a recycled proc) is a no-op */
    CHECK_EQ(fake_teardown_calls, 1);
    /* the handler stays registered after it fired (a dead-registration from inside the invoke would sleep on its own runcount: 10.60's eventhandler_deregister waits for runcount 0): the fired
     * handler is disarmed, and FINI deregisters it exactly like an unfired one: list locked by the finder, deregister consumes the lock, NO second unlock (the double unlock after the
     * deregister was the cause of the FINI crashes after a fired handler: console boots E, G2, G2B) */
    CHECK_EQ(feh.deregs, 0);
    CHECK_EQ(ps5_exit_bound(), 1);
    {   /* a new session after a clean Quit: the previous controller exited and its handler fired, the registration is still there: another process BINDs without a FINI in between (g23 m3ap:
         * PS5_E_BIND detail 1), takes it over (no second registration), and its own exit runs the handler again; a LIVE controller still refuses a second BIND */
        static unsigned char td2[0x1000], proc2[16], td3[0x1000], proc3[16];
        struct ps5_bases bases2;

        memset(&bases2, 0, sizeof(bases2));
        *(void **)(td2 + PS5_TD_PROC) = proc2;
        *(void **)(td3 + PS5_TD_PROC) = proc3;
        CHECK_EQ(ps5_exit_bind(&bases2, td2), 0);
        CHECK_EQ(feh.regs, 1);                                                  /* the registration was reused */
        CHECK_EQ(ps5_exit_ran(), 0);
        CHECK_EQ(ps5_exit_bind(&bases2, td3), 1);                               /* the new controller is alive: one at a time */
        fake_teardown_calls = 0;
        feh.fn(feh.arg, proc);                                                  /* the OLD process again (a recycled proc): not the controller any more */
        CHECK_EQ(fake_teardown_calls, 0);
        feh.fn(feh.arg, proc2);
        CHECK_EQ(ps5_exit_ran(), 1);                                            /* the new controller's exit ran the handler */
        CHECK_EQ(ps5_exit_bind(&bases2, td3), 0);                               /* and a third session can bind again */
        feh.fn(feh.arg, proc3);
        CHECK_EQ(ps5_exit_ran(), 1);
        fake_teardown_calls = 1;
    }
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    uap[PS5_UAP_MAGIC] = 0;
    feh.finds = 0;
    feh.unlocks = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(feh.deregs, 1);
    CHECK_EQ(feh.dead, 1);
    CHECK_EQ(feh.unlocks, 0);                                         /* the deregister released the lock itself; nothing unlocked it again */
    CHECK_EQ(feh.locked, 0);
    CHECK_EQ(ps5_exit_bound(), 0);
    CHECK(feh.reboot_fn == NULL);
    CHECK_EQ(ps5_sealed, 1);

    /* A still-bound controller refuses FINI even if unrelated exits drain. */
    memset(&feh, 0, sizeof(feh));
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(3 | bind | ((unsigned long long)PS5_STAGE_F_KEEP << PS5_STAGE_FLAG_SHIFT)), ST(3, 3, PS5_E_OK));
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    uap[PS5_UAP_MAGIC] = 0;
    feh.runcount = 2;
    feh.runcount_drop_after = 3;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
    CHECK_EQ(feh.deregs, 0);
    CHECK_EQ(feh.pauses, 0);
    CHECK_EQ(ps5_exit_bound(), 1);
    CHECK_EQ(ps5_sealed, 0);
    feh.runcount = 0;
    feh.fn(feh.arg, proc);
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(feh.deregs, 1);
    CHECK_EQ(ps5_sealed, 1);

    /* a handler that is still running (runcount never drops): FINI refuses with PS5_E_FINI_EXIT, seals nothing, and a retry after it drained succeeds */
    memset(&feh, 0, sizeof(feh));
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(3 | bind | ((unsigned long long)PS5_STAGE_F_KEEP << PS5_STAGE_FLAG_SHIFT)), ST(3, 3, PS5_E_OK));
    feh.fn(feh.arg, proc);
    feh.runcount = 1;
    feh.runcount_drop_after = 0xffff;
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    uap[PS5_UAP_MAGIC] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
    CHECK_EQ(retval1() & 0xff, PS5_E_FINI_EXIT);
    CHECK_EQ(ps5_sealed, 0);
    CHECK_EQ(ps5_exit_bound(), 1);                                    /* not deregistered (a deregister with runcount != 0 would sleep): disarmed, still registered, retry allowed */
    CHECK_EQ(feh.deregs, 0);
    CHECK_EQ(feh.locked, 0);                                          /* every look took and released the list lock */
    feh.runcount = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(ps5_sealed, 1);

    /* stage 5 CONTROL: the app attaches to the core an earlier (payload) process INIT'd: only ATTACH / BIND, no INIT again */
    memset(&feh, 0, sizeof(feh));
    cfi_fake_setup(TEXT_BASE);
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(5 | bind), ST(0, 5, PS5_E_NOT_INIT));          /* nothing was INIT'd: refused, nothing registered */
    CHECK_EQ(feh.regs, 0);
    CHECK_EQ(run_stage(2), ST(2, 2, PS5_E_OK));                      /* the payload's run */
    lkl_core_imports.mtx_lock_flags_ = (void *)fake_mtx;
    lkl_core_imports.mtx_unlock_flags_ = (void *)fake_mtx;
    stock_fetch_slot();
    CHECK_EQ(run_stage(5 | ((unsigned long long)PS5_STAGE_F_KEEP << PS5_STAGE_FLAG_SHIFT)), ST(0, 5, PS5_E_FLAGS));   /* anything but ATTACH / BIND */
    CHECK_EQ(feh.regs, 0);
    {
        const unsigned init_calls_before = stub_called;

        CHECK_EQ(run_stage(5 | bind | ((unsigned long long)PS5_STAGE_F_ATTACH << PS5_STAGE_FLAG_SHIFT)), ST(5, 5, PS5_E_OK));
        CHECK_EQ(stub_called, init_calls_before);                    /* no BOOT/HALT/INIT work */
    }
    CHECK_EQ(feh.regs, 1);
    CHECK_EQ(ps5_exit_bound(), 1);
    CHECK_EQ(*(unsigned long long *)(proc + PS5_PROC_SYSENT), lkl_keep.ctl_vec);   /* the calling process carries the ctl vector */
    CHECK_EQ(lkl_keep.state, LKL_STATE_BOOTING);
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
    CHECK_EQ(ps5_exit_bound(), 1);
    feh.fn(feh.arg, proc);
    uap[PS5_UAP_MAGIC] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(ps5_exit_bound(), 0);
    cfi_fake_unset();

    /* PREPARE (the plain payload): INIT + the host layer (kproc) in THIS context, the guest not booted, the module left ACTIVE; the app's stage 5 attaches; FINI of the unbooted core tears the host layer down */
    memset(&feh, 0, sizeof(feh));
    cfi_fake_setup(TEXT_BASE);
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(2 | ((unsigned long long)PS5_STAGE_F_PREPARE << PS5_STAGE_FLAG_SHIFT)), ST(2, 2, PS5_E_OK));
    CHECK_EQ(fake_prepare_calls, 1);
    CHECK_EQ(fake_boot_calls, 0);
    CHECK_EQ(lkl_keep.state, LKL_STATE_BOOTING);
    CHECK_EQ(lkl_keep.prepared, 1);
    read_ring();
    CHECK(strstr(ring, "PREPARE errno 0"));
    {   /* PREPARE (the payload) installed every kernel text patch: the ctl slot and the five Linux-vector handlers all hold thunks of the CFI table, each landing jumps to the handler the vector
         * build stored; the 10.60 dispatcher model accepts both vectors */
        const unsigned long long want = (1u << PS5_ROUTE_COUNT) - 1;
        unsigned char *lv = lkl_keep.linux64_mem.vec, *lt = lkl_keep.linux64_mem.table;

        CHECK_EQ(ps5_cfi_routed(), want);
        CHECK_EQ(*(unsigned long long *)(lkl_keep.ctl_mem.table + (unsigned long long)lkl_keep.sys_ctl_num * lkl_core_kabi.sizeof_sysent + lkl_core_kabi.sysent_sy_call), ps5_cfi_thunk(PS5_ROUTE_SYSCALL));
        CHECK_EQ(*(unsigned long long *)(lt + lkl_core_kabi.sysent_sy_call), ps5_cfi_thunk(PS5_ROUTE_DISPATCH));
        CHECK_EQ(*(unsigned long long *)(lv + lkl_core_kabi.sysentvec_sv_fetch_syscall_args), ps5_cfi_thunk(PS5_ROUTE_FETCH));
        CHECK_EQ(*(unsigned long long *)(lv + lkl_core_kabi.sysentvec_sv_set_syscall_retval), ps5_cfi_thunk(PS5_ROUTE_RETVAL));
        CHECK_EQ(*(unsigned long long *)(lv + lkl_core_kabi.sysentvec_sv_sendsig), ps5_cfi_thunk(PS5_ROUTE_SENDSIG));
        CHECK_EQ(*(unsigned long long *)(lv + lkl_core_kabi.sysentvec_sv_trap), ps5_cfi_thunk(PS5_ROUTE_TRAP));
        CHECK_EQ(sony_dispatch_model(lv, 0), SONY_OK);
        {
            unsigned long long h;

            CHECK_EQ(cfi_fake_landing(PS5_ROUTE_DISPATCH, &h), 1);
            CHECK(h == (unsigned long long)(unsigned long)&lkl_dispatch);   /* the landing jumps to the handler the vector build stored */
            CHECK_EQ(cfi_fake_landing(PS5_ROUTE_UPCALL, &h), 1);
            CHECK(h == (unsigned long long)(unsigned long)&ps5_upcall_dispatch);   /* the socket-upcall landing jumps to the fdnet dispatcher; the adapters hand out its thunk */
            CHECK_EQ(ps5_cfi_thunk(PS5_ROUTE_UPCALL), TEXT_BASE + 0x2b7b18);
        }
        read_ring();
        CHECK(strstr(ring, "linux vector routed"));
    }
    lkl_core_imports.mtx_lock_flags_ = (void *)fake_mtx;
    lkl_core_imports.mtx_unlock_flags_ = (void *)fake_mtx;
    stock_fetch_slot();
    CHECK_EQ(run_stage(5 | ((unsigned long long)(PS5_STAGE_F_BIND | PS5_STAGE_F_ATTACH) << PS5_STAGE_FLAG_SHIFT)), ST(5, 5, PS5_E_OK));   /* the app */
    CHECK_EQ(ps5_cfi_routed(), (1u << PS5_ROUTE_COUNT) - 1u);        /* the app patched no kernel text (nothing new routed) */
    CHECK_EQ(fake_prepare_calls, 1);                                  /* stage 5 never prepares or boots */
    CHECK_EQ(ps5_exit_bound(), 1);
    fake_teardown_calls = 0;
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    uap[PS5_UAP_MAGIC] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), LKL_EBUSY);
    CHECK_EQ(fake_teardown_calls, 0);
    feh.fn(feh.arg, proc);
    CHECK_EQ(fake_teardown_calls, 0);            /* unbooted exit leaves PREPARE for FINI */
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);           /* HALT of a prepared, unbooted core: the host layer is finalised */
    CHECK_EQ(fake_teardown_calls, 1);
    CHECK_EQ(ps5_sealed, 1);
    cfi_fake_unset();
    /* a PREPARE the core refuses ends the run with PS5_E_PREPARE (detail = errno) and boots nothing */
    memset(&feh, 0, sizeof(feh));
    core_reset();
    kernel_reset();
    fake_prepare_err = 12;
    CHECK_EQ(run_stage(2 | ((unsigned long long)PS5_STAGE_F_PREPARE << PS5_STAGE_FLAG_SHIFT)), ST(2, 2, PS5_E_DETAIL(PS5_E_PREPARE, 12)));
    core_reset();
    kernel_reset();
    fake_prepare_err = 12;
    CHECK_EQ(run_stage(3), ST(2, 3, PS5_E_DETAIL(PS5_E_PREPARE, 12)));
    CHECK_EQ(fake_boot_calls, 0);

    /* BLKPROBE (L0): an implicit PREPARE, then the probe; a failing probe ends the run with PS5_E_BLKPROBE; the core stays prepared for FINI */
    memset(&feh, 0, sizeof(feh));
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(2 | ((unsigned long long)PS5_STAGE_F_BLKPROBE << PS5_STAGE_FLAG_SHIFT)), ST(2, 2, PS5_E_OK));
    CHECK_EQ(fake_prepare_calls, 1);
    CHECK_EQ(fake_blkprobe_calls, 1);
    CHECK_EQ(lkl_keep.prepared, 1);
    read_ring();
    CHECK(strstr(ring, "blkprobe result 00000000"));
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    uap[PS5_UAP_MAGIC] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    core_reset();
    kernel_reset();
    fake_blkprobe_result = PS5_BLKPROBE_CLOSE | (1u << 8) | (22u << 16);
    CHECK_EQ(run_stage(2 | ((unsigned long long)PS5_STAGE_F_BLKPROBE << PS5_STAGE_FLAG_SHIFT)), ST(2, 2, PS5_E_DETAIL(PS5_E_BLKPROBE, PS5_BLKPROBE_CLOSE | (1u << 8))));

    /* registration failure ends the run before anything else happens */
    memset(&feh, 0, sizeof(feh));
    feh.reg_fail = 1;
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(3 | bind), ST(2, 3, PS5_E_DETAIL(PS5_E_BIND, 2)));
    CHECK_EQ(fake_boot_calls, 0);
    CHECK_EQ(ps5_exit_bound(), 0);

    /* INIT-only core (stage 2): the controller's exit has nothing to stop and must not touch the state */
    memset(&feh, 0, sizeof(feh));
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(2 | bind), ST(2, 2, PS5_E_OK));
    feh.fn(feh.arg, proc);
    CHECK_EQ(fake_halt_calls, 0);
    CHECK_EQ(ps5_exit_ran(), 1);
    CHECK_EQ(lkl_keep.state, LKL_STATE_BOOTING);
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    uap[PS5_UAP_MAGIC] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);

    /* the controller exits while the guest does not stop at once: the handler does NOT return (the kernel would free the donor's memory under a live guest) until a bounded HALT succeeds; the RAM
     * cleanup runs only after that, and the exit is reported as finished with errno 0 */
    memset(&feh, 0, sizeof(feh));
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(3 | bind | ((unsigned long long)PS5_STAGE_F_KEEP << PS5_STAGE_FLAG_SHIFT)), ST(3, 3, PS5_E_OK));
    fake_halt_calls = fake_teardown_calls = fake_halt_boot_calls = 0;
    fake_fail_n = 3;
    feh.fn(feh.arg, proc);
    CHECK_EQ(fake_teardown_calls + fake_halt_calls + fake_halt_boot_calls, 4);                      /* three failed drains, then the one that worked */
    CHECK_EQ(fake_fail_n, 0);
    CHECK_EQ(ps5_exit_ran(), 1);
    CHECK_EQ(ps5_exit_last_errno(), 0);
    read_ring();
    CHECK(strstr(ring, "the core is not quiescent, this exit WAITS"));
    CHECK(strstr(ring, "HALT returned errno 0"));
    CHECK(strstr(ring, "this exit WAITS") < strstr(ring, "ram exit cleanup"));                       /* the RAM cleanup ran after the drain succeeded, not before */
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    uap[PS5_UAP_MAGIC] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    ps5_exit_set_env(NULL);
}
#endif

static void test_ps5_init(void)
{
    core_reset();
    kernel_reset();
    CHECK_EQ(ps5_init(&ctx, 0, 0), 0);
    CHECK_EQ(ps5_init(NULL, 0, 0), 22);
    ctx.abi_version = 3;
    CHECK_EQ(ps5_init(&ctx, 0, 0), 22);
}

#if PS5_CORE_STAGES >= 2
static int pause_calls, pause_interrupt_at = -1;
static int scripted_pause(void)
{
    return pause_calls++ == pause_interrupt_at ? 4 /* EINTR */ : 35 /* EWOULDBLOCK */;
}

/* Stage 3: BOOT of a bare guest, then HALT, in the one call. */
static void test_boot_stage(void)
{
    /* success: BOOT -> HALT, status says the run completed stage 3 */
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(3), ST(3, 3, PS5_E_OK));
    CHECK_EQ(retval0(), PS5_HELLO_RESULT);
    CHECK_EQ(fake_boot_calls, 1);
    CHECK_EQ(fake_halt_calls, 1);
    CHECK_EQ(fake_norder, 3);
    CHECK_EQ(fake_order[0], O_PREP);                                 /* the PS5 BOOT adopts a host layer PREPARE made */
    CHECK_EQ(fake_order[1], O_BOOT);
    CHECK_EQ(fake_order[2], O_HALT);
    CHECK_EQ(fake_boot_ram, 64ull << 20);                           /* the default */
    CHECK_EQ(fake_boot_flags, 0);                                   /* no mounts, no perf, no ONE_HOST_CPU (refused on the PS5) */
    CHECK_EQ(fake_boot_ndisks, 0);
    CHECK_EQ(fake_boot_netdev, 0);
    CHECK_EQ(lkl_keep.state, LKL_STATE_HALTED);
    read_ring();
    CHECK(strstr(ring, "BOOT ram=64 MiB"));
    CHECK(strstr(ring, "BOOT returned errno 0 state=2"));
    CHECK(strstr(ring, "HALT errno 0 state=4 unload_ok=1"));
    CHECK(!strstr(ring, "BOOT needs unadapted import"));

    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(3 | PS5_STAGE_CPUS_ALL), ST(3, 3, PS5_E_OK));
    CHECK_EQ(fake_boot_flags, LKL_BOOT_F_PS5_CPUS_ALL);
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(2 | PS5_STAGE_CPUS_ALL), ST(0, 2, PS5_E_STAGE));
    CHECK_EQ(run_stage(3 | (1ull << 32)), ST(0, 3, PS5_E_STAGE));
    CHECK_EQ(fake_boot_calls, 0);

    /* stage 4: BOOT, then the process-layer test, then HALT; a failing test HALTs the core first and reports PS5_E_PROCTEST */
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(4), ST(4, 4, PS5_E_OK));
    CHECK_EQ(fake_proctest_calls, 1);
    CHECK_EQ(fake_norder, 4);
    CHECK_EQ(fake_order[0], O_PREP);
    CHECK_EQ(fake_order[1], O_BOOT);
    CHECK_EQ(fake_order[2], O_PROC);
    CHECK_EQ(fake_order[3], O_HALT);
    core_reset();
    kernel_reset();
    fake_proctest_result = PS5_PROCTEST_FORK | (2u << 8) | (22u << 16);
    CHECK_EQ(run_stage(4), ST(3, 4, PS5_E_PROCTEST | ((unsigned long long)(PS5_PROCTEST_FORK | (2u << 8)) << 8)));
    CHECK_EQ(fake_halt_calls, 1);                                   /* the booted core is stopped before the failure is reported */
    CHECK_EQ(lkl_keep.state, LKL_STATE_HALTED);
    read_ring();
    CHECK(strstr(ring, "proctest result"));
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(4 | ((unsigned long long)PS5_STAGE_F_NOREAP << PS5_STAGE_FLAG_SHIFT)), ST(4, 4, PS5_E_OK));
    CHECK_EQ(fake_proctest_noreap, 1);
    /* stage 3 never runs it */
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(3), ST(3, 3, PS5_E_OK));
    CHECK_EQ(fake_proctest_calls, 0);

    /* the RAM size rides in bits 8..19 of the stage argument, clamped to 32 MiB .. 2 GiB */
    {
        static const struct { unsigned arg, mib; } ram[] = { { 1024, 1024 }, { 10, 32 }, { 4095, 2048 }, { 64, 64 }, { 2048, 2048 }, { 32, 32 } };

        for (unsigned i = 0; i < sizeof(ram) / sizeof(ram[0]); i++) {
            core_reset();
            kernel_reset();
            uap[PS5_UAP_STAGE] = 3 | ((unsigned long long)ram[i].arg << 8);
            CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_HELLO, td, uap), 0);
            CHECK_EQ(retval1(), ST(3, 3, PS5_E_OK));
            CHECK_EQ(fake_boot_ram, (unsigned long long)ram[i].mib << 20);
        }
    }

    /* KEEP: BOOT only, the guest stays RUNNING for a later FINI (S3b: the process that booted it is gone or killed) */
    core_reset();
    kernel_reset();
    uap[PS5_UAP_STAGE] = 3 | ((unsigned long long)PS5_STAGE_F_KEEP << PS5_STAGE_FLAG_SHIFT);
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_HELLO, td, uap), 0);
    CHECK_EQ(retval1(), ST(3, 3, PS5_E_OK));
    CHECK_EQ(fake_boot_calls, 1);
    CHECK_EQ(fake_halt_calls + fake_teardown_calls + fake_halt_boot_calls, 0);
    CHECK_EQ(lkl_keep.state, LKL_STATE_RUNNING);
    read_ring();
    CHECK(strstr(ring, "BOOT kept running"));
    uap[PS5_UAP_OP] = PS5_OP_FINI;                                  /* the later run */
    uap[PS5_UAP_MAGIC] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(fake_halt_calls, 1);
    CHECK_EQ(lkl_keep.state, LKL_STATE_SEALED);
    CHECK_EQ(ps5_sealed, 1);

    /* LINGER: the guest runs while the call sleeps; an interrupted sleep (the loader process was killed) skips the HALT and leaves it RUNNING for a later FINI; an uninterrupted one halts */
    {
        extern int (*ps5_test_pause)(void);

        pause_calls = 0; pause_interrupt_at = 3;
        ps5_test_pause = scripted_pause;
        core_reset();
        kernel_reset();
        uap[PS5_UAP_STAGE] = 3 | ((unsigned long long)PS5_STAGE_F_LINGER << PS5_STAGE_FLAG_SHIFT);
        CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_HELLO, td, uap), 0);
        CHECK_EQ(retval1(), ST(3, 3, PS5_E_OK));
        CHECK_EQ(pause_calls, 4);                                    /* three timeouts, the fourth was interrupted */
        CHECK_EQ(fake_halt_calls + fake_teardown_calls + fake_halt_boot_calls, 0);
        CHECK_EQ(lkl_keep.state, LKL_STATE_RUNNING);
        read_ring();
        CHECK(strstr(ring, "LINGER interrupted (4) after 3 s: no HALT"));
        uap[PS5_UAP_OP] = PS5_OP_FINI;                               /* the next process */
        uap[PS5_UAP_MAGIC] = 0;
        CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
        CHECK_EQ(fake_halt_calls, 1);
        CHECK_EQ(ps5_sealed, 1);
        pause_calls = 0; pause_interrupt_at = -1;                    /* never interrupted: the whole linger passes, then HALT */
        core_reset();
        kernel_reset();
        uap[PS5_UAP_STAGE] = 3 | ((unsigned long long)PS5_STAGE_F_LINGER << PS5_STAGE_FLAG_SHIFT);
        CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_HELLO, td, uap), 0);
        CHECK_EQ(retval1(), ST(3, 3, PS5_E_OK));
        CHECK_EQ(pause_calls, PS5_LINGER_S);
        CHECK_EQ(fake_halt_calls, 1);
        CHECK_EQ(lkl_keep.state, LKL_STATE_HALTED);
        ps5_test_pause = NULL;
    }

    /* BOOT refused before anything started (ENOMEM from the RAM/headroom reservation): the core is clean, no HALT needed, the run reports E_BOOT with the errno */
    core_reset();
    kernel_reset();
    fake_boot_err = 12;
    CHECK_EQ(run_stage(3), ST(2, 3, PS5_E_BOOT | (12u << 8)));
    CHECK_EQ(retval0(), PS5_HELLO_RESULT);                          /* still a successful hello: the loader decides from the status word */
    CHECK_EQ(fake_halt_calls + fake_teardown_calls, 0);
    CHECK_EQ(lkl_keep.state, LKL_STATE_BOOTING);
    read_ring();
    CHECK(strstr(ring, "BOOT returned errno 12 state=1"));

    /* BOOT that left the core DEAD: HALT drains it (teardown), the status still names the BOOT failure */
    core_reset();
    kernel_reset();
    fake_boot_err = 5;
    fake_boot_dead = 1;
    CHECK_EQ(run_stage(3), ST(2, 3, PS5_E_BOOT | (5u << 8)));
    CHECK_EQ(fake_teardown_calls, 1);

    /* HALT that fails or leaves something alive: E_HALT, the ring has the counters */
    core_reset();
    kernel_reset();
    fake_halt_err = LKL_EBUSY;
    CHECK_EQ(run_stage(3), ST(2, 3, PS5_E_HALT | ((unsigned long long)LKL_EBUSY << 8)));
    CHECK_EQ(lkl_keep.state, LKL_STATE_RUNNING);
    read_ring();
    CHECK(strstr(ring, "HALT errno 16"));

    /* ... and the later FINI drains it (HALT works now) and seals */
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    uap[PS5_UAP_MAGIC] = 0;
    fake_halt_err = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(ps5_sealed, 1);
}

/* Stage 6 (PS5_STAGE_LADDER, ps5_epladder.c): INIT, an implicit PREPARE without routes, ONE rung (number in bits 8..19 of the stage argument), no BOOT; the core is left prepared and the payload's
 * normal FINI stops it.  The rung itself is faked here (tests/ps5_epladder_host.c runs the real one). */
static void test_ladder_stage(void)
{
    static const unsigned rungs[] = { 1, 2, 3, 4, 5, 6, 7, 41, 4095 };

    CHECK_EQ(MAXS, 6);
    for (unsigned i = 0; i < sizeof(rungs) / sizeof(rungs[0]); i++) {
        const int routes = rungs[i] == PS5_EPLADDER_RUNG_USER;           /* rung 6 runs a user program on the Linux vector: its PREPARE installs the CFI routes, every other rung patches no kernel text */

        if (routes)
            cfi_fake_setup(TEXT_BASE);
        core_reset();
        kernel_reset();
        CHECK_EQ(run_stage(6 | ((unsigned long long)rungs[i] << 8)), ST(6, 6, PS5_E_OK));
        CHECK_EQ(routes ? ps5_cfi_routed() != 0 : ps5_cfi_routed() == 0, 1);
        if (routes) {
            read_ring();
            CHECK(strstr(ring, "ps5: linux vector routed:"));
        }
        CHECK_EQ(retval0(), PS5_HELLO_RESULT);
        CHECK_EQ(fake_epladder_calls, 1);
        CHECK_EQ(fake_epladder_rung, rungs[i]);
        CHECK_EQ(fake_epladder_prepared, 1);                         /* the implicit PREPARE ran before the rung */
        CHECK_EQ(fake_epladder_text, TEXT_BASE);                     /* the rung got the image base */
        CHECK_EQ(fake_prepare_calls, 1);
        CHECK_EQ(fake_norder, 2);
        CHECK_EQ(fake_order[0], O_PREP);
        CHECK_EQ(fake_order[1], O_LAD);
        CHECK_EQ(fake_boot_calls + fake_halt_calls + fake_proctest_calls + fake_blkprobe_calls, 0);
        CHECK_EQ(lkl_keep.state, LKL_STATE_BOOTING);
        CHECK_EQ(lkl_keep.prepared, 1);                              /* left prepared */
        read_ring();
        CHECK(strstr(ring, "ps5: epladder rung") && strstr(ring, "result 00000000"));
        uap[PS5_UAP_OP] = PS5_OP_FINI;                               /* the payload's normal FINI stops the prepared core */
        uap[PS5_UAP_MAGIC] = 0;
        fake_teardown_calls = 0;
        CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
        CHECK_EQ(retval0(), PS5_FINI_RESULT);
        CHECK_EQ(retval1(), ST(0, 0, PS5_E_OK));
        CHECK_EQ(fake_teardown_calls, 1);
        CHECK_EQ(ps5_sealed, 1);
        CHECK_EQ(ps5_cfi_routed(), 0);                               /* FINI removed whatever the rung's PREPARE routed */
        if (routes)
            cfi_fake_unset();
    }
    /* the MiB field is not a RAM size here: nothing is booted whatever it says */
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(6 | (64ull << 8)), ST(6, 6, PS5_E_OK));
    CHECK_EQ(fake_epladder_rung, 64);
    CHECK_EQ(fake_boot_calls, 0);
    /* rung 100 = the netprobe (ps5_netprobe.c; its real test is tests/ps5_netprobe_host.py): the ladder is not run, the PREPARE before it is */
    cfi_fake_setup(TEXT_BASE);
    core_reset();
    kernel_reset();
    CHECK_EQ(run_stage(6 | ((unsigned long long)PS5_NETPROBE_RUNG << 8)), ST(6, 6, PS5_E_OK));
    CHECK_EQ(fake_netprobe_calls, 1);
    CHECK(fake_netprobe_upcall_thunk != 0);                           /* console m3w: the probe's soupcall_set was refused (`thunk 0`) because PREPARE had installed no routes */
    CHECK_EQ(fake_netprobe_prepared, 1);
    CHECK_EQ(fake_epladder_calls, 0);
    CHECK_EQ(fake_prepare_calls, 1);
    read_ring();
    CHECK(strstr(ring, "ps5: netprobe result 00000000"));
    uap[PS5_UAP_OP] = PS5_OP_FINI;                                    /* FINI removes the routes the netprobe's PREPARE installed */
    uap[PS5_UAP_MAGIC] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(ps5_cfi_routed(), 0);
    cfi_fake_unset();
    cfi_fake_setup(TEXT_BASE);
    core_reset();
    kernel_reset();
    fake_netprobe_result = 0x00030504;                                /* step code 4, check 5, detail 3 */
    CHECK_EQ(run_stage(6 | ((unsigned long long)PS5_NETPROBE_RUNG << 8)), ST(2, 6, PS5_E_DETAIL(PS5_E_NETPROBE, 0x0504)));
    CHECK_EQ(fake_netprobe_calls, 1);
    CHECK_EQ(fake_epladder_calls, 0);
    fake_netprobe_result = 0;
    uap[PS5_UAP_OP] = PS5_OP_FINI;                                    /* FINI removes the routes the netprobe's PREPARE installed */
    uap[PS5_UAP_MAGIC] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(ps5_cfi_routed(), 0);
    cfi_fake_unset();
    /* a failing rung: PS5_E_EPLADDER (29), detail = result & 0xffff, the run stopped at INIT, the core still prepared for FINI */
    core_reset();
    kernel_reset();
    fake_epladder_result = PS5_EPLADDER_RUNG | (20u << 8) | (22u << 16);
    CHECK_EQ(run_stage(6 | (3ull << 8)), ST(2, 6, PS5_E_EPLADDER | ((unsigned long long)(PS5_EPLADDER_RUNG | (20u << 8)) << 8)));
    CHECK_EQ(PS5_E_EPLADDER, 29);
    CHECK_EQ(retval0(), PS5_HELLO_RESULT);
    CHECK_EQ(lkl_keep.prepared, 1);
    read_ring();
    CHECK(strstr(ring, "epladder rung 3 result 00161406"));
    uap[PS5_UAP_OP] = PS5_OP_FINI;
    uap[PS5_UAP_MAGIC] = 0;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_FINI, td, uap), 0);
    CHECK_EQ(retval0(), PS5_FINI_RESULT);
    /* a PREPARE the core refuses ends the run before the rung */
    core_reset();
    kernel_reset();
    fake_prepare_err = 12;
    CHECK_EQ(run_stage(6 | (1ull << 8)), ST(2, 6, PS5_E_DETAIL(PS5_E_PREPARE, 12)));
    CHECK_EQ(fake_epladder_calls, 0);
    /* a stage above 6 is still refused */
    core_reset();
    kernel_reset();
    uap[PS5_UAP_STAGE] = 7;
    CHECK_EQ(ps5_dispatch(&ctx, PS5_OP_HELLO, td, uap), 0);
    CHECK_EQ(retval1(), ST(0, 7, PS5_E_STAGE));
}
#endif

/* The stage scans a real mapped sopoll body, not the sparse fake text image.
 * Model the five discovery instruction windows and then disprove one offset;
 * an absent/mismatched layout must be rejected before any native field read. */
static void fixture_u32(unsigned char *p, unsigned value)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = (unsigned char)(value >> (i * 8));
}

static void test_sopoll_fixture(void)
{
    const struct ps5_bases b = { TEXT_BASE, TEXT_BASE };
    struct lkl_kimports imp;
    struct lkl_kabi abi;
    struct ps5_table_stats stats;
    ps5_u64 off = ps5_fw(PS5_FW_KIMPORTS_SOPOLL);
    unsigned char *page = mmap((void *)(unsigned long)(TEXT_BASE + (off & ~0xfffull)),
                               0x1000, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    unsigned char *body;
    unsigned snd = (unsigned)ps5_fw(PS5_FW_PS5_OFF_SB_SND_OFF);
    unsigned rcv = (unsigned)ps5_fw(PS5_FW_PS5_OFF_SB_RCV_OFF);
    static const unsigned char er[] =
        { 0x66, 0x41, 0x83, 0x7c, 0x24, 0, 0, 0x74, 0x03, 0x41, 0x89, 0xc6 };
    static const unsigned char rec[] =
        { 0x41, 0x8b, 0x8c, 0x24, 0, 0, 0, 0, 0x41, 0x3b, 0x8c, 0x24, 0, 0, 0, 0, 0x73, 0x11 };
    static const unsigned char send[] =
        { 0x41, 0x8b, 0x8c, 0x24, 0, 0, 0, 0, 0x41, 0x8b, 0x94, 0x24, 0, 0, 0, 0,
          0x41, 0x2b, 0x8c, 0x24, 0, 0, 0, 0, 0x41, 0x2b, 0x94, 0x24, 0, 0, 0, 0, 0x39, 0xd1 };
    static const unsigned char lowat[] =
        { 0x49, 0x63, 0x94, 0x24, 0, 0, 0, 0, 0x48, 0x39, 0xd1, 0x7d, 0x16 };
    static const unsigned char oob[] =
        { 0x49, 0x83, 0xbc, 0x24, 0, 0, 0, 0, 0, 0x75, 0x0b, 0x41, 0xf6, 0x84, 0x24, 0, 0, 0, 0, 0x40 };

    CHECK(page != MAP_FAILED);
    if (page == MAP_FAILED)
        return;
    body = page + (off & 0xfff);
    CHECK((off & 0xfff) + 512 <= 0x1000);
    memcpy(body + 16, er, sizeof(er));
    body[16 + 5] = (unsigned char)ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_ERROR);
    memcpy(body + 80, rec, sizeof(rec));
    fixture_u32(body + 80 + 4, (unsigned)ps5_fw(PS5_FW_HELPERS_SOCKET_SO_RCV_CC));
    fixture_u32(body + 80 + 12, (unsigned)ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_RCV_LOWAT));
    memcpy(body + 144, send, sizeof(send));
    fixture_u32(body + 144 + 4, (unsigned)ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_SND_HIWAT));
    fixture_u32(body + 144 + 12, (unsigned)ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_SND_MBMAX));
    fixture_u32(body + 144 + 20, (unsigned)ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_SND_CCC));
    fixture_u32(body + 144 + 28, (unsigned)ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_SND_MBCNT));
    memcpy(body + 208, lowat, sizeof(lowat));
    fixture_u32(body + 208 + 4, (unsigned)ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_SND_LOWAT));
    memcpy(body + 272, oob, sizeof(oob));
    fixture_u32(body + 272 + 4, (unsigned)ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_OOBMARK));
    fixture_u32(body + 272 + 15,
                rcv + (unsigned)ps5_fw(PS5_FW_HELPERS_SOCKET_SO_SND_STATE) - snd);
    ps5_tables_build(&b, &imp, &abi, &stats);
    CHECK_EQ(ps5_tables_verify_ready_layout(&abi, (const ps5_u8 *)1, 0), 0);
    CHECK_EQ(abi.sockbuf_sb_lowat, LKL_KABI_ABSENT);
    ps5_tables_build(&b, &imp, &abi, &stats);
    CHECK_EQ(ps5_tables_verify_ready_layout(&abi, body, 512), 1);
    body[144 + 20] ^= 1;
    ps5_tables_build(&b, &imp, &abi, &stats);
    CHECK_EQ(ps5_tables_verify_ready_layout(&abi, body, 512), 0);
    CHECK_EQ(abi.sockbuf_sb_lowat, LKL_KABI_ABSENT);
    body[144 + 20] ^= 1;
    /* bfs_fbc_sync: bound to the golden raw offset; the live-bytes check clears it when the code is absent, short or different.  A match against both kernel images is proven by
     * tests/ps5_bfs_sync_sig_host.py; here the stage scans a mapped page carrying the signature bytes (masked operands zero). */
    {
        static const unsigned char sig[0x76] = {
            0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x18, 0x48, 0x8d, 0x05, 0, 0, 0, 0, 0x49, 0x89, 0xfe, 0x48, 0x8d, 0x3d, 0, 0, 0, 0,
            0x31, 0xf6, 0x31, 0xd2, 0x31, 0xc9, 0x48, 0x8b, 0x00, 0x48, 0x89, 0x45, 0xd0, 0xe8, 0, 0, 0, 0, 0xbb, 0xa4, 0x00, 0x00, 0x00, 0x45, 0x31, 0xe4, 0xc7, 0x45, 0xc8, 0x00, 0x00, 0x00,
            0x00, 0x4c, 0x89, 0x75, 0xc0, 0xeb, 0, 0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00, 0x48, 0x8d, 0x3d, 0, 0, 0, 0, 0x31, 0xc0, 0xe8, 0, 0, 0, 0, 0x4c, 0x8b, 0x75, 0xc0, 0x48, 0x83,
            0xc3, 0x58, 0x41, 0xff, 0xc4, 0x48, 0x81, 0xfb, 0xa4, 0x84, 0x00, 0x00, 0x0f, 0x84, 0, 0, 0, 0
        };
        unsigned char zero[0x80] = { 0 };
        const ps5_u64 bfs = ps5_fw(PS5_FW_PS5_FUNC_BFS_FBC_SYNC);
        unsigned char *bp = mmap((void *)(unsigned long)(TEXT_BASE + (bfs & ~0xfffull)), 0x1000, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);

        CHECK(bp != MAP_FAILED);
        if (bp != MAP_FAILED) {
            memcpy(bp + (bfs & 0xfff), sig, sizeof(sig));
            ps5_tables_build(&b, &imp, &abi, &stats);
            CHECK_EQ((ps5_u64)(unsigned long)imp.bfs_fbc_sync, b.text + 0x8aeb20);
            CHECK_EQ(ps5_tables_verify_bfs_sync(&imp, bp + (bfs & 0xfff), 0x1000 - (bfs & 0xfff)), 1);
            CHECK_EQ(imp.bfs_fbc_sync != NULL, 1);
            bp[(bfs & 0xfff) + 0x34] ^= 1;                                  /* a byte that is not masked */
            CHECK_EQ(ps5_tables_verify_bfs_sync(&imp, bp + (bfs & 0xfff), 0x1000 - (bfs & 0xfff)), 0);
            CHECK_EQ(imp.bfs_fbc_sync == NULL, 1);
            bp[(bfs & 0xfff) + 0x34] ^= 1;
        }
        ps5_tables_build(&b, &imp, &abi, &stats);
        CHECK_EQ(ps5_tables_verify_bfs_sync(&imp, NULL, 0), 0);
        CHECK_EQ(imp.bfs_fbc_sync == NULL, 1);
        ps5_tables_build(&b, &imp, &abi, &stats);
        CHECK_EQ(ps5_tables_verify_bfs_sync(&imp, sig, 0x40), 0);           /* too short */
        ps5_tables_build(&b, &imp, &abi, &stats);
        CHECK_EQ(ps5_tables_verify_bfs_sync(&imp, zero, sizeof(zero)), 0);   /* different bytes */
        CHECK_EQ(imp.bfs_fbc_sync == NULL, 1);
    }
}

int main(void)
{
    if (ps5_fw_bind_golden()) {
        fprintf(stderr, "golden firmware table binding failed\n");
        return 1;
    }
    void *clock_page = (void *)(TEXT_BASE + (ps5_fw(PS5_FW_SYMBOL_STATHZ) & ~0xfffull));

    if (mmap(clock_page, 0x1000, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED) {
        perror("mock stathz");
        return 1;
    }
    test_ps5_init();
    test_args_stage();
    test_tables();
    test_sopoll_fixture();
    test_bind_and_init();
    test_init_refusal();
    test_fini();
    test_fini_halt();
    test_memsurvey();
    test_route_stage();
    test_attach();
#if PS5_CORE_STAGES >= 2
    test_exit_bind();
#endif
#if PS5_CORE_STAGES >= 2
    test_boot_stage();
    test_ladder_stage();
#endif
    printf("ps5_shim_host staged: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
