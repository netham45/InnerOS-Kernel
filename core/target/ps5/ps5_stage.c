/*
 * ps5_stage.c - the staged first bring-up of the core on the PS5 (docs/PS5_PORT_PLAN.md 3.3, docs/PS5_FIRST_CORE_RUN.md).
 *
 * Runs inside the loader's 504 call, in the runtime process's own syscall context, on that thread's kernel stack.  Every
 * console run is one boot (one init per boot unless the loader's re-init is armed), and each stage adds exactly one
 * class of risk to the previous one:
 *
 *   ARGS  reads the module context, the six register arguments and the live thread's td -> proc -> sysentvec -> fetch
 *         chain; compares the loader's text base with the stock fetch pointer.  Stores nothing but td_retval.
 *   BIND  enters the core for the first time through the public entry (self-relocation: the first stores into the
 *         image's RW pages, which only the loader's option-A permissions make writable), builds the PS5 import and ABI
 *         tables from the bases and validates them with the core's own INIT validator.  No kernel function is called.
 *   INIT  LKL_CTL_INIT with kernel pointers: the core copies the caller's sysentvec and sysent table (read-only use of the
 *         runtime process's private clone) into its static blob vectors.  STATE and LIFECYCLE are read back.
 *   BOOT  (PS5_CORE_STAGES=2 builds only) LKL_CTL_BOOT of a bare guest (no disks, no mounts, no network), then HALT in the same call: the guest kernel
 *         starts and prints into the ring, then it is stopped, joined and released.  Every BOOT import is bound (boot_blockers() proves it before the call).
 *
 * The result of every run is td_retval[0] = the loader's hello value with errno 0 (so the loader's one-shot hello succeeds
 * and the run continues to its read-out) and td_retval[1] = PS5_STATUS(...) (rdx after the syscall); the log ring in the
 * image holds the text record the loader reads back with kernel_copyout (header.log_off/log_size).
 */
#include "ps5_abi.h"
#include "ps5_tables.h"
#include "ps5_fw.h"
#include "../../../ps5/fw/table/ps5_fw_table.h"
#include "lkl_keep.h"
#include "lkl_target.h"
#include "lkl_host.h"
#include "ps5_adapt.h"
#include "ps5_mm_selftest.h"
#include "ps5_ram_selftest.h"
#include "ps5_cfi.h"
#include "ps5_ad_fdnet.h"
#include "ps5_proctest.h"
#include "ps5_exit.h"
#include "ps5_blkprobe.h"
#include "ps5_ptpool.h"
#include "ps5_ram.h"
#include "ps5_ampr_diag.h"
#include "ps5_hwdecomp.h"
#include "ps5_hwdiag.h"
#include "ps5_ds4.h"
#include "lkl_target.h"

/* The header's `align` field is the target's value (core/entry/blob_header.c).  The check lives here, in the PS5 target code, so that the portable core files gain no new inline contract. */
_Static_assert(LKL_TARGET_BLOB_ALIGN >= 4096 && LKL_TARGET_BLOB_ALIGN <= LKL_BLOB_ALIGN && (LKL_TARGET_BLOB_ALIGN & (LKL_TARGET_BLOB_ALIGN - 1)) == 0, "target image alignment");
#include "ps5_epladder.h"
#include "ps5_netprobe.h"

#ifndef PS5_CORE_STAGES
#define PS5_CORE_STAGES 1
#endif
/* PS5_CORE_STAGES: 1 = stages 0..2 (ARGS, BIND, INIT); 2 = plus stage 3 (BOOT + HALT). */
#define PS5_CORE_STAGE_MAX (PS5_CORE_STAGES >= 2 ? PS5_STAGE_LADDER : PS5_STAGE_INIT)

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;
/* TEMPORARY 10.60 panic diagnostic (core/target/ps5_diag/ps5_panicdiag.c); absent in host builds that do not link it. */
extern int ps5_panicdiag_install(const struct ps5_bases *b) __attribute__((weak));
extern int ps5_panicdiag_remove(const struct ps5_bases *b) __attribute__((weak));
/* Panic dump / graceful reset (core/target/ps5_diag/ps5_panicdump.c): stage word bits 48..55 select its mode and one-shot actions (ps5_panicdump.h); armed by ps5_panicdiag_install. */
/* 10.60 GPU hang capture (core/target/ps5_diag/ps5_gpuhang.c); absent in host builds that do not link it. */
extern int ps5_gpuhang_install(const struct ps5_bases *b) __attribute__((weak));
extern void ps5_gpuhang_remove(void) __attribute__((weak));
extern void ps5_panicdiag_leave(const struct ps5_bases *b) __attribute__((weak));
extern int lkl_blob_ctl(void *td, unsigned op, void *arg, unsigned cf) LKL_HIDDEN;

int lkl_target_boot_blocked(void);
volatile ps5_u32 ps5_fini_partial LKL_HIDDEN;   /* FINI passed its precheck and its first destructive step (exit handler unbound) but did not seal: the core is HALF-FINALIZED (its CFI routes may be gone) and must neither BIND nor BOOT (g24: a battery BOOT on such a core took the console down) */
volatile ps5_u32 ps5_sealed LKL_HIDDEN;        /* set by a successful FINI; entry_ps5.S reads it first */

/* Private state of the run: BSS, so it exists only after the loader published the RW pages (BIND and later). */
static struct lkl_kimports ps5_imports;
static struct lkl_kabi ps5_kabi;
static struct ps5_table_stats ps5_stats;
static struct ps5_bases ps5_saved_bases;        /* kept for FINI, which gets no bases from the loader */

#ifdef LKL_SMP
/* Only loader dispatch (504), not guest syscalls/projections. Pre-BIND
 * cannot use host locks or relocated pointers; fail competing calls. */
static ps5_u32 stage_busy;
static int stage_claim(void)
{
    ps5_u32 zero = 0;

    if (!__atomic_compare_exchange_n(&stage_busy, &zero, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return LKL_EBUSY;
    if (__atomic_load_n(&ps5_sealed, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&stage_busy, 0, __ATOMIC_RELEASE);
        return LKL_ENXIO;
    }
    return 0;
}
#endif

static int kptr(ps5_u64 p)
{
    return PS5_KPTR_OK(p);
}

static ps5_u64 rd64(ps5_u64 addr)
{
    return *(const volatile ps5_u64 *)addr;
}

/* The stock sv_fetch_syscall_args slot of the runtime process's vector: the function itself, or (10.60 retail, observed) its CFI thunk `jmp rel32` whose target is the
 * function.  The thunk is read only after the slot is exactly where the survey puts it, so the five bytes are kernel text. */
static int fetch_slot_ok(ps5_u64 slot, ps5_u64 text, const ps5_u8 *wire)
{
    size_t len;
    const volatile ps5_u8 *t;
    const ps5_u8 *stock;
    if (slot == text + ps5_fw_table_scalar(wire, PS5_FW_PS5_FUNC_FETCH_SYSCALL_ARGS))
        return 1;
    if (slot != text + ps5_fw_table_scalar(wire, PS5_FW_PS5_FUNC_FETCH_SYSCALL_ARGS_THUNK))
        return 0;
    t = (const volatile ps5_u8 *)(unsigned long)slot;
    stock = ps5_fw_table_bytes(wire, PS5_FW_PS5_BYTES_STOCK_FETCH_THUNK, &len);
    for (size_t i = 0; i < len; ++i)
        if (t[i] != stock[i])
            return 0;
    return 1;
}

static void set_result(void *td, ps5_u64 value0, ps5_u64 status)
{
    const ps5_u64 off = ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_RETVAL);
    *(volatile ps5_u64 *)((char *)td + off) = value0;
    *(volatile ps5_u64 *)((char *)td + off + sizeof(ps5_u64)) = status;
}

static void set_result_wire(const ps5_u8 *wire, void *td, ps5_u64 value0, ps5_u64 status)
{
    const ps5_u64 off = ps5_fw_table_scalar(wire, PS5_FW_KABI_OFFSET_THREAD_TD_RETVAL);
    *(volatile ps5_u64 *)((char *)td + off) = value0;
    *(volatile ps5_u64 *)((char *)td + off + sizeof(ps5_u64)) = status;
}

static int finish_wire(const ps5_u8 *wire, void *td, unsigned req, unsigned done, ps5_u64 code)
{
    set_result_wire(wire, td, PS5_HELLO_RESULT, PS5_STATUS(PS5_CORE_STAGE_MAX, done, req, code));
    return 0;
}

#if PS5_CORE_STAGE_MAX >= PS5_STAGE_BOOT
static int finish(void *td, unsigned req, unsigned done, ps5_u64 code)
{
    set_result(td, PS5_HELLO_RESULT, PS5_STATUS(PS5_CORE_STAGE_MAX, done, req, code));
    return 0;
}
#endif

/* The imports the BOOT path calls (grep of host_ki->/lki-> over core/host and core/entry; endpoint/process/vector/net/mm code is not reached by a BOOT
 * without a task).  Every one is now bound to a raw entry or an adapter; the check stays so that a future table change that returns one to a refusal thunk
 * is caught before BOOT runs. */
static const char *const boot_needs[] = {
    "PHYS_TO_VM_PAGE", "_sleep", "arc4rand", "callout_init", "callout_reset_sbt_on", "callout_stop_safe", "free", "kproc_kthread_add",
    "kthread_exit", "kva_alloc", "kva_free", "m_lkl", "malloc", "mp_ncpus", "mtx_destroy_", "mtx_init", "mtx_lock_flags_",
    "mtx_unlock_flags_", "nanotime", "nanouptime", "page_block_alloc", "page_block_free", "pause_sbt", "pmap_qenter", "pmap_qremove",
    "wakeup", "wakeup_one", "copyin", "copyout",
};

static int streq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

#if LKL_TARGET_CENSUS
/* One ring line with every counter that could accumulate across the sessions of a console boot (LKL_CENSUS): the lifecycle counters (zero before PREPARE: the host is not up), the page-table pool, the RAMMAP
 * exports.  Counters only; no allocation, no kernel call beyond the blob's own ctl. */
static void ps5_census(void *td, const char *where)
{
    struct lkl_ctl_lifecycle_args lc;
    struct ps5_ptpool p;
    ps5_u64 xb = 0;
    unsigned xn = 0;

    lkl_zero(&lc, sizeof(lc));
    lc.size = sizeof(lc);
    (void)lkl_blob_ctl(td, LKL_CTL_LIFECYCLE, &lc, LKL_CALL_KERNEL);
    if (ps5_ptpool_read(&p) != 0)
        lkl_zero(&p, sizeof(p));
    ps5_ram_export_totals(&xb, &xn);
    lkl_printf("ps5: census %s: state=%u proc_vec=%u kthread=%u callout=%u upcall=%u in_blob=%u wired=%llu ptpool_free=%u ptres_free=%u exports=%u/%llu\n", where, lc.state, lc.nproc_vec, lc.nkthread, lc.ncallout,
               lc.nupcall, lc.nin_blob, lc.mem_wired_bytes, p.free, ps5_ptres_active() ? ps5_ptres_free() : 0u, xn, xb);
}
#define PS5_CENSUS(td, where) ps5_census((td), (where))
#else
#define PS5_CENSUS(td, where) ((void)0)
#endif

static int boot_blockers(void)
{
    const char *names[64];
    ps5_u32 n = ps5_tables_refused(&ps5_imports, names, 64), i, j, blockers = 0;

    for (i = 0; i < n && i < 64; i++)
        for (j = 0; j < sizeof(boot_needs) / sizeof(boot_needs[0]); j++)
            if (streq(names[i], boot_needs[j])) {
                lkl_printf("ps5:   BOOT needs unadapted import: %s\n", names[i]);
                blockers++;
            }
    lkl_printf("ps5: BOOT imports: all bound (%u unadapted); %u of %u required imports are refusal thunks overall (not on the BOOT path)\n", blockers, n,
               (unsigned)(ps5_stats.raw + ps5_stats.adapted + n));
    return (int)blockers;
}

/* PS5_STAGE_F_MEMSURVEY: what the page allocator really hands out (the number that decides how big a guest fits).  Runs after INIT, before BOOT, at most 256 MiB of 1 MiB runs
 * and 256 MiB of single pages per class, never zeroes, gives everything back before it returns. */
/* ROUTE: install every route with a probe handler (never called), verify the
 * plain or sendsig-gated landing bytes, remove all routes and verify the stock
 * thunks. Any refusal or mismatch ends with PS5_E_ROUTE. */
static int ps5_route_probe_handler(void)
{
    return 0;
}

static int run_routetest(const struct ps5_bases *b, ps5_u64 *detail)
{
    unsigned id, k;
    int bad = 0;

    for (id = 0; id < PS5_ROUTE_COUNT; id++) {
        const int rc = ps5_cfi_route(b, id, (ps5_u64)(unsigned long)ps5_route_probe_handler);
        const ps5_u64 thunk = ps5_cfi_thunk(id);

        lkl_printf("ps5: route %u rc=%d thunk=%llx\n", id, rc, thunk);
        if (rc != 0) {
            *detail = id | ((ps5_u64)rc << 8);
            bad = 1;
            break;
        }
        if (ps5_cfi_verify_landing(b, id, (ps5_u64)(unsigned long)ps5_route_probe_handler, 1) != 0) {
            lkl_printf("ps5: route %u landing does not hold the stub\n", id);
            *detail = id | (0xffull << 8);
            bad = 1;
            break;
        }
    }
    k = ps5_cfi_remove_all(b);
    if (k != 0) {
        lkl_printf("ps5: route removal left %u routed\n", k);
        *detail = 0xff | ((ps5_u64)k << 8);
        return 1;
    }
    for (id = 0; !bad && id < PS5_ROUTE_COUNT; id++)
        if (ps5_cfi_verify_landing(b, id, 0, 0) != 0) {
            lkl_printf("ps5: route %u thunk is not stock after removal\n", id);
            *detail = id | (0xfeull << 8);
            return 1;
        }
    if (!bad)
        lkl_printf("ps5: route test ok: %u routes installed, read back, removed, stock bytes verified\n", (unsigned)PS5_ROUTE_COUNT);
    return bad;
}

extern int lkl_ctl_entry(void *td, struct lkl_sys_ctl_args *uap) LKL_HIDDEN;

/* ATTACH (docs/PS5_PORT_PLAN.md 3.3 item 4, with the runtime process as the controller): the core's ctl vector is a clone of the vector this thread's process runs on, plus slot sys_ctl_num ->
 * lkl_ctl_entry.  The 10.60 kernel range-checks the callee of sy_call, so the slot holds the routed THUNK; the landing jumps into lkl_ctl_entry (same C ABI: td, uap).  Returns 0 or
 * PS5_E_ATTACH detail bits (step | code << 8). */
/* Route syscall 210 (the ctl slot of the core's cloned vector) to lkl_ctl_entry.  Kernel text patching: from the plain payload (PREPARE) so that the app never needs kernel write access.
 * 0 or the mechanism's code (detail: 1 | code << 8). */
static int ps5_ctl_route_install(const struct ps5_bases *b, ps5_u64 *detail)
{
    const unsigned num = lkl_keep.sys_ctl_num;
    int rc;

    if (ps5_cfi_thunk(PS5_ROUTE_SYSCALL) != 0)
        return 0;                                       /* PREPARE did it already */
    rc = ps5_cfi_route(b, PS5_ROUTE_SYSCALL, (ps5_u64)(unsigned long)&lkl_ctl_entry);
    lkl_printf("ps5: attach route rc=%d thunk=%llx\n", rc, ps5_cfi_thunk(PS5_ROUTE_SYSCALL));
    if (rc) {
        *detail = 1 | ((ps5_u64)rc << 8);
        return rc;
    }
    *(volatile ps5_u64 *)(lkl_keep.ctl_mem.table + (ps5_u64)num * ps5_kabi.sizeof_sysent + ps5_kabi.sysent_sy_call) = ps5_cfi_thunk(PS5_ROUTE_SYSCALL);
    return 0;
}

extern int lkl_dispatch(void *td, void *uap) LKL_HIDDEN;

/* The Linux vector's kernel-called handlers (dispatcher slot 0, sv_fetch_syscall_args, sv_set_syscall_retval, sv_sendsig, sv_trap) are range-checked by 10.60 like sy_call: each field gets the
 * thunk of a CFI route whose landing jumps to the handler the vector build stored.  sv_thread_detach keeps the NATIVE value (no thunk left; first-ELF item).  Installed together with the ctl route by
 * PREPARE in the plain payload; FINI removes every route. */
static int ps5_linux_vec_route(const struct ps5_bases *b, ps5_u64 *detail)
{
    ps5_u8 *v = lkl_keep.linux64_mem.vec, *t = lkl_keep.linux64_mem.table;
    const struct { unsigned id; ps5_u64 *slot; } r[] = {
        { PS5_ROUTE_DISPATCH, (ps5_u64 *)(t + ps5_kabi.sysent_sy_call) },
        { PS5_ROUTE_FETCH,    (ps5_u64 *)(v + ps5_kabi.sysentvec_sv_fetch_syscall_args) },
        { PS5_ROUTE_RETVAL,   (ps5_u64 *)(v + ps5_kabi.sysentvec_sv_set_syscall_retval) },
        { PS5_ROUTE_SENDSIG,  (ps5_u64 *)(v + ps5_kabi.sysentvec_sv_sendsig) },
        { PS5_ROUTE_TRAP,     (ps5_u64 *)(v + ps5_kabi.sysentvec_sv_trap) },
    };
    unsigned i;
    int rc;

    if (v == 0 || t == 0 || lkl_keep.linux64_vec == 0)
        return 22;
    for (i = 0; i < sizeof(r) / sizeof(r[0]); i++) {
        rc = ps5_cfi_route(b, r[i].id, *(volatile ps5_u64 *)r[i].slot);
        if (rc) {
            (void)ps5_cfi_remove_all(b);
            *detail = (ps5_u64)r[i].id | ((ps5_u64)rc << 8);
            return rc;
        }
    }
    for (i = 0; i < sizeof(r) / sizeof(r[0]); i++)
        *(volatile ps5_u64 *)r[i].slot = ps5_cfi_thunk(r[i].id);
    if (ps5_kabi.sysentvec_sv_thread_detach != LKL_KABI_ABSENT && lkl_keep.native_vec != 0)
        *(volatile ps5_u64 *)(v + ps5_kabi.sysentvec_sv_thread_detach) = rd64(lkl_keep.native_vec + ps5_kabi.sysentvec_sv_thread_detach);
    lkl_printf("ps5: linux vector routed: dispatch=%llx fetch=%llx retval=%llx sendsig=%llx trap=%llx\n", ps5_cfi_thunk(PS5_ROUTE_DISPATCH), ps5_cfi_thunk(PS5_ROUTE_FETCH),
               ps5_cfi_thunk(PS5_ROUTE_RETVAL), ps5_cfi_thunk(PS5_ROUTE_SENDSIG), ps5_cfi_thunk(PS5_ROUTE_TRAP));
    return 0;
}

/* The socket-upcall route (docs/ps5_ad/upcall.md): the 10.60 wake path range-checks sb_upcall against the 0xa5 thunks of the table at 0x2b7670, so the fdnet adapters store this ONE thunk for every handler of the core and
 * its landing jumps to ps5_upcall_dispatch, which calls the handler named by the record the adapters stored as the argument.  Installed first so a refusal leaves nothing else changed; PREPARE in the plain payload only; FINI removes it. */
static int ps5_upcall_route_install(const struct ps5_bases *b, ps5_u64 *detail)
{
    int rc;

    if (ps5_cfi_thunk(PS5_ROUTE_UPCALL) != 0)
        return 0;
    rc = ps5_cfi_route(b, PS5_ROUTE_UPCALL, (ps5_u64)(unsigned long)&ps5_upcall_dispatch);
    lkl_printf("ps5: upcall route rc=%d thunk=%llx\n", rc, ps5_cfi_thunk(PS5_ROUTE_UPCALL));
    if (rc)
        *detail = (ps5_u64)PS5_ROUTE_UPCALL | ((ps5_u64)rc << 8);
    return rc;
}

int ps5_attach_run(void *td, const struct ps5_bases *b, ps5_u64 *detail)
{
    struct lkl_ctl_attach_args aa;
    const unsigned num = lkl_keep.sys_ctl_num;
    int rc, e;

    rc = ps5_ctl_route_install(b, detail);
    if (rc)
        return rc;
    {   /* What 10.60's amd64_syscall does with the slot (disassembly, raw 0x42cfb0 / syscall_thread_enter 0x901fa0): refuse BEFORE a process carries a vector the kernel would panic on. */
        const ps5_u8 *slot = lkl_keep.ctl_mem.table + (ps5_u64)num * ps5_kabi.sizeof_sysent;
        const ps5_u32 thr = *(const volatile ps5_u32 *)(slot + ps5_kabi.sysent_sy_thrcnt);
        const ps5_u64 fetch = *(const volatile ps5_u64 *)(lkl_keep.ctl_mem.vec + ps5_kabi.sysentvec_sv_fetch_syscall_args);
        const ps5_u64 call = *(const volatile ps5_u64 *)(slot + ps5_kabi.sysent_sy_call);
        const ps5_u64 table = ps5_fw_text(PS5_FW_PS5_CFI_TABLE_SYSCALL, b);
        const ps5_u64 fx = fetch - table, cx = call - table;

        if (!(thr & ps5_kabi.k_SY_THR_STATIC) || ((fx >> 3) | (fx << 61)) > ps5_fw(PS5_FW_PS5_CONST_CFI_TABLE_LAST) ||
            ((cx >> 3) | (cx << 61)) > ps5_fw(PS5_FW_PS5_CONST_CFI_TABLE_LAST)) {
            lkl_printf("ps5: attach refused: slot %u thrcnt=%x fetch=%llx call=%llx (needs SY_THR_STATIC and both inside the CFI thunk table)\n", num, thr, fetch, call);
            (void)ps5_cfi_remove_all(b);
            *detail = 3 | ((ps5_u64)(thr & 0xff) << 8);
            return 22;
        }
    }
    lkl_zero(&aa, sizeof(aa));
    aa.size = sizeof(aa);
    e = lkl_blob_ctl(td, LKL_CTL_ATTACH, &aa, LKL_CALL_KERNEL);
    lkl_printf("ps5: attach rc=%d already=%u syscall=%u ctl_vec=%llx native_vec=%llx\n", e, aa.out_already, num, lkl_keep.ctl_vec, lkl_keep.native_vec);
    if (e) {
        (void)ps5_cfi_remove_all(b);
        *detail = 2 | ((ps5_u64)e << 8);
        return e;
    }
    return 0;
}

/* Put the calling process's vector back (FINI): only when it still carries ours (the loader restores its own vector on a normal exit; a killed process is gone). */
void ps5_detach_run(void *td)
{
    ps5_u8 *proc;
    const ps5_u64 cur_off = ps5_kabi.proc_p_sysent;

    if (!lkl_keep.ctl_vec || !kptr((ps5_u64)(unsigned long)td))
        return;
    proc = (ps5_u8 *)(unsigned long)rd64((ps5_u64)(unsigned long)td + ps5_kabi.thread_td_proc);
    if (!kptr((ps5_u64)(unsigned long)proc))
        return;
    if (rd64((ps5_u64)(unsigned long)proc + cur_off) == lkl_keep.ctl_vec) {
        __atomic_store_n((ps5_u64 *)(proc + cur_off), lkl_keep.native_vec, __ATOMIC_SEQ_CST);
        lkl_printf("ps5: detach: process vector restored to %llx\n", lkl_keep.native_vec);
    }
}

static ps5_u64 rd32s(ps5_u64 addr)
{
    return *(const volatile ps5_u32 *)(unsigned long)addr;
}

static void dump_qwords(const char *tag, ps5_u64 addr, unsigned nwords)
{
    unsigned i;

    for (i = 0; i + 4 <= nwords; i += 4)
        lkl_printf("ps5: %s +%03x %016llx %016llx %016llx %016llx\n", tag, i * 8, rd64(addr + i * 8), rd64(addr + i * 8 + 8), rd64(addr + i * 8 + 16), rd64(addr + i * 8 + 24));
}

/* The four direct-memory units (docs/PS5_DIRECT_MEMORY_NOTE.md): kernel data at fixed image offsets, plain loads only, no pointer is followed (the root pointer is only printed). */
static void run_dmem_units(ps5_u64 text)
{
    unsigned n;

    lkl_printf("ps5: dmem pool globals: %llx(%#llx) %llx(%#llx) %llx(%#llx) %llx(%#llx)\n",
               rd64(text + ps5_fw(PS5_FW_PS5_DATA_DMEM_POOL_GLOBAL_0)),
               ps5_fw(PS5_FW_PS5_DATA_DMEM_POOL_GLOBAL_0),
               rd64(text + ps5_fw(PS5_FW_PS5_DATA_DMEM_POOL_GLOBAL_1)),
               ps5_fw(PS5_FW_PS5_DATA_DMEM_POOL_GLOBAL_1),
               rd64(text + ps5_fw(PS5_FW_PS5_DATA_DMEM_POOL_GLOBAL_2)),
               ps5_fw(PS5_FW_PS5_DATA_DMEM_POOL_GLOBAL_2),
               rd64(text + ps5_fw(PS5_FW_PS5_DATA_DMEM_POOL_GLOBAL_3)),
               ps5_fw(PS5_FW_PS5_DATA_DMEM_POOL_GLOBAL_3));
    lkl_printf("ps5: dmap idx pml4=%llx pdp=%llx\n",
               rd32s(text + ps5_fw(PS5_FW_PS5_DATA_DMAP_PML4_IDX)),
               rd32s(text + ps5_fw(PS5_FW_PS5_DATA_DMAP_PDP_IDX)));
    for (n = 0; n < ps5_fw(PS5_FW_PS5_CONST_DMEM_NUNITS); n++) {
        const ps5_u64 u = text + ps5_fw(PS5_FW_PS5_DATA_DMEM_UNITS) +
                          (ps5_u64)n * ps5_fw(PS5_FW_PS5_CONST_DMEM_UNIT_STRIDE);
        int areas = *(const volatile signed char *)(unsigned long)(u + ps5_fw(PS5_FW_PS5_OFF_DMEM_UNIT_AREAS)), i;
        lkl_printf("ps5: dmem unit %u at %llx: areas=%d root=%llx\n", n, u, areas,
                   rd64(u + ps5_fw(PS5_FW_PS5_OFF_DMEM_UNIT_ROOT)));
        for (i = 0; i < areas && i < 5; i++)
            lkl_printf("ps5: dmem unit %u area %d: offset=%llx pa=%llx len=%llx\n", n, i,
                       rd64(u + ps5_fw(PS5_FW_PS5_OFF_DMEM_UNIT_AREA_OFFSET) + (ps5_u64)i * ps5_fw(PS5_FW_PS5_OFF_DMEM_UNIT_AREA_STRIDE)),
                       rd64(u + ps5_fw(PS5_FW_PS5_OFF_DMEM_UNIT_AREA_PA) + (ps5_u64)i * ps5_fw(PS5_FW_PS5_OFF_DMEM_UNIT_AREA_STRIDE)),
                       rd64(u + ps5_fw(PS5_FW_PS5_OFF_DMEM_UNIT_AREA_LEN) + (ps5_u64)i * ps5_fw(PS5_FW_PS5_OFF_DMEM_UNIT_AREA_STRIDE)));
        dump_qwords("dmem unit raw", u, 40);
    }
}

/* The kernel's own "available direct memory" query per unit (read-only; the unit mutex may make it sleep, fine on this thread): every free run in turn (each call returns the LARGEST run at or
 * after `start`, so the next call starts behind it), then the largest 2 MiB-aligned run. */
static void run_dmem_available(ps5_u64 text)
{
    typedef int (*avail_fn)(int, ps5_u64 *, ps5_u64, ps5_u64, ps5_u64 *);
    const avail_fn avail = (avail_fn)(unsigned long)(text + ps5_fw(PS5_FW_PS5_FUNC_DMEM_AVAILABLE));
    const ps5_u64 end = 0x5000000000ull;
    unsigned n;

    for (n = 0; n < ps5_fw(PS5_FW_PS5_CONST_DMEM_NUNITS); n++) {
        ps5_u64 next = 0, total = 0, largest = 0, largest_off = 0, size, start;
        unsigned runs = 0, it;
        int rc = 0;

        for (it = 0; it < 64; it++) {
            start = next;
            size = 0;
            rc = avail((int)n, &start, end, 0x4000, &size);
            if (rc)
                break;
            runs++;
            total += size;
            if (size > largest) {
                largest = size;
                largest_off = start;
            }
            next = start + size;
        }
        lkl_printf("ps5: dmem unit %u available (16 KiB aligned): end rc=%d runs=%u%s total=%llx largest=%llx at offset %llx\n", n, rc, runs, it == 64 ? " [stopped at 64 runs]" : "", total,
                   largest, largest_off);
        start = 0;
        size = 0;
        rc = avail((int)n, &start, end, 0x200000, &size);
        lkl_printf("ps5: dmem unit %u available (2 MiB aligned): rc=%d largest=%llx at offset %llx\n", n, rc, rc ? 0ull : size, rc ? 0ull : start);
    }
}

/* DMEMWALK: breadth-first dump of the segment-tree nodes reachable from each unit's root through any canonical kernel pointer in the first 0x40 bytes of a node, at most 48 nodes and depth 4
 * per unit, 0xa0 bytes per node.  Interpretation (start +0x48, end +0x50, type +0x69) is left to the offline reader: the layout is not proven. */
static void run_dmemwalk(ps5_u64 text)
{
    unsigned n;

    for (n = 0; n < ps5_fw(PS5_FW_PS5_CONST_DMEM_NUNITS); n++) {
        const ps5_u64 u = text + ps5_fw(PS5_FW_PS5_DATA_DMEM_UNITS) +
                          (ps5_u64)n * ps5_fw(PS5_FW_PS5_CONST_DMEM_UNIT_STRIDE);
        ps5_u64 queue[48];
        unsigned depth[48], head = 0, tail = 0, w;

        queue[tail] = rd64(u + ps5_fw(PS5_FW_PS5_OFF_DMEM_UNIT_ROOT));
        depth[tail++] = 0;
        if (!kptr(queue[0])) {
            lkl_printf("ps5: dmem walk unit %u: root %llx is not a kernel pointer, skipped\n", n, queue[0]);
            continue;
        }
        while (head < tail) {
            const ps5_u64 node = queue[head];
            const unsigned d = depth[head++];
            lkl_printf("ps5: dmem node unit %u depth %u at %llx\n", n, d, node);
            dump_qwords("dmem node", node, 20);
            if (d >= 4)
                continue;
            for (w = 0; w < 8; w++) {
                const ps5_u64 c = rd64(node + w * 8);
                unsigned k;

                if (!kptr(c) || c == node)
                    continue;
                for (k = 0; k < tail && queue[k] != c; k++)
                    ;
                if (k == tail && tail < 48) {
                    queue[tail] = c;
                    depth[tail++] = d + 1;
                }
            }
        }
        lkl_printf("ps5: dmem walk unit %u: %u nodes\n", n, tail);
    }
}

/* The allocator is per domain (Ps5Mem's note): counters at 0x33e96a0 + 0x88*d, validity u32 at 0x3579a10 + d*0x8c0 + 0x8b4 (== 1 valid). */
static void dump_vm_counters(const char *when, ps5_u64 text)
{
    unsigned d;

    for (d = 0; d < 12; d++) {
        const ps5_u64 b = text + ps5_fw(PS5_FW_PS5_DATA_VM_COUNTERS) +
                          (ps5_u64)d * ps5_fw(PS5_FW_PS5_OFF_VM_COUNTERS_STRIDE);
        const ps5_u64 dom = text + ps5_fw(PS5_FW_PS5_DATA_VM_DOMAINS) +
                            (ps5_u64)d * ps5_fw(PS5_FW_PS5_OFF_VM_DOMAINS_STRIDE);
        const ps5_u64 valid = rd32s(dom + ps5_fw(PS5_FW_PS5_OFF_VM_DOMAINS_VALID));

        if (valid != 1 && rd32s(b + ps5_fw(PS5_FW_PS5_OFF_VM_COUNTERS_FREE)) == 0 &&
            rd64(dom + ps5_fw(PS5_FW_PS5_OFF_VM_DOMAINS_ARRAY)) == 0)
            continue;
        lkl_printf("ps5: vm domain %u %s: valid=%llx reserve=%llx free=%llx +94=%llx thresh=%llx (16 KiB pages)\n",
                   d, when, valid,
                   rd32s(b + ps5_fw(PS5_FW_PS5_OFF_VM_COUNTERS_RESERVE)),
                   rd32s(b + ps5_fw(PS5_FW_PS5_OFF_VM_COUNTERS_FREE)),
                   rd32s(b + ps5_fw(PS5_FW_PS5_OFF_VM_COUNTERS_PLUS94)),
                   rd32s(b + ps5_fw(PS5_FW_PS5_OFF_VM_COUNTERS_THRESH)));
        if (*when == 'b') {
            lkl_printf("ps5: vm domain %u struct at %llx: array=%llx valid=%llx id=%llx flags=%llx\n",
                       d, dom,
                       rd64(dom + ps5_fw(PS5_FW_PS5_OFF_VM_DOMAINS_ARRAY)),
                       rd32s(dom + ps5_fw(PS5_FW_PS5_OFF_VM_DOMAINS_VALID)),
                       rd32s(dom + ps5_fw(PS5_FW_PS5_OFF_VM_DOMAINS_ID)),
                       rd32s(dom + ps5_fw(PS5_FW_PS5_OFF_VM_DOMAINS_FLAGS)));
            dump_qwords("vm domain struct", dom, 32);
            dump_qwords("vm pt pool", text + ps5_fw(PS5_FW_PS5_DATA_PT_POOL) +
                        (ps5_u64)d * ps5_fw(PS5_FW_PS5_OFF_PT_POOL_STRIDE), 16);
        }
    }
    {
        struct ps5_ptpool pw;
        if (ps5_ptpool_read(&pw) == 0)
            lkl_printf("ps5: ptpool walk %s: free=%u capacity=%u unsure=%u raw=%llu %llu\n",
                       when, pw.free, pw.capacity, pw.unsure,
                       rd32s(text + ps5_fw(PS5_FW_PS5_DATA_PT_POOL) +
                             ps5_fw(PS5_FW_PS5_OFF_PT_POOL_FREE_RAW)),
                       rd32s(text + ps5_fw(PS5_FW_PS5_DATA_PT_POOL) +
                             ps5_fw(PS5_FW_PS5_OFF_PT_POOL_CAPACITY_RAW)));
    }
}

/* cap_single_mib comes from the stage argument's MiB field (0 = 256), at most 4096. */
static void run_memsurvey(ps5_u64 text, unsigned flags, unsigned cap_single_mib)
{
    const ps5_u32 normal = ps5_fw(PS5_FW_PS5_CONST_REQ_BLOCK);
    const ps5_u32 system = ps5_fw(PS5_FW_PS5_CONST_REQ_SYSTEM);
    const ps5_u32 domain10 = ps5_fw(PS5_FW_PS5_OFF_REQ_DOMAIN10);
    const struct { const char *name; ps5_u32 req; } classes[] = {
        { "NORMAL", normal }, { "SYSTEM", system },
        { "NORMAL+domain10", normal | domain10 }, { "SYSTEM+domain10", system | domain10 },
    };
    unsigned i;

    if (cap_single_mib == 0)
        cap_single_mib = 256;
    if (cap_single_mib > 4096)
        cap_single_mib = 4096;
    dump_vm_counters("before", text);
    for (i = 0; i < 4; i++) {
        struct ps5_survey sv;

        ps5_adapt_survey(classes[i].req, 256, cap_single_mib, &sv);
        lkl_printf("ps5: memsurvey %s class: %u MiB in 1 MiB runs, then %u single 16 KiB pages (%u MiB)%s, first page domain byte %x\n", classes[i].name, sv.chunk_mib, sv.block16k,
                   sv.block16k / 64, sv.capped ? " [stopped at the cap]" : "", sv.first_domain);
        dump_vm_counters("after", text);
    }
    run_dmem_units(text);
    run_dmem_available(text);
    if (flags & PS5_STAGE_F_DMEMWALK)
        run_dmemwalk(text);
}

/* PREPARE: the host layer (the kproc and its anchor thread) in this context.  0 or the errno. */
static int ps5_prepare_run(void *td, const struct ps5_bases *b, int routes)
{
    struct lkl_ctl_prepare_args pa;
    ps5_u64 detail = 0;
    int e;

    lkl_zero(&pa, sizeof(pa));
    pa.size = sizeof(pa);
    e = lkl_blob_ctl(td, LKL_CTL_PREPARE, &pa, LKL_CALL_KERNEL);
    lkl_printf("ps5: PREPARE errno %d (host layer up=%u prepared=%u)\n", e, lkl_ld32(&lkl_keep.host_up), lkl_ld32(&lkl_keep.prepared));
#if defined(PS5_G0_PROBE) && PS5_G0_PROBE
    if (e == 0) {
        const ps5_u32 result = ps5_mm_g0probe(td, ps5_kabi.proc_p_vmspace, ps5_kabi.vmspace_vm_pmap, 0);

        lkl_printf("ps5: G0 PREPARE result %08x\n", result);
    }
#endif
    if (e == 0 && routes) {         /* kernel text patching belongs to the plain payload: the app only swaps its p_sysent */
        e = ps5_upcall_route_install(b, &detail);
        if (e == 0)
            e = ps5_ctl_route_install(b, &detail);
        if (e == 0)
            e = ps5_linux_vec_route(b, &detail);
        if (e)
            lkl_printf("ps5: PREPARE: vector routes failed: rc %d detail %llx\n", e, detail);
        else if (ps5_panicdiag_install)
            (void)ps5_panicdiag_install(b);     /* TEMPORARY diagnostic: 10.60 only, every failure is logged and leaves the kernel as it was */
        if (e == 0 && ps5_gpuhang_install)
            (void)ps5_gpuhang_install(b);       /* 10.60 only; read-only GPU hang capture, patches nothing */
    }
    return e;
}

#ifdef PS5_HOST_TEST
int (*ps5_test_pause)(void);        /* the host harness scripts the interruptible sleep */
#endif
#if PS5_CORE_STAGE_MAX >= PS5_STAGE_BOOT
static struct lkl_ctl_boot_args ps5_bargs;          /* .bss, one BOOT per image life */

/* BOOT with no disks, no mounts, no network and the default command line, then HALT: the guest kernel starts, prints to the ring, and is stopped and
 * joined before this call returns.  Conservative choices (recorded in docs/PS5_FIRST_CORE_RUN.md): 64 MiB RAM unless the stage argument says
 * otherwise, never above 2 GiB; no lease watchdog; no ONE_HOST_CPU (it is refused on the PS5); the core's own timeouts bound HALT. */
static int stage_boot_run(void *td, unsigned req, unsigned ram_mib, unsigned flags, int all_cpus)
{
    struct lkl_ctl_halt_args ha;
    struct lkl_ctl_state_args st;
    struct lkl_ctl_lifecycle_args lc;
    int e;

    if (ram_mib == 0)
        ram_mib = PS5_BOOT_RAM_DEFAULT_MIB;
    if (ram_mib < PS5_BOOT_RAM_MIN_MIB)
        ram_mib = PS5_BOOT_RAM_MIN_MIB;
    if (ram_mib > PS5_BOOT_RAM_MAX_MIB)
        ram_mib = PS5_BOOT_RAM_MAX_MIB;
    lkl_zero(&ps5_bargs, sizeof(ps5_bargs));
    ps5_bargs.size = sizeof(ps5_bargs);
    ps5_bargs.flags = all_cpus ? LKL_BOOT_F_PS5_CPUS_ALL : 0;
    ps5_bargs.ram_bytes = (lkl_u64)ram_mib << 20;
    if (!lkl_ld32(&lkl_keep.prepared)) {            /* the PS5 BOOT adopts a host layer that PREPARE created (the BOOT caller must not create the kproc): stage 3/4 prepare in their own context */
        const int pe = ps5_prepare_run(td, &ps5_saved_bases, 0);

        if (pe)
            return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_PREPARE, pe));
    }
    lkl_printf("ps5: BOOT ram=%u MiB\n", ram_mib);
    e = lkl_blob_ctl(td, LKL_CTL_BOOT, &ps5_bargs, LKL_CALL_KERNEL);
    lkl_zero(&st, sizeof(st));
    st.size = sizeof(st);
    (void)lkl_blob_ctl(td, LKL_CTL_STATE, &st, LKL_CALL_KERNEL);
    lkl_printf("ps5: BOOT returned errno %d state=%u dead_reason=%u\n", e, st.state, st.dead_reason);
    if (e) {
        /* BOOT cleans up after itself on refusal; a DEAD core still needs HALT to drain. */
        if (st.state == LKL_STATE_DEAD) {
            lkl_zero(&ha, sizeof(ha));
            ha.size = sizeof(ha);
            (void)lkl_blob_ctl(td, LKL_CTL_HALT, &ha, LKL_CALL_KERNEL);
        }
        return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_BOOT, e));
    }
    if (req >= PS5_STAGE_PROC) {
        const ps5_u32 r = ps5_proctest(td, (flags & PS5_STAGE_F_NOREAP) != 0);

        lkl_printf("ps5: proctest result %08x\n", r);
        if ((r & 0xff) != PS5_PROCTEST_OK) {
            lkl_zero(&ha, sizeof(ha));
            ha.size = sizeof(ha);
            (void)lkl_blob_ctl(td, LKL_CTL_HALT, &ha, LKL_CALL_KERNEL);
            return finish(td, req, PS5_STAGE_BOOT, PS5_E_DETAIL(PS5_E_PROCTEST, r & 0xffff));
        }
    }
    if (flags & PS5_STAGE_F_LINGER) {
        unsigned i;

        lkl_printf("ps5: LINGER %d s with the guest running\n", PS5_LINGER_S);
        for (i = 0; i < PS5_LINGER_S; i++) {
#ifdef PS5_HOST_TEST
            const int r = ps5_test_pause ? ps5_test_pause() : 0;
#else
            const int r = ps5_ki_pause_sbt("lklling", 1ll << 32, 0, 0);       /* 1 s, PCATCH: ends early with EINTR/ERESTART on a signal */
#endif
            if (r != 0 && r != 35 /* EWOULDBLOCK: the timeout */) {
                lkl_printf("ps5: LINGER interrupted (%d) after %u s: no HALT, the guest keeps running\n", r, i);
                return finish(td, req, req, PS5_E_OK);
            }
        }
        lkl_printf("ps5: LINGER over\n");
    }
    if (flags & PS5_STAGE_F_MEMPROJ) {
        const ps5_u32 r = ps5_mm_g0probe(td, ps5_kabi.proc_p_vmspace, ps5_kabi.vmspace_vm_pmap, 1);

        lkl_printf("ps5: G0 after BOOT result %08x\n", r);
        if ((r & 0xff) != PS5_MEMSELF_OK) {
            lkl_zero(&ha, sizeof(ha));
            ha.size = sizeof(ha);
            (void)lkl_blob_ctl(td, LKL_CTL_HALT, &ha, LKL_CALL_KERNEL);
            return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_MEMSELF, r & 0xffff));
        }
    }
    if (flags & PS5_STAGE_F_MEMPROJ) {
        const ps5_u32 r = ps5_mm_projtest(td, ps5_kabi.proc_p_vmspace, ps5_kabi.vmspace_vm_pmap);

        lkl_printf("ps5: memproj result %08x\n", r);
        if ((r & 0xff) != PS5_MEMSELF_OK) {
            /* the booted core must still be stopped: HALT, then report */
            lkl_zero(&ha, sizeof(ha));
            ha.size = sizeof(ha);
            (void)lkl_blob_ctl(td, LKL_CTL_HALT, &ha, LKL_CALL_KERNEL);
            return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_MEMSELF, r & 0xffff));
        }
    }
    if (flags & PS5_STAGE_F_KEEP) {
        /* S3b: leave the guest running.  Whoever calls next (a later run's FINI, after this run's process is gone or killed) must stop everything. */
        lkl_printf("ps5: BOOT kept running (no HALT): FINI stops it\n");
        return finish(td, req, req, PS5_E_OK);
    }
    lkl_zero(&ha, sizeof(ha));
    ha.size = sizeof(ha);
    e = lkl_blob_ctl(td, LKL_CTL_HALT, &ha, LKL_CALL_KERNEL);
    lkl_zero(&st, sizeof(st));
    st.size = sizeof(st);
    lkl_zero(&lc, sizeof(lc));
    lc.size = sizeof(lc);
    (void)lkl_blob_ctl(td, LKL_CTL_STATE, &st, LKL_CALL_KERNEL);
    (void)lkl_blob_ctl(td, LKL_CTL_LIFECYCLE, &lc, LKL_CALL_KERNEL);
    lkl_printf("ps5: HALT errno %d state=%u unload_ok=%u vec_proc=%u kthread=%u callout=%u upcall=%u in_blob=%u wired=%llu\n", e, st.state,
               lc.unload_ok, lc.nproc_vec, lc.nkthread, lc.ncallout, lc.nupcall, lc.nin_blob, lc.mem_wired_bytes);
    if (e || st.state != LKL_STATE_HALTED || !lc.unload_ok)
        return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_HALT, e ? (lkl_u32)e : st.state));
    return finish(td, req, req, PS5_E_OK);
}
#endif

#if PS5_CORE_STAGE_MAX >= PS5_STAGE_BOOT
/* RAMTEST: the guest's RAM is donated from this process's own mapping (ps5_ram_selftest.c); whatever stage_boot_run does, the table, the mappings and the pages are given back before this returns. */
static int stage_boot(void *td, unsigned req, unsigned ram_mib, unsigned flags, int all_cpus)
{
    int rc;

    if (flags & PS5_STAGE_F_RAMTEST) {
        unsigned mib = ram_mib == 0 ? PS5_BOOT_RAM_DEFAULT_MIB : ram_mib < PS5_BOOT_RAM_MIN_MIB ? PS5_BOOT_RAM_MIN_MIB : ram_mib;
        const ps5_u32 r = ps5_ram_selfdonate(td, ps5_kabi.proc_p_vmspace, ps5_kabi.vmspace_vm_pmap, mib);

        lkl_printf("ps5: ramtest selfdonate result %08x\n", r);
        if ((r & 0xff) != PS5_MEMSELF_OK)
            return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_MEMSELF, r & 0xffff));
    }
    rc = stage_boot_run(td, req, ram_mib, flags, all_cpus);
    if (flags & PS5_STAGE_F_RAMTEST) {
        if (!(flags & PS5_STAGE_F_KEEP))
            ps5_ram_selfdonate_end();               /* after HALT; a KEEP run leaves the guest on the frames: FINI/exit handling returns them */
    }
    return rc;
}
#endif

/* Stage 0 reads the loader-owned table without mutating the image. */
#define finish(td, req, done, code) finish_wire(wire, td, req, done, code)

#ifdef LKL_SMP
static int stage_main(const struct ps5_module_ctx *ctx, unsigned op, void *td, const ps5_u64 *uap)
#else
int ps5_stage_main(const struct ps5_module_ctx *ctx, unsigned op, void *td, const ps5_u64 *uap)
#endif
{
    const unsigned req = (unsigned)(uap[PS5_UAP_STAGE] & 0xff);
    const unsigned ram_arg = (unsigned)((uap[PS5_UAP_STAGE] >> 8) & 0xfff);
    const unsigned flag_arg = (unsigned)((uap[PS5_UAP_STAGE] >> PS5_STAGE_FLAG_SHIFT) & PS5_STAGE_FLAG_MASK);
    const ps5_u64 cpu_bits = uap[PS5_UAP_STAGE] & ~0xffffffffull;
    struct ps5_bases bases;
    const ps5_u8 *wire;
    ps5_u32 wire_size;
    ps5_u64 proc, vec, fetch;
    struct lkl_ctl_state_args st;
    struct lkl_ctl_init_args ia;
    struct lkl_ctl_lifecycle_args lc;
    int e;

    (void)op;
    if (!kptr(uap[PS5_UAP_FWTABLE]))
        return PS5_E_FWTABLE;
    wire = (const ps5_u8 *)(unsigned long)uap[PS5_UAP_FWTABLE];
    wire_size = ps5_fw_le32(wire + 12);
    if (ps5_fw_validate(wire, wire_size))
        return PS5_E_FWTABLE;
    /* ---- stage 0: ARGS (loads only, from the loader's own state and the current thread) ---- */
    if (!kptr((ps5_u64)(unsigned long)ctx) || ctx->abi_version != PS5_CTX_ABI || ctx->size < PS5_CTX_SIZE ||
        ctx->generation != PS5_GENERATION || !(ctx->allowed_operations & (1ull << PS5_OP_HELLO)) ||
        !ctx->module_base || (ctx->module_base & (LKL_TARGET_BLOB_ALIGN - 1)) ||
        !kptr(ctx->scratch_base) || (ctx->scratch_base & 0xfff) ||
        ctx->scratch_size < 0x1a000 || (ctx->scratch_size & 0xfff))
        return finish(td, req, 0, PS5_E_CTX);
    if (req > PS5_CORE_STAGE_MAX)
        return finish(td, req, 0, PS5_E_STAGE);
    if (cpu_bits && (cpu_bits != PS5_STAGE_CPUS_ALL || (req != PS5_STAGE_BOOT && req != PS5_STAGE_PROC)))
        return finish(td, req, 0, PS5_E_STAGE);
    bases.text = uap[PS5_UAP_TEXT];
    if (!kptr(bases.text) || (bases.text & 0xfff))
        return finish(td, req, 0, PS5_E_BASES);
    bases.data = bases.text;
    /* Wire values remain loader-owned until stage 1 has relocated the image. */
    if (!kptr((ps5_u64)(unsigned long)td))
        return finish(td, req, 0, PS5_E_TD);
    proc = rd64((ps5_u64)(unsigned long)td + ps5_fw_table_scalar(wire, PS5_FW_KABI_OFFSET_THREAD_TD_PROC));
    if (!kptr(proc))
        return finish(td, req, 0, PS5_E_TD);
    vec = rd64(proc + ps5_fw_table_scalar(wire, PS5_FW_KABI_OFFSET_PROC_P_SYSENT));
    if (!kptr(vec))
        return finish(td, req, 0, PS5_E_TD);
    fetch = rd64(vec + ps5_fw_table_scalar(wire, PS5_FW_KABI_OFFSET_SYSENTVEC_SV_FETCH_SYSCALL_ARGS));
    if (!fetch_slot_ok(fetch, bases.text, wire))
        return finish(td, req, 0, PS5_E_DETAIL(PS5_E_FETCH, (fetch - bases.text) & 0xffff));
    if (ctx->module_base != (ps5_u64)(unsigned long)&lkl_blob_header)
        return finish(td, req, 0, PS5_E_ALIGN);
    if (req == PS5_STAGE_ARGS)
        return finish(td, req, PS5_STAGE_ARGS, PS5_E_OK);
    if (req == PS5_STAGE_CONTROL) {
        /* the controller attaches to the core an earlier process INIT'd: only ATTACH / BIND, for THIS process */
        if (lkl_ld32(&lkl_keep.init_state) != 2)
            return finish(td, req, PS5_STAGE_ARGS, PS5_E_NOT_INIT);
        if (flag_arg & ~(PS5_STAGE_F_ATTACH | PS5_STAGE_F_BIND))
            return finish(td, req, PS5_STAGE_ARGS, PS5_E_FLAGS);
        if (lkl_target_boot_blocked()) {
            lkl_printf("ps5: ATTACH/BIND refused: the core is half-finalized (a FINI removed its routes and did not seal); the loader must complete FINI first\n");
            return finish(td, req, PS5_STAGE_ARGS, PS5_E_HALF_FINALIZED);
        }
        ps5_ptpool_sample("app attach");        /* the foreground app's own baseline: what its session (compositor, gpud, Pulse...) already took before donation/BOOT */
        if (flag_arg & PS5_STAGE_F_BIND) {
            const int rc = ps5_exit_bind(&bases, td);

            if (rc)
                return finish(td, req, PS5_STAGE_ARGS, PS5_E_DETAIL(PS5_E_BIND, rc));
        }
        if (flag_arg & PS5_STAGE_F_ATTACH) {
            ps5_u64 detail = 0;

            if (ps5_attach_run(td, &bases, &detail))
                return finish(td, req, PS5_STAGE_ARGS, PS5_E_DETAIL(PS5_E_ATTACH, detail & 0xffff));
        }
        return finish(td, req, req, PS5_E_OK);
    }

    /* ---- stage 1: BIND ---- */
    lkl_zero(&st, sizeof(st));
    st.size = sizeof(st);
    e = lkl_blob_ctl(td, LKL_CTL_STATE, &st, LKL_CALL_KERNEL);      /* first entry: relocates the image in place */
    if (e)
        return finish(td, req, PS5_STAGE_ARGS, PS5_E_DETAIL(PS5_E_RELOC, e));
    if (ps5_fw_bind(wire, wire_size))
        return finish(td, req, PS5_STAGE_ARGS, PS5_E_FWTABLE);
    ps5_cfi_bind_specs();
    ps5_saved_bases = bases;
    ps5_ampr_diag_bind(&bases);
    ps5_hwdecomp_bind(&bases);
    lkl_printf("ps5: stage %u/%u text=%llx base=%llx image=%llx state=%u\n", req, (unsigned)PS5_CORE_STAGE_MAX,
               bases.text, ctx->module_base, ctx->image_size, st.state);
    ps5_tables_build(&bases, &ps5_imports, &ps5_kabi, &ps5_stats);
    {
        ps5_u64 off = ps5_fw(PS5_FW_KIMPORTS_SOPOLL);
        ps5_u64 text_bytes = ps5_fw(PS5_FW_PS5_CONST_KERNEL_TEXT_BYTES);
        ps5_u64 available = off <= text_bytes ? text_bytes - off : 0;
        const ps5_u8 *code = available >= 512 && bases.text <= ~(ps5_u64)0 - off ?
            (const ps5_u8 *)(ps5_u64)(bases.text + off) : NULL;

        if (!ps5_tables_verify_ready_layout(&ps5_kabi, code, code ? available : 0))
            lkl_printf("ps5: sopoll readiness layout mismatch; using native poll\n");
    }
    {
        ps5_u64 off = ps5_fw(PS5_FW_PS5_FUNC_BFS_FBC_SYNC);
        ps5_u64 text_bytes = ps5_fw(PS5_FW_PS5_CONST_KERNEL_TEXT_BYTES);
        ps5_u64 available = off <= text_bytes ? text_bytes - off : 0;
        const ps5_u8 *code = available >= 0x76 && bases.text <= ~(ps5_u64)0 - off ?
            (const ps5_u8 *)(ps5_u64)(bases.text + off) : NULL;

        if (!ps5_tables_verify_bfs_sync(&ps5_imports, code, code ? available : 0)) {
            lkl_printf("ps5: bfs bitmap sync signature mismatch; batched host writes need it: refusing\n");
            return finish(td, req, PS5_STAGE_ARGS, PS5_E_DETAIL(PS5_E_TABLES, 0));
        }
    }
    lkl_printf("ps5: tables raw=%u adapted=%u refused=%u optional=%u/%u\n", ps5_stats.raw, ps5_stats.adapted,
               ps5_stats.refused, ps5_stats.optional_bound, ps5_stats.optional_bound + ps5_stats.optional_null);
    e = lkl_tables_validate(&ps5_imports, &ps5_kabi);
    if (e) {
        lkl_printf("ps5: table validation refused: errno %d why=%u field=%s\n", e, lkl_keep.init_why,
                   lkl_keep.init_why_str ? lkl_keep.init_why_str : "-");
        return finish(td, req, PS5_STAGE_ARGS, PS5_E_DETAIL(PS5_E_TABLES, lkl_keep.init_why));
    }
    if (req == PS5_STAGE_BIND)
        return finish(td, req, PS5_STAGE_BIND, PS5_E_OK);

    /* ---- stage 2: INIT ---- */
    lkl_zero(&ia, sizeof(ia));
    ia.magic = LKL_INIT_ARGS_MAGIC;
    ia.version = LKL_CORE_ABI_VERSION;
    ia.size = sizeof(ia);
    ia.flags = LKL_INIT_F_NONE;
    ia.sys_ctl_num = LKL_SYS_CTL;
    ia.kimports = &ps5_imports;
    ia.kabi = &ps5_kabi;
    e = lkl_blob_ctl(td, LKL_CTL_INIT, &ia, LKL_CALL_KERNEL);
    if (e) {
        lkl_printf("ps5: INIT refused: errno %d why=%u field=%s\n", e, lkl_keep.init_why,
                   lkl_keep.init_why_str ? lkl_keep.init_why_str : "-");
        return finish(td, req, PS5_STAGE_BIND, PS5_E_DETAIL(PS5_E_INIT, e));
    }
    __atomic_store_n(&lkl_keep.fini_step, 0, __ATOMIC_RELEASE);
    lkl_zero(&st, sizeof(st));
    st.size = sizeof(st);
    lkl_zero(&lc, sizeof(lc));
    lc.size = sizeof(lc);
    if (lkl_blob_ctl(td, LKL_CTL_STATE, &st, LKL_CALL_KERNEL) ||
        lkl_blob_ctl(td, LKL_CTL_LIFECYCLE, &lc, LKL_CALL_KERNEL) ||
        st.state != LKL_STATE_BOOTING || ia.out_state != LKL_STATE_BOOTING || !lc.unload_ok ||
        ia.out_base != ctx->module_base)
        return finish(td, req, PS5_STAGE_BIND, PS5_E_STATE);
    lkl_printf("ps5: INIT ok state=%u base=%llx blob_version=%u unload_ok=%u vec_proc=%u kthread=%u in_blob=%u\n", st.state,
               ia.out_base, ia.out_blob_version, lc.unload_ok, lc.nproc_vec, lc.nkthread, lc.nin_blob);
    PS5_CENSUS(td, "init");
    ps5_ptpool_sample("init");                  /* the guard's own free-list walk at every INIT/FINI: the pool across a whole session ladder */
    ps5_hwdiag_report("init");                  /* MCA banks (a sticky error of the last death), PAT and MTRRs: every RDMSR is HV-pass-through (ps5_hwdiag.h) */
    if (boot_blockers() != 0 && req >= PS5_STAGE_BOOT)
        return finish(td, req, PS5_STAGE_INIT, PS5_E_BOOT_BLOCKED);
    if (flag_arg & PS5_STAGE_F_BIND) {
        const int rc = ps5_exit_bind(&bases, td);

        if (rc)
            return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_BIND, rc));
    }
    if (flag_arg & PS5_STAGE_F_ATTACH) {
        ps5_u64 detail = 0;

        if (ps5_attach_run(td, &bases, &detail))
            return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_ATTACH, detail & 0xffff));
    }
    if (flag_arg & PS5_STAGE_F_ROUTE) {
        ps5_u64 detail = 0;

        if (run_routetest(&bases, &detail))
            return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_ROUTE, detail & 0xffff));
    }
    if (flag_arg & PS5_STAGE_F_MEMSURVEY)
        run_memsurvey(bases.text, flag_arg, ram_arg);
    if (flag_arg & PS5_STAGE_F_MEMSELF) {
        const ps5_u32 r = ps5_mm_selftest(td, ps5_kabi.proc_p_vmspace, ps5_kabi.vmspace_vm_pmap);

        lkl_printf("ps5: memself result %08x\n", r);
        if ((r & 0xff) != PS5_MEMSELF_OK)
            return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_MEMSELF, r & 0xffff));
    }
    if (flag_arg & PS5_STAGE_F_MEMSELF) {
        const ps5_u32 r = ps5_mm_g0probe(td, ps5_kabi.proc_p_vmspace, ps5_kabi.vmspace_vm_pmap, 0);

        lkl_printf("ps5: G0 before BOOT result %08x\n", r);
        if ((r & 0xff) != PS5_MEMSELF_OK)
            return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_MEMSELF, r & 0xffff));
    }
    if ((flag_arg & PS5_STAGE_F_RAMTEST) && req < PS5_STAGE_BOOT) {
        const ps5_u32 r = ps5_ram_selftest(td, ps5_kabi.proc_p_vmspace, ps5_kabi.vmspace_vm_pmap);

        lkl_printf("ps5: ramtest result %08x\n", r);
        if ((r & 0xff) != PS5_MEMSELF_OK)
            return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_MEMSELF, r & 0xffff));
    }
    if ((flag_arg & PS5_STAGE_F_BLKPROBE) && req == PS5_STAGE_INIT) {
        ps5_u32 r;

        if (!lkl_ld32(&lkl_keep.prepared)) {
            const int pe = boot_blockers() != 0 ? PS5_E_BOOT_BLOCKED : ps5_prepare_run(td, &bases, 0);

            if (pe)
                return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_PREPARE, pe));
        }
        r = ps5_blkprobe(td);
        lkl_printf("ps5: blkprobe result %08x\n", r);
        if ((r & 0xff) != PS5_BLKPROBE_OK)
            return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_BLKPROBE, r & 0xffff));
    }
    if ((flag_arg & PS5_STAGE_F_PREPARE) && req < PS5_STAGE_BOOT) {
        int pe;

        if (boot_blockers() != 0)
            return finish(td, req, PS5_STAGE_INIT, PS5_E_BOOT_BLOCKED);
        pe = ps5_prepare_run(td, &bases, 1);
        if (pe)
            return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_PREPARE, pe));
        PS5_CENSUS(td, "prepare");
        ps5_ptpool_sample("prepare");           /* page-table pool baseline when the payload prepared the core (before any app) */
    }
#if PS5_CORE_STAGE_MAX >= PS5_STAGE_LADDER
    if (req == PS5_STAGE_LADDER) {          /* stage 6: one endpoint-chain rung (ps5_epladder.c); the rung number replaces the MiB field; the core stays prepared for the payload's FINI */
        ps5_u32 r;

        if (!lkl_ld32(&lkl_keep.prepared)) {
            /* rung 6 (first user entry) is the one rung that runs a user program on the Linux vector: PREPARE WITH routes, so the vector's handlers are the CFI thunks the kernel range-checks (ps5_linux_vec_route);
             * the rung itself refuses to start the program when they are missing (PS5_ELS_USER_VEC).  The netprobe (rung 100) also needs the routes: its upcall step arms soupcall_set, which refuses without the PS5_ROUTE_UPCALL thunk (console m3w: `soupcall_set refused ... thunk 0`, upcall.fire FAIL calls=0). Every other rung patches no kernel text. */
            const int pe = ps5_prepare_run(td, &bases, ram_arg == PS5_EPLADDER_RUNG_USER || ram_arg == PS5_NETPROBE_RUNG);

            if (pe)
                return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_PREPARE, pe));
        }
        if (ram_arg == PS5_NETPROBE_RUNG) {      /* rung 100 (ps5_netprobe.c, docs/ps5_ad/netprobe.md): the shm / socketpair / SCM_RIGHTS / kq_op / upcall probe, on this thread, through the installed import table only */
            r = ps5_netprobe(td);
            lkl_printf("ps5: netprobe result %08x\n", r);
            if ((r & 0xff) != PS5_NETPROBE_OK)
                return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_NETPROBE, r & 0xffff));
            return finish(td, req, req, PS5_E_OK);
        }
        ps5_epladder_bases(&bases);
        r = ps5_epladder(td, ram_arg);
        lkl_printf("ps5: epladder rung %u result %08x\n", ram_arg, r);
        if ((r & 0xff) != PS5_EPLADDER_OK)
            return finish(td, req, PS5_STAGE_INIT, PS5_E_DETAIL(PS5_E_EPLADDER, r & 0xffff));
        return finish(td, req, req, PS5_E_OK);
    }
#endif
    if (req == PS5_STAGE_INIT) {
        (void)ps5_ds4_pass();       /* the loader step, right before the title starts: a DualShock 4 the title can use (logged, never fails the step) */
        return finish(td, req, PS5_STAGE_INIT, PS5_E_OK);
    }

#if PS5_CORE_STAGE_MAX >= PS5_STAGE_BOOT
    /* ---- stage 3: BOOT + HALT ---- */
    return stage_boot(td, req, ram_arg, flag_arg, cpu_bits != 0);
#else
    (void)ram_arg;
    (void)flag_arg;
    return finish(td, req, PS5_STAGE_INIT, PS5_E_OK);
#endif
}
#undef finish


#ifdef LKL_SMP
int ps5_stage_main(const struct ps5_module_ctx *ctx, unsigned op, void *td, const ps5_u64 *uap)
{
    int e = stage_claim();

    if (e)
        return e;
    e = stage_main(ctx, op, td, uap);
    __atomic_store_n(&stage_busy, 0, __ATOMIC_RELEASE);
    return e;
}
#endif

/* The states in which something of the core may still run or map memory: a RUNNING or dying core, or a BOOT that got as far as the host layer. */
int ps5_halt_needed(void)
{
    const lkl_u32 s = lkl_ld32(&lkl_keep.state);

    return lkl_ld32(&lkl_keep.init_state) == 2 &&
           (s == LKL_STATE_RUNNING || s == LKL_STATE_HALTING || s == LKL_STATE_DEAD || (s == LKL_STATE_BOOTING && (lkl_ld32(&lkl_keep.booted) || lkl_ld32(&lkl_keep.prepared))));
}

/* boot.c BOOT gate (LKL_TARGET_BOOT_NEEDS_PREPARE targets): nonzero = refuse, the core is half-finalized. */
int lkl_target_boot_blocked(void)
{
#ifdef LKL_SMP
    return __atomic_load_n(&ps5_fini_partial, __ATOMIC_ACQUIRE) && !__atomic_load_n(&ps5_sealed, __ATOMIC_ACQUIRE);
#else
    return ps5_fini_partial != 0 && ps5_sealed == 0;
#endif
}

/* The exit handler's condition: a core that never booted is not stopped when its controller exits (LKL_TARGET_HALT_UNBOOTED_READY: a prepared host layer outlives an app that failed before BOOT, the next
 * controller BINDs and BOOTs it without a re-prepare; nothing of the guest runs, the donated RAM is returned by ps5_ram_exit_cleanup).  FINI uses ps5_halt_needed() instead: it must finalise that host layer. */
int ps5_exit_halt_needed(void)
{
    const lkl_u32 s = lkl_ld32(&lkl_keep.state);

    return lkl_ld32(&lkl_keep.init_state) == 2 &&
           (s == LKL_STATE_RUNNING || s == LKL_STATE_HALTING || s == LKL_STATE_DEAD || (s == LKL_STATE_BOOTING && lkl_ld32(&lkl_keep.booted)));
}

/* HALT (LKL_HALT_F_BOUND_BODY): `timeout_ms` bounds the drain and the Linux halt body each.  0, or the HALT errno (EBUSY: nothing sealed, retry allowed). */
int ps5_halt_bounded(void *td, unsigned timeout_ms)
{
    struct lkl_ctl_halt_args ha;

    lkl_zero(&ha, sizeof(ha));
    ha.size = sizeof(ha);
    ha.flags = LKL_HALT_F_BOUND_BODY;
    ha.timeout_ms = timeout_ms;
    return lkl_blob_ctl(td, LKL_CTL_HALT, &ha, LKL_CALL_KERNEL);
}

/* The same HALT for FINI: a PREPAREd, never-booted core is finalised too (its host layer's kthreads would make the LIFECYCLE seal refuse with EBUSY: g24 m3bj re-arm). */
static int ps5_halt_finalise(void *td, unsigned timeout_ms)
{
    struct lkl_ctl_halt_args ha;

    lkl_zero(&ha, sizeof(ha));
    ha.size = sizeof(ha);
    ha.flags = LKL_HALT_F_BOUND_BODY | LKL_HALT_F_FINALISE;
    ha.timeout_ms = timeout_ms;
    return lkl_blob_ctl(td, LKL_CTL_HALT, &ha, LKL_CALL_KERNEL);
}

/* FINI (op 3, loader -DPHASE3_REINIT): after errno 0 and td_retval[0] == PS5_FINI_RESULT nothing of the core runs or can be entered any more, and
 * the loader may overwrite the image.  Three steps, each bounded (the loader's FINI window is 10 s, and a sleep here must be interruptible: the core's
 * pause_sbt adapter is, ps5_adapt.c):
 *
 *   1. A booted or dying core is stopped with HALT (LKL_HALT_F_BOUND_BODY: PS5_FINI_HALT_MS bounds the drain and the Linux halt body each): the guest
 *      kernel halts, endpoints and kernel threads are joined, callouts stopped and drained, sockets/devices closed, the RAM groups, KVA and kernel
 *      stacks given back (LIFECYCLE counts them).  HALT that does not finish returns EBUSY with nothing sealed: the module keeps running and FINI may
 *      be called again (the core is then HALTING/DEAD and the retry drains it).
 *   2. Every core kernel thread has published itself before its last host-count decrement; wait (PS5_FINI_LEAVE_MS) until each is off the CPUs for
 *      good.  The decrement is not enough: the thread still executes the instructions up to kthread_exit in the blob's text (host_thread.c, "Leavers").
 *   3. The LIFECYCLE seal: refused (EBUSY, nothing changed) while any kthread, callout, upcall, attached vector, wired byte or thread inside the blob
 *      exists; once SEALED every control op, 500 and 504 answer ENXIO.
 *
 * Nothing is left that the kernel can call into the blob: no event handler, sysent hook, socket upcall or callout is ever registered outside the core's
 * counted registrations, and the core attaches no process vector in this flow (stage 2 only copies the runtime process's vector).  The one thread that
 * still runs blob text is this dispatch itself, which the loader's in-flight counters cover. */
/* FINI_BESIDE (op 4): the loader left this core aside and a newer one runs.  Steps 1 to 3 as above, except that nothing is stopped: a core that still has anything running is refused (EBUSY) before
 * anything changes, its own exit handler finishes it.  Of what a core puts into the kernel, the newest one owns it: a landing that leads to the newer core stays, so do the crash report's patches and
 * the GPU register. */
/* An observer reads header.fini_step_off + image base as an aligned u32 while
 * syscall 504 is in flight.  Each value identifies the operation ENTERED, not
 * one that returned; a stuck call needs no post-FINI ring readout.
 * 1 dispatch; 2 STATE; 3 census; 4 ptpool; 5 HALT (if needed);
 * 6 lifecycle precheck; 7 fdnet precheck; 8 exit unbind; 9 detach;
 * 10 fdnet postcheck; 11 CFI routes; 12 leavers; 13 lifecycle seal;
 * 14 ptpool end; 15 sealed/log; 16 result; 17 return; 18 BOOT/PREPARE busy.
 */
#define FINI_STEP(n) __atomic_store_n(&lkl_keep.fini_step, (n), __ATOMIC_RELEASE)

static int fini_main(const struct ps5_module_ctx *ctx, unsigned op, void *td, const ps5_u64 *uap)
{
    struct lkl_ctl_lifecycle_args lc;
    struct lkl_ctl_state_args st;
    int e;
    const ps5_u8 *wire;
    const int bound = lkl_ld32(&lkl_keep.reloc_state) != 0 && ps5_saved_bases.text != 0, beside = op == PS5_OP_FINI_BESIDE;

    if (!kptr((ps5_u64)(unsigned long)td) || !kptr((ps5_u64)(unsigned long)ctx) || uap[PS5_UAP_OP] != op)
        return 22;
    /* Only a core that never got to BIND needs the loader's table, for td_retval.  Any other core uses its own: after an update the
     * loader's table is made for the new core's ID set, and refusing it left the old core unstoppable (console, 2026-12-25). */
    wire = (const ps5_u8 *)(unsigned long)uap[PS5_UAP_FWTABLE];
    if (!bound && (!kptr(uap[PS5_UAP_FWTABLE]) || ps5_fw_validate(wire, ps5_fw_le32(wire + 12))))
        return PS5_E_FWTABLE;
    /* Refuse before census/HALT: the loader may re-arm from a different
     * process while the foreground app still owns this core. */
    if (ps5_exit_controller_active() || lkl_ld32(&lkl_keep.life[LKL_LIFE_PROC_VEC]) != 0) {
        lkl_printf("ps5: FINI refused: controller or guest is still bound; no HALT attempted\n");
        set_result(td, 0, PS5_STATUS(PS5_CORE_STAGE_MAX, 0, 0, PS5_E_FINI_BUSY));
        return LKL_EBUSY;
    }
    FINI_STEP(1);
    if (!bound) {
        /* The core never ran (ARGS-only run, or a run that stopped before BIND): there is nothing to quiesce. */
#ifdef LKL_SMP
        __atomic_store_n(&ps5_sealed, 1, __ATOMIC_RELEASE);
#else
        ps5_sealed = 1;
#endif
        set_result_wire(wire, td, PS5_FINI_RESULT, PS5_STATUS(PS5_CORE_STAGE_MAX, 0, 0, PS5_E_OK));
        return 0;
    }
    FINI_STEP(2);
    lkl_zero(&st, sizeof(st));
    st.size = sizeof(st);
    e = lkl_blob_ctl(td, LKL_CTL_STATE, &st, LKL_CALL_KERNEL);
    if (e)
        return e;
    if (beside) {
        lkl_zero(&lc, sizeof(lc));
        lc.size = sizeof(lc);
        e = lkl_blob_ctl(td, LKL_CTL_LIFECYCLE, &lc, LKL_CALL_KERNEL);
        if (e)
            return e;
        if (lc.nkthread || lc.ncallout || lc.nupcall || lc.mem_wired_bytes) {
            set_result(td, 0, PS5_STATUS(PS5_CORE_STAGE_MAX, 0, 0, PS5_E_DETAIL(PS5_E_FINI_BUSY, lc.state)));
            return LKL_EBUSY;
        }
    }
    FINI_STEP(3);
    PS5_CENSUS(td, "fini start");
    FINI_STEP(4);
    ps5_ptpool_sample("fini start");
    if (ps5_halt_needed()) {
        FINI_STEP(5);
        e = ps5_halt_finalise(td, PS5_FINI_HALT_MS);
        if (e) {
            lkl_printf("ps5: FINI: HALT failed errno %d (state %u): refused, retry allowed\n", e, lkl_ld32(&lkl_keep.state));
            set_result(td, 0, PS5_STATUS(PS5_CORE_STAGE_MAX, 0, 0, PS5_E_DETAIL(PS5_E_FINI_HALT, e)));
            return LKL_EBUSY;
        }
    }
    {   /* Nothing destructive until the seal can succeed: a refusal AFTER the exit handler is unbound and the routes are removed leaves a core that looks prepared but cannot run (a BOOT on it panicked the console, g24).
         * The seal's own conditions that the steps below do not change: an unloadable state and no kthread, callout, upcall or wired byte. */
        struct lkl_ctl_lifecycle_args pre;
        const lkl_u32 ps = lkl_ld32(&lkl_keep.state);

        FINI_STEP(6);
        lkl_zero(&pre, sizeof(pre));
        pre.size = sizeof(pre);
        e = lkl_blob_ctl(td, LKL_CTL_LIFECYCLE, &pre, LKL_CALL_KERNEL);
        if (e)
            return e;
        if (!(ps == LKL_STATE_NONE || (ps == LKL_STATE_BOOTING && !lkl_ld32(&lkl_keep.booted)) || ps == LKL_STATE_HALTED || ps == LKL_STATE_DEAD) ||
            pre.nkthread || pre.ncallout || pre.nupcall || pre.mem_wired_bytes) {
            lkl_printf("ps5: FINI refused: state=%u vec_proc=%u kthread=%u callout=%u upcall=%u in_blob=%u wired=%llu\n", ps, pre.nproc_vec, pre.nkthread, pre.ncallout, pre.nupcall, pre.nin_blob, pre.mem_wired_bytes);
            set_result(td, 0, PS5_STATUS(PS5_CORE_STAGE_MAX, 0, 0, PS5_E_DETAIL(PS5_E_FINI_BUSY, ps)));
            return LKL_EBUSY;
        }
    }
    {   /* The same refusal as below, taken BEFORE anything destructive: an armed upcall record that no layer holds (R29: 18 left by sockets the kernel destroyed itself) must leave a core that is still usable
         * (BIND/ATTACH/ctl alive, FINI retryable), not a half-finalized one that refuses everything until the console reboots. */
        struct ps5_fdnet_stats pre_fs;

        FINI_STEP(7);
        ps5_ad_fdnet_stats(&pre_fs);
        if (pre_fs.upcall_live != 0) {
            lkl_printf("ps5: FINI refused: %u socket upcall record(s) still armed (no layer holds them; stale_released=%u): nothing changed, the core stays usable\n", pre_fs.upcall_live, pre_fs.upcall_stale_released);
            ps5_ad_fdnet_dump_armed(8);
            set_result(td, 0, PS5_STATUS(PS5_CORE_STAGE_MAX, 0, 0, PS5_E_DETAIL(PS5_E_FINI_ROUTES, 0x100u | (pre_fs.upcall_live > 0xffu ? 0xffu : pre_fs.upcall_live))));
            return LKL_EBUSY;
        }
    }
    FINI_STEP(8);
    e = ps5_exit_unbind(&ps5_saved_bases, PS5_EXIT_UNBIND_MS);    /* no thread may be in or enter the process_exit handler when the image is overwritten */
    if (e) {
        lkl_printf("ps5: FINI: the process_exit handler did not drain (errno %d): refused, retry allowed\n", e);
        set_result(td, 0, PS5_STATUS(PS5_CORE_STAGE_MAX, 0, 0, PS5_E_DETAIL(PS5_E_FINI_EXIT, e)));
        return LKL_EBUSY;
    }
#ifdef LKL_SMP
    __atomic_store_n(&ps5_fini_partial, 1, __ATOMIC_RELEASE);
#else
    ps5_fini_partial = 1;               /* from here a refusal leaves the core half-finalized: BIND/BOOT refuse until a FINI seals it */
#endif
    FINI_STEP(9);
    ps5_detach_run(td);                 /* the vector of this process points into the image: back to the native one first */
    {   /* no kernel callback may be routed into an image that is about to be overwritten, and none may be left pointing at a route that is gone */
        struct ps5_fdnet_stats fs;
        unsigned left;

        /* A socket buffer that is still armed holds the routed upcall thunk: with the route removed that thunk is the stock one, whose landing is Sony's stripped d_read stub (int3), so its next wake would
         * panic the kernel.  The core clears every upcall before HALT/teardown completes, so this only fires on a core bug: refuse with the routes kept (nothing sealed, FINI may be retried). */
        FINI_STEP(10);
        ps5_ad_fdnet_stats(&fs);
        if (fs.upcall_live != 0) {
            lkl_printf("ps5: FINI: %u socket upcalls still armed: routes kept\n", fs.upcall_live);
            ps5_ad_fdnet_dump_armed(8);
            set_result(td, 0, PS5_STATUS(PS5_CORE_STAGE_MAX, 0, 0, PS5_E_DETAIL(PS5_E_FINI_ROUTES, 0x100u | (fs.upcall_live > 0xffu ? 0xffu : fs.upcall_live))));
            return LKL_EBUSY;
        }
        FINI_STEP(11);
        if (beside) {
            if (ps5_panicdiag_leave)
                ps5_panicdiag_leave(&ps5_saved_bases);
            left = ps5_cfi_remove_own(&ps5_saved_bases, ctx->module_base, ctx->image_size);
        } else {
            if (ps5_panicdiag_remove)
                (void)ps5_panicdiag_remove(&ps5_saved_bases);   /* stock bytes back (the patch holds no pointer into the image, so a failure here is only logged) */
            if (ps5_gpuhang_remove)
                ps5_gpuhang_remove();
            left = ps5_cfi_remove_all(&ps5_saved_bases);
        }

        if (left) {
            lkl_printf("ps5: FINI: %u CFI route(s) could not be verified removed: refused, retry allowed\n", left);
            set_result(td, 0, PS5_STATUS(PS5_CORE_STAGE_MAX, 0, 0, PS5_E_DETAIL(PS5_E_FINI_ROUTES, left)));
            return LKL_EBUSY;
        }
    }
    FINI_STEP(12);
    e = lkl_host_leavers_gone(PS5_FINI_LEAVE_MS);
    if (e) {
        const struct lkl_host_leaver *s = lkl_host_leaver_stuck();

        lkl_printf("ps5: FINI: %u core kernel thread(s) have not left the blob text, one is '%s' tid %u td_state %u (errno %d): refused, "
                   "retry allowed\n", s->alive, s->name, s->tid, s->state, e);
        set_result(td, 0, PS5_STATUS(PS5_CORE_STAGE_MAX, 0, 0, PS5_E_DETAIL(PS5_E_FINI_LEAVERS, e)));
        return LKL_EBUSY;
    }
    lkl_zero(&lc, sizeof(lc));
    lc.size = sizeof(lc);
    lc.flags = LKL_LC_SEAL;
    FINI_STEP(13);
    e = lkl_blob_ctl(td, LKL_CTL_LIFECYCLE, &lc, LKL_CALL_KERNEL);
    if (e == LKL_EBUSY) {
        lkl_printf("ps5: FINI refused: state=%u vec_proc=%u kthread=%u callout=%u upcall=%u in_blob=%u wired=%llu\n", lc.state,
                   lc.nproc_vec, lc.nkthread, lc.ncallout, lc.nupcall, lc.nin_blob, lc.mem_wired_bytes);
        set_result(td, 0, PS5_STATUS(PS5_CORE_STAGE_MAX, 0, 0, PS5_E_DETAIL(PS5_E_FINI_BUSY, lc.state)));
        return LKL_EBUSY;
    }
    if (e)
        return e;
    FINI_STEP(14);
    ps5_ptpool_sample("fini end");
    FINI_STEP(15);
#ifdef LKL_SMP
    __atomic_store_n(&ps5_sealed, 1, __ATOMIC_RELEASE);
#else
    ps5_sealed = 1;
#endif
    lkl_printf("ps5: FINI ok (sealed)\n");
    FINI_STEP(16);
    set_result(td, PS5_FINI_RESULT, PS5_STATUS(PS5_CORE_STAGE_MAX, 0, 0, PS5_E_OK));
    FINI_STEP(17);
    return 0;
}

int ps5_fini_main(const struct ps5_module_ctx *ctx, unsigned op, void *td, const ps5_u64 *uap)
{
    int e = 0, claimed;

#ifdef LKL_SMP
    e = stage_claim();
    if (e)
        return e;
#endif
    claimed = lkl_cas32(&lkl_keep.boot_fini_gate, 0, 2);
    if (!claimed || (lkl_ld32(&lkl_keep.state) == LKL_STATE_BOOTING && lkl_ld32(&lkl_keep.booted))) {
        /* The second test also fails closed on an orphaned BOOT claim whose
         * issuing control thread is no longer observable through the gate. */
        if (claimed)
            lkl_st32(&lkl_keep.boot_fini_gate, 0);
        FINI_STEP(18);
        lkl_printf("ps5: FINI refused: BOOT/PREPARE in flight or BOOT claim remains; no teardown or seal attempted\n");
#ifdef LKL_SMP
        __atomic_store_n(&stage_busy, 0, __ATOMIC_RELEASE);
#endif
        return LKL_EBUSY;
    }
    e = fini_main(ctx, op, td, uap);
    lkl_st32(&lkl_keep.boot_fini_gate, 0);
#ifdef LKL_SMP
    __atomic_store_n(&stage_busy, 0, __ATOMIC_RELEASE);
#endif
    return e;
}
