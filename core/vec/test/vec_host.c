/*
 * vec_host.c - host unit test of core/vec: trapframe<->regs conversion, fetch_syscall_args semantics
 * (codes 0 and 198 are NOT indirect, r10/rcx/r11), retval, vector finishing, dispatch, sv_trap, sendsig
 * (lock order, kick/exception/page-fault routes, translations), DEAD/lifecycle handling.
 *
 * The FreeBSD structures are mocked with the real field order; the kabi table is filled with the
 * LKL_KABI_* X-macros exactly as the native loader does, so this also exercises lkl_kabi.h.
 * Built twice: default = FreeBSD 11.4 layouts (int sy_narg, syscall_args.narg), -DMOCK_14 = 14.4
 * layouts (u8 sy_narg, syscall_args.original_code, no narg).  See run.sh.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lkl_vec.h"
#include "vec_fast.h"
#include "vec_trace.h"
#include "vec_wrec.h"
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>
#include "lkl_host.h"
#include "mock_bsd.h"
#include "ext_user_if.h"
#include <asm/lkl_vdso32_bridge.h>

unsigned lkl_mm_shortage_backoff(void) { return 0; }      /* core/mm (not linked here): the fault-entry backoff */

static int g_failed, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { g_failed++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); g_checks++; \
    if (_a != _b) { g_failed++; fprintf(stderr, "FAIL %s:%d: %s == %#llx, want %s == %#llx\n", __FILE__, __LINE__, #a, _a, #b, _b); } } while (0)

/* ---- mock imports / host layer ------------------------------------------------------------- */
struct lkl_kimports lkl_core_imports;
struct lkl_kabi lkl_core_kabi;
void *(*vec_test_curthread)(void);
extern void (*vec_test_base_stored)(void *pcb);   /* defined in core/vec/vec_regs.c under LKL_VEC_TEST */
extern void (*vec_test_sync_bases)(void *pcb);    /* ditto */
extern unsigned long (*vec_test_read_cr4)(void);  /* ditto */
extern int vec_test_fsgsbase_enabled(void);       /* ditto */

static struct { int kind; void *td; int rval; int sig; } g_exit1;
static int g_exit1_calls;
static void m_exit1(void *td, int rval, int signo) { g_exit1_calls++; g_exit1.td = td; g_exit1.rval = rval; g_exit1.sig = signo; }
static char g_lockevents[16]; static int g_nlock;
static void m_lock(void *lw, int o, const char *f, int l) { (void)o; (void)f; (void)l; g_lockevents[g_nlock++] = lw == (void *)1 ? 'x' : (lw ? 'L' : '?'); }
static struct mtx *g_pm, *g_psm;
static void m_mtx_lock(void *lw, int o, const char *f, int l)
{ (void)o; (void)f; (void)l; g_lockevents[g_nlock++] = lw == (void *)&g_pm->mtx_lock ? 'P' : lw == (void *)&g_psm->mtx_lock ? 'S' : '?'; }
static void m_mtx_unlock(void *lw, int o, const char *f, int l)
{ (void)o; (void)f; (void)l; g_lockevents[g_nlock++] = lw == (void *)&g_pm->mtx_lock ? 'p' : lw == (void *)&g_psm->mtx_lock ? 's' : '?'; }
static void *g_tdsignal_td; static int g_tdsignal_sig;
static char g_tdsig_lockev;
static void m_tdsignal(void *td, int sig) { g_tdsignal_td = td; g_tdsignal_sig = sig; g_tdsig_lockev = g_nlock ? g_lockevents[g_nlock - 1] : 0; }

static char g_ring[4096]; static int g_ring_n, g_ring_lines;
void lkl_host_log_write(const char *s, int len)
{ if (g_ring_n + len < (int)sizeof(g_ring)) { memcpy(g_ring + g_ring_n, s, (size_t)len); g_ring_n += len; g_ring[g_ring_n] = 0; } g_ring_lines++; }
static int g_dead, g_entry_result, g_entry_calls;
static unsigned long g_stack_set_base, g_stack_set_size; static int g_stack_set_calls, g_stack_cleared;
static void *g_cos_top; static int g_cos_calls;
int lkl_host_is_dead(void) { return g_dead; }
int (*lkl_host_pri_hook)(void *td, int role);
static int g_pri_calls, g_pri_role, g_pri_entry, g_pri_leave, g_pri_lend = 1; static void *g_pri_td;
static int g_pri_leak, g_pri_seq_ok, g_pri_flag_in_entry; static struct lkl_ktask *g_pri_ktp;
static int pri_hook_fn(void *td, int role) { g_pri_calls++; g_pri_role = role; g_pri_td = td; if (role == LKL_PRI_ROLE_LEAK) { g_pri_leak++; g_pri_seq_ok = g_pri_entry == 0 && g_pri_ktp && g_pri_ktp->pri_slept; if (g_pri_ktp) g_pri_ktp->pri_slept = 0; return 0; } if (role == LKL_PRI_ROLE_LEAVE) { g_pri_leave++; if (g_pri_ktp) g_pri_ktp->pri_slept = 0; return 0; } g_pri_entry++; return g_pri_lend; }
int lkl_host_entry_run(struct lkl_host_entry *e, void (*fn)(void *), void *arg)
{ (void)e; g_entry_calls++; if (g_pri_flag_in_entry && g_pri_ktp) g_pri_ktp->pri_slept = 1; /* the policy lent the thread before a lease sleep inside the frame */ if (g_entry_result) return g_entry_result; fn(arg); return LKL_HOST_ENTRY_NORMAL; }
void lkl_host_stack_set(unsigned long base, unsigned long size)
{ if (base) { g_stack_set_base = base; g_stack_set_size = size; g_stack_set_calls++; } else g_stack_cleared++; }
int lkl_call_on_stack(void *top, int (*fn)(void *), void *arg) { g_cos_top = top; g_cos_calls++; return fn(arg); }

/* ext_user mock */
static struct { int calls; void *task; struct lkl_vec_regs in; long ret; int signal, code; uint64_t address; uint32_t trap, err;
    void (*mutate)(struct lkl_vec_regs *); } g_ext[4];
enum { E_SYS, E_PF, E_FAULT, E_RESUME };
static long ext_common(int k, void *task, struct lkl_vec_regs *r)
{ g_ext[k].calls++; g_ext[k].task = task; g_ext[k].in = *r; if (g_ext[k].mutate) g_ext[k].mutate(r); return g_ext[k].ret; }
long lkl_ext_user_syscall(void *task, struct lkl_vec_regs *r) { return ext_common(E_SYS, task, r); }
long lkl_ext_user_resume(void *task, struct lkl_vec_regs *r) { return ext_common(E_RESUME, task, r); }

static unsigned long g_vdso32_entry;
unsigned long lkl_ext_user_vdso32_entry(void *task, unsigned int *cs32)
{
    CHECK(task != NULL);
    *cs32 = 0x87;
    return g_vdso32_entry;
}
long lkl_ext_user_page_fault(void *task, lkl_u64 a, lkl_u32 e, struct lkl_vec_regs *r)
{ g_ext[E_PF].address = a; g_ext[E_PF].err = e; return ext_common(E_PF, task, r); }
long lkl_ext_user_fault(void *task, int sig, int code, lkl_u64 a, lkl_u32 t, lkl_u32 e, struct lkl_vec_regs *r)
{ g_ext[E_FAULT].signal = sig; g_ext[E_FAULT].code = code; g_ext[E_FAULT].address = a; g_ext[E_FAULT].trap = t; g_ext[E_FAULT].err = e;
  return ext_common(E_FAULT, task, r); }

/* segment emulation mock (lkl_ext_user_segemu) and simulated user memory for the copyin import */
static struct { int calls; void *task; struct lkl_vec_segemu rq; long ret; void (*mutate)(struct lkl_vec_regs *); } g_segemu;
long lkl_ext_user_segemu(void *task, const struct lkl_vec_segemu *rq, struct lkl_vec_regs *r)
{ g_segemu.calls++; g_segemu.task = task; g_segemu.rq = *rq; if (g_segemu.ret == 0 && g_segemu.mutate) g_segemu.mutate(r); return g_segemu.ret; }
static int g_ldt_present;
int lkl_ext_user_umip_ldt(void *task) { CHECK(task == (void *)0x1234); return g_ldt_present; }
unsigned long long vec_test_kernel_base;
static struct { uint64_t base; size_t len; uint8_t bytes[64]; } g_umem[4];
static int g_copyout_calls;
static int m_copyout(const void *kaddr, void *uaddr, unsigned long len)
{
    uint64_t a = (uint64_t)(uintptr_t)uaddr;
    g_copyout_calls++;
    for (unsigned i = 0; i < 4; i++)
        if (g_umem[i].len && a >= g_umem[i].base && a + len <= g_umem[i].base + g_umem[i].len) {
            memcpy(g_umem[i].bytes + (a - g_umem[i].base), kaddr, len);
            return 0;
        }
    return 14;
}
static int g_copyin_calls;
static int m_copyin(const void *uaddr, void *kaddr, unsigned long len)
{
    uint64_t a = (uint64_t)(uintptr_t)uaddr;
    g_copyin_calls++;
    for (unsigned i = 0; i < 4; i++)
        if (g_umem[i].len && a >= g_umem[i].base && a + len <= g_umem[i].base + g_umem[i].len) { memcpy(kaddr, g_umem[i].bytes + (a - g_umem[i].base), len); return 0; }
    memset(kaddr, 0x48, len > 1 ? 1 : len); if (len > 1) ((uint8_t *)kaddr)[1] = 0xcf;    /* a failed copyin may leave partial data: here it is a valid `iretq`, so a caller that ignores EFAULT is caught */
    return 14;     /* EFAULT */
}
static void umem_clear(void) { memset(g_umem, 0, sizeof(g_umem)); g_copyin_calls = g_copyout_calls = 0; memset(&g_segemu, 0, sizeof(g_segemu)); g_ldt_present = 0; }
static void umem_insn(unsigned slot, uint64_t base, const void *bytes, size_t len)    /* the instruction followed by readable padding, as in a real text page */
{ uint8_t b[32]; memset(b, 0x90, sizeof(b)); memcpy(b, bytes, len); g_umem[slot].base = base; g_umem[slot].len = sizeof(b); memcpy(g_umem[slot].bytes, b, sizeof(b)); }
static void umem_put(unsigned slot, uint64_t base, const void *bytes, size_t len) { g_umem[slot].base = base; g_umem[slot].len = len; memcpy(g_umem[slot].bytes, bytes, len); }

static struct { int calls; void *task; struct lkl_vec_siginfo si; int ret; } g_qs;
int lkl_external_task_queue_signal(void *task, const struct lkl_vec_siginfo *info)
{ g_qs.calls++; g_qs.task = task; g_qs.si = *info; return g_qs.ret; }
/* native user time + kernel acct stamps of the last entry */
static unsigned long long g_noted_ns; static int g_noted_calls; static unsigned int g_noted_cpu;
void lkl_external_task_note_user_ns(void *task, lkl_u64 ns, unsigned int cpu) { (void)task; g_noted_ns += ns; g_noted_calls++; g_noted_cpu = cpu; }
static unsigned int g_task_vcpu;
unsigned int lkl_external_task_vcpu(void *task) { (void)task; return g_task_vcpu; }
/* raw time fast path: vec_fast.c is not linked into this test; vec_fast_try is a stub driven by g_fast_rc / g_fast_rax (the real one is
 * covered by tests/core_vec_fast_glue_host.c) */
static int g_fast_rc = VF_NORMAL; static uint64_t g_fast_rax;
int vec_fast_try(void *td, struct lkl_ktask *kt, struct lkl_vec_regs *regs)
{ (void)td; (void)kt; if (g_fast_rc == VF_DONE) regs->rax = g_fast_rax; return g_fast_rc; }
int vec_fast_try_ia32(void *td, struct lkl_ktask *kt, struct lkl_vec_regs *regs)
{ return vec_fast_try(td, kt, regs); }
void lkl_vec_fast_enable(void) {}
void lkl_vec_fastident_enable(void) {}
int lkl_vec_fastident_enabled(void) { return 0; }
int lkl_vec_fast_quiesce(lkl_u32 ms) { (void)ms; return 0; }
int lkl_vec_fast_drained(void) { return 1; }
void lkl_vec_fast_stats_get(struct lkl_vec_fast_stats *o) { memset(o, 0, sizeof(*o)); }
static struct { lkl_u64 enter, acquired, released; } g_stamps;
static int g_sclat_valid; static unsigned long long g_sclat_step[8]; static unsigned long long g_sclat_is = 1;
int lkl_external_task_sclat_get(void *t, unsigned long long *o) { (void)t; if (!g_sclat_valid) return 0; memcpy(o, g_sclat_step, sizeof(g_sclat_step)); g_sclat_valid = 0; return 1; }
int lkl_external_task_acct_stamps(void *task, void *out) { (void)task; memcpy(out, &g_stamps, sizeof(g_stamps)); return 0; }
static int g_vfork_ret = 0, g_vfork_calls;
int lkl_ext_user_vfork_wait(void *task) { (void)task; g_vfork_calls++; return g_vfork_ret; }
static void set_pid77(struct lkl_vec_regs *r) { r->rax = 77; }     /* the clone syscall's result: the child's pid */
/* lkl_dev_errno_bsd_to_linux comes from core/dev/dev_errno.c (dev_internal.h pulls the host header). */

/* ---- fixture ---------------------------------------------------------------------------------- */
static struct proc g_proc; static struct thread g_td; static struct trapframe g_tf; static struct pcb g_pcb; static struct sigacts g_ps;
static struct sysentvec g_native_vec, g_linux_vec;
static struct sysent g_native_table[600], g_linux_table[600];
static struct lkl_ktask g_kt;
static char g_stack[16384] __attribute__((aligned(16)));
static struct pcpu g_pcpu;
static void *curthread_mock(void) { return g_pcpu.pc_curthread; }
static void *m_tdfind(int tid, int pid)
{
    if (tid != g_td.td_tid || pid != g_proc.p_pid)
        return NULL;
    m_mtx_lock((void *)&g_proc.p_mtx.mtx_lock, 0, NULL, 0);
    return &g_td;
}
static unsigned g_ops_calls; static long g_ops_action; static int g_ops_ret, g_ops_flag;
static int hook_lifecycle(void *td, struct lkl_ktask *kt, long action, struct lkl_vec_regs *regs)
{ (void)td; g_ops_calls++; g_ops_action = action; regs->rax = 0x777; if (g_ops_flag) kt->pri_slept = 1; return g_ops_ret; }
static int g_fwd_calls, g_fwd_sig, g_fwd_code;
static void hook_forward(void *td, struct lkl_ktask *kt, int sig, int code) { (void)td; (void)kt; g_fwd_calls++; g_fwd_sig = sig; g_fwd_code = code; }
static const struct lkl_vec_ops g_ops = { hook_lifecycle, hook_forward, NULL, NULL, NULL };

static void reset_world(void)
{
    memset(&g_proc, 0, sizeof(g_proc)); memset(&g_td, 0, sizeof(g_td)); memset(&g_tf, 0, sizeof(g_tf)); memset(&g_pcb, 0, sizeof(g_pcb));
    memset(&g_ps, 0, sizeof(g_ps)); memset(&g_kt, 0, sizeof(g_kt)); memset(g_ext, 0, sizeof(g_ext));
    g_pm = &g_proc.p_mtx; g_psm = &g_ps.ps_mtx;
    g_proc.p_sysent = &g_linux_vec; g_proc.p_sigacts = &g_ps;
    g_proc.p_pid = 31;
    g_td.td_tid = 70001;
    g_td.td_proc = &g_proc; g_td.td_frame = &g_tf; g_td.td_pcb = &g_pcb; g_td.td_emuldata = &g_kt;
    lkl_vec_ktask_unregister(&g_kt); (void)lkl_vec_ktask_register(&g_kt);              /* a live endpoint: registered, td matches */
    lkl_vec_ktask_set_native(&g_kt, &g_td, &g_proc);
    g_kt.handle = (void *)0x1234; g_kt.stack_base = (uint64_t)(uintptr_t)g_stack; g_kt.stack_size = sizeof(g_stack);
    g_pcpu.pc_curthread = &g_td;
    g_exit1_calls = 0; g_nlock = 0; memset(g_lockevents, 0, sizeof(g_lockevents));
    g_dead = 0; g_entry_result = 0; g_entry_calls = 0; g_stack_set_calls = g_stack_cleared = 0; g_cos_calls = 0;
    g_ops_calls = 0; g_ops_ret = 0; g_fwd_calls = 0; g_tdsignal_sig = 0;
    g_vdso32_entry = 0;
    lkl_vec_set_ops(NULL);
    memset((void *)&lkl_core_kabi.reserved, 0, 0);
}

static void setup_frame(void)
{
    g_tf.tf_rax = 0; g_tf.tf_rdi = 0x11; g_tf.tf_rsi = 0x22; g_tf.tf_rdx = 0x33; g_tf.tf_rcx = 0x44 /* user r10 */;
    g_tf.tf_r8 = 0x55; g_tf.tf_r9 = 0x66; g_tf.tf_rbx = 0xb1; g_tf.tf_rbp = 0xb2; g_tf.tf_r10 = 0xdead; g_tf.tf_r11 = 0xdead;
    g_tf.tf_r12 = 0xc12; g_tf.tf_r13 = 0xc13; g_tf.tf_r14 = 0xc14; g_tf.tf_r15 = 0xc15;
    g_tf.tf_rip = 0x401000; g_tf.tf_rsp = 0x7ffffffde000; g_tf.tf_rflags = 0x246; g_tf.tf_cs = 0x43; g_tf.tf_ss = 0x3b; g_tf.tf_err = 2;
    g_pcb.pcb_fsbase = 0x7f0000001000; g_pcb.pcb_gsbase = 0;
}

/* ---- tests ----------------------------------------------------------------------------------------- */
static void mk_ksi(ksiginfo_t *k, int sig, int code, int trapno, uint64_t addr);
int vec_entry_is_int80(const void *tf);
static void t_umip(void)
{
    ksiginfo_t k;
    static const uint8_t smsw_ecx[] = { 0x0f, 0x01, 0xe1 };
    static const uint8_t smsw_cx[] = { 0x66, 0x0f, 0x01, 0xe1 };
    static const uint8_t smsw_rcx[] = { 0x48, 0x0f, 0x01, 0xe1 };
    static const uint8_t smsw_mem[] = { 0x0f, 0x01, 0x20 };
    static const uint8_t sgdt_mem[] = { 0x0f, 0x01, 0x00 };
    static const uint8_t sidt_mem[] = { 0x0f, 0x01, 0x08 };
    static const uint8_t sldt_ax[] = { 0x66, 0x0f, 0x00, 0xc0 };
    static const uint8_t str_ax[] = { 0x66, 0x0f, 0x00, 0xc8 };
    static const uint8_t sgdt_16addr[] = { 0x67, 0x0f, 0x01, 0x00 };
    static const uint8_t bad[] = { 0x0f, 0x01, 0xf0 };
    static const uint8_t gdt64[] = { 0, 0, 0, 0, 0xfe, 0xff, 0xff, 0xff, 0xff, 0xff };
    static const uint8_t idt64[] = { 0, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, smsw_ecx, sizeof(smsw_ecx));
    g_tf.tf_err = 0; g_tf.tf_rcx = 0x140000000ull; mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_tf.tf_rcx, 0x180050033ull); CHECK_EQ(g_tf.tf_rip, 0x401003); CHECK_EQ(g_ext[E_FAULT].calls, 0);
    CHECK(strcmp(g_lockevents, "spPS") == 0);

    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, smsw_cx, sizeof(smsw_cx));
    g_tf.tf_err = 0; g_tf.tf_rcx = 0x123456789abcdeffull; mk_ksi(&k, 10, 3, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_tf.tf_rcx, 0x123456789abc0033ull); CHECK_EQ(g_tf.tf_rip, 0x401004);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, smsw_rcx, sizeof(smsw_rcx));
    g_tf.tf_err = 0; g_tf.tf_rcx = (uint64_t)-1; mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_tf.tf_rcx, 0x80050033ull); CHECK_EQ(g_tf.tf_rip, 0x401004);

    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, sgdt_mem, sizeof(sgdt_mem));
    umem_put(1, 0x20001000, gdt64, sizeof(gdt64)); g_tf.tf_rax = 0x20001000; g_tf.tf_err = 0;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_copyout_calls, 1); CHECK(memcmp(g_umem[1].bytes, gdt64, 10) == 0); CHECK_EQ(g_tf.tf_rip, 0x401003);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, sidt_mem, sizeof(sidt_mem));
    umem_put(1, 0x20001000, gdt64, sizeof(gdt64)); g_tf.tf_rax = 0x20001000; g_tf.tf_err = 0;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_copyout_calls, 1); CHECK(memcmp(g_umem[1].bytes, idt64, 10) == 0);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, smsw_mem, sizeof(smsw_mem));
    umem_put(1, 0x20001000, gdt64, sizeof(gdt64)); g_tf.tf_rax = 0x20001000; g_tf.tf_err = 0;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_copyout_calls, 1); CHECK_EQ(g_umem[1].bytes[0], 0x33); CHECK_EQ(g_umem[1].bytes[1], 0x00);
    CHECK_EQ(g_umem[1].bytes[2], 0); /* only two bytes were written */

    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, sldt_ax, sizeof(sldt_ax));
    g_ldt_present = 1; g_tf.tf_err = 0; g_tf.tf_rax = (uint64_t)-1;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_tf.tf_rax, 0xffffffffffff0050ull); CHECK_EQ(g_ext[E_FAULT].calls, 0);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, str_ax, sizeof(str_ax));
    g_tf.tf_err = 0; g_tf.tf_rax = (uint64_t)-1;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_tf.tf_rax, 0xffffffffffff0040ull);

    /* Compat-mode SGDT writes six bytes; address-size override uses 16-bit BX+SI. */
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, sgdt_16addr, sizeof(sgdt_16addr));
    umem_put(1, 0x1234, gdt64, sizeof(gdt64)); g_tf.tf_cs = 0x87; g_tf.tf_err = 0;
    g_tf.tf_rbx = 0x1200; g_tf.tf_rsi = 0x34; mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_copyout_calls, 1); CHECK_EQ(g_tf.tf_rip, 0x401004);
    CHECK_EQ(g_umem[1].bytes[2], 0); CHECK_EQ(g_umem[1].bytes[3], 0); CHECK_EQ(g_umem[1].bytes[4], 0xfe);

    /* Wrong trap/error, non-UMIP bytes, and a bad destination keep the original fault. */
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, smsw_ecx, sizeof(smsw_ecx));
    g_tf.tf_err = 1; mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_ext[E_FAULT].calls, 1); CHECK_EQ(g_tf.tf_rip, 0x401000);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, bad, sizeof(bad));
    g_tf.tf_err = 0; mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_ext[E_FAULT].calls, 1);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, sgdt_mem, sizeof(sgdt_mem));
    g_tf.tf_err = 0; g_tf.tf_rax = 0x20001000;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_copyout_calls, 1); CHECK_EQ(g_ext[E_FAULT].calls, 1); CHECK_EQ(g_tf.tf_rip, 0x401000);
}
static void mut_segemu_ok(struct lkl_vec_regs *r) { r->rip = 0x1234; r->cs = 0x87; r->fs = 0x97; r->fs_base = 0x20001020; }

static void t_segemu32(void)
{
    ksiginfo_t k;
    static const uint8_t gs_ax[] = { 0x8e, 0xe8 };                               /* movw %ax,%gs */
    static const uint8_t gs_ax66[] = { 0x66, 0x8e, 0xe8 };                       /* the same with a redundant operand-size prefix */
    static const uint8_t fs_eax[] = { 0x8e, 0xe0 };                              /* mov %eax,%fs */
    static const uint8_t gs_bp8[] = { 0x8e, 0x6d, 0x08 };                        /* mov 8(%ebp),%gs */
    static const uint8_t gs_abs[] = { 0x8e, 0x2d, 0x00, 0x10, 0x00, 0x20 };      /* mov 0x20001000,%gs (absolute disp32, not rip-relative) */
    static const uint8_t gs_sib[] = { 0x8e, 0x2c, 0x85, 0x00, 0x00, 0x00, 0x20 }; /* mov 0x20000000(,%eax,4),%gs */
    static const uint8_t ds_ax[] = { 0x8e, 0xd8 };                               /* mov %eax,%ds: not a TLS register */
    static const uint8_t addr16[] = { 0x67, 0x8e, 0xe8 };
    static const uint8_t seg_ovr[] = { 0x2e, 0x8e, 0xe8 };
    static const uint8_t rexw[] = { 0x48, 0x8e, 0xe8 };                          /* dec %eax; mov ...: not a REX prefix in 32-bit code */
    static const uint8_t ljmp[] = { 0xff, 0x2e };

    /* a compat-mode (cs != 0x43) #GP: %gs / %fs loads reach Linux flagged COMPAT (and GS), 32-bit operands */
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, gs_ax, sizeof(gs_ax)); g_tf.tf_cs = 0x87; g_tf.tf_rax = 0xffffffffffff006bull; g_segemu.mutate = mut_segemu_ok;
    mk_ksi(&k, 11, 1, 9, 0); g_tf.tf_err = 0x68; lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_segemu.rq.kind, LKL_SEGEMU_MOV_FS); CHECK_EQ(g_segemu.rq.len, 2); CHECK_EQ(g_segemu.rq.value, 0x6b);
    CHECK_EQ(g_segemu.rq.flags, LKL_SEGEMU_F_GS | LKL_SEGEMU_F_COMPAT); CHECK_EQ(g_ext[E_FAULT].calls, 0);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, gs_ax66, sizeof(gs_ax66)); g_tf.tf_cs = 0x87; g_tf.tf_rax = 0x73; g_segemu.mutate = mut_segemu_ok;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_segemu.rq.len, 3); CHECK_EQ(g_segemu.rq.value, 0x73); CHECK_EQ(g_segemu.rq.flags, LKL_SEGEMU_F_GS | LKL_SEGEMU_F_COMPAT);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, fs_eax, sizeof(fs_eax)); g_tf.tf_cs = 0x33; g_tf.tf_rax = 0x63; g_segemu.mutate = mut_segemu_ok;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_segemu.rq.value, 0x63); CHECK_EQ(g_segemu.rq.flags, LKL_SEGEMU_F_COMPAT);
    /* memory operands: 32-bit addressing, wrapped at 4 GiB, no rip-relative form */
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, gs_bp8, sizeof(gs_bp8)); g_tf.tf_cs = 0x87; g_tf.tf_rbp = 0x1ffffffffull; g_segemu.mutate = mut_segemu_ok;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_segemu.rq.ea, 7); CHECK_EQ(g_segemu.rq.flags, LKL_SEGEMU_F_MEM | LKL_SEGEMU_F_GS | LKL_SEGEMU_F_COMPAT); CHECK_EQ(g_segemu.rq.len, 3);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, gs_abs, sizeof(gs_abs)); g_tf.tf_cs = 0x87; g_segemu.mutate = mut_segemu_ok;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_segemu.rq.ea, 0x20001000); CHECK_EQ(g_segemu.rq.len, 6);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, gs_sib, sizeof(gs_sib)); g_tf.tf_cs = 0x87; g_tf.tf_rax = 0x10; g_segemu.mutate = mut_segemu_ok;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_segemu.rq.ea, 0x20000040); CHECK_EQ(g_segemu.rq.len, 7);
    /* refused: another segment register, address-size / segment-override prefixes, a REX-looking byte, a far jump (64-bit-only form), and %gs in 64-bit code */
    {
        const struct { const uint8_t *b; unsigned n; uint64_t cs; } no[] = {
            { ds_ax, sizeof(ds_ax), 0x87 }, { addr16, sizeof(addr16), 0x87 }, { seg_ovr, sizeof(seg_ovr), 0x87 }, { rexw, sizeof(rexw), 0x87 }, { ljmp, sizeof(ljmp), 0x87 },
            { gs_ax, sizeof(gs_ax), 0x43 },
        };
        for (unsigned i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
            reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, no[i].b, no[i].n); g_tf.tf_cs = no[i].cs; g_tf.tf_rax = 0x6b;
            mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
            CHECK_EQ(g_segemu.calls, 0); CHECK_EQ(g_ext[E_FAULT].calls, 1);
        }
    }
    /* a 32-bit instruction that crosses a page boundary is read in two pieces and decoded by the 32-bit decoder both times */
    reset_world(); setup_frame(); umem_clear(); g_tf.tf_cs = 0x87; g_tf.tf_rip = 0x401ffc; g_tf.tf_rax = 0x10;
    umem_put(0, 0x401ffc, gs_sib, 4); umem_insn(1, 0x402000, gs_sib + 4, 3); g_segemu.mutate = mut_segemu_ok;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_segemu.rq.len, 7); CHECK_EQ(g_segemu.rq.ea, 0x20000040); CHECK_EQ(g_copyin_calls, 2);
    /* a truncated 32-bit instruction at the end of readable memory is declined */
    reset_world(); setup_frame(); umem_clear(); g_tf.tf_cs = 0x87; g_tf.tf_rip = 0x401fff; umem_put(0, 0x401fff, gs_ax, 1);
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 0); CHECK_EQ(g_ext[E_FAULT].calls, 1);
}

static void t_segemu(void)
{
    ksiginfo_t k;
    static const uint8_t ljmp_r14[] = { 0x41, 0xff, 0x2e };                      /* ljmp *(%r14) */
    static const uint8_t iretq[] = { 0x48, 0xcf };
    static const uint8_t movfs_ax[] = { 0x66, 0x8e, 0xe0 };                      /* movw %ax,%fs */
    static const uint8_t movfs_mem[] = { 0x41, 0x8e, 0xa5, 0x90, 0x00, 0x00, 0x00 };   /* mov 0x90(%r13),%fs */
    static const uint8_t ud2[] = { 0x0f, 0x0b };
    static const uint8_t ljmp64[] = { 0x49, 0xff, 0x2e };                        /* rex.W ljmp (m16:64): not accepted */
    struct lkl_vec_stats a, b;

    /* accepted forms reach Linux with the resolved operands; the signal is consumed, the image is written back, no fault is reported */
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, ljmp_r14, sizeof(ljmp_r14)); g_tf.tf_r14 = 0x20000800;
    g_segemu.mutate = mut_segemu_ok; lkl_vec_stats_get(&a);
    mk_ksi(&k, 11, 1, 9, 0); g_tf.tf_err = 0x13; lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_segemu.rq.kind, LKL_SEGEMU_FARJMP32); CHECK_EQ(g_segemu.rq.len, 3); CHECK_EQ(g_segemu.rq.ea, 0x20000800);
    CHECK_EQ(g_segemu.rq.flags, 0); CHECK_EQ(g_ext[E_FAULT].calls, 0);
    CHECK_EQ(g_tf.tf_rip, 0x1234); CHECK_EQ(g_tf.tf_cs, 0x87); CHECK_EQ(g_tf.tf_fs, 0x97); CHECK_EQ(g_pcb.pcb_fsbase, 0x20001020);
    CHECK(strcmp(g_lockevents, "spPS") == 0); CHECK_EQ(g_exit1_calls, 0); CHECK_EQ(g_segemu.task, (void *)0x1234);
    lkl_vec_stats_get(&b); CHECK_EQ(b.segemu_done, a.segemu_done + 1); CHECK_EQ(b.segemu_declined, a.segemu_declined);
    CHECK_EQ(b.segemu_redirect_count, a.segemu_redirect_count + 1);
    CHECK(b.segemu_redirect_cycles > a.segemu_redirect_cycles);

    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, iretq, sizeof(iretq)); g_segemu.mutate = mut_segemu_ok;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_segemu.rq.kind, LKL_SEGEMU_IRETQ); CHECK_EQ(g_segemu.rq.len, 2); CHECK_EQ(g_segemu.rq.ea, 0); CHECK_EQ(g_ext[E_FAULT].calls, 0);
    lkl_vec_stats_get(&b);
    CHECK_EQ(b.segemu_redirect_count, a.segemu_redirect_count + 2);

    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, movfs_ax, sizeof(movfs_ax)); g_tf.tf_rax = 0xffffffffffff0063ull; g_segemu.mutate = mut_segemu_ok;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_segemu.rq.kind, LKL_SEGEMU_MOV_FS); CHECK_EQ(g_segemu.rq.len, 3); CHECK_EQ(g_segemu.rq.value, 0x63); CHECK_EQ(g_segemu.rq.flags, 0);
    CHECK_EQ(g_segemu.rq.ea, 0);

    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, movfs_mem, sizeof(movfs_mem)); g_tf.tf_r13 = 0x20000000; g_segemu.mutate = mut_segemu_ok;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_segemu.rq.kind, LKL_SEGEMU_MOV_FS); CHECK_EQ(g_segemu.rq.len, 7); CHECK_EQ(g_segemu.rq.ea, 0x20000090);
    CHECK_EQ(g_segemu.rq.flags, LKL_SEGEMU_F_MEM); CHECK_EQ(g_segemu.rq.value, 0);
    lkl_vec_stats_get(&b);
    CHECK_EQ(b.segemu_redirect_count, a.segemu_redirect_count + 2); /* FS loads are not mode-switch redirects */

    /* rip-relative operand: the address of the NEXT instruction plus the displacement */
    {
        static const uint8_t rel[] = { 0x8e, 0x25, 0x10, 0x00, 0x00, 0x00 };           /* mov 0x10(%rip),%fs */
        reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, rel, sizeof(rel)); g_segemu.mutate = mut_segemu_ok;
        mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
        CHECK_EQ(g_segemu.rq.ea, 0x401000 + 6 + 0x10); CHECK_EQ(g_segemu.rq.len, 6);
    }

    /* Linux declines: nothing is written back, the ordinary fault path runs and reports the #GP */
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, ljmp_r14, sizeof(ljmp_r14)); g_segemu.ret = LKL_EXT_USER_SEGEMU_DECLINED; g_segemu.mutate = mut_segemu_ok;
    lkl_vec_stats_get(&a); mk_ksi(&k, 11, 1, 9, 0); g_tf.tf_err = 0x23; lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_ext[E_FAULT].calls, 1); CHECK_EQ(g_ext[E_FAULT].trap, 13); CHECK_EQ(g_ext[E_FAULT].err, 0x23);
    CHECK_EQ(g_ext[E_FAULT].in.rip, 0x401000); CHECK_EQ(g_ext[E_FAULT].in.cs, 0x43);       /* the fault saw the untouched image */
    lkl_vec_stats_get(&b); CHECK_EQ(b.segemu_declined, a.segemu_declined + 1); CHECK_EQ(b.segemu_done, a.segemu_done);
    CHECK_EQ(b.segemu_redirect_count, a.segemu_redirect_count);
    CHECK(strcmp(g_lockevents, "spPS") == 0);
    /* a Linux error is a decline too (and counted) */
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, iretq, sizeof(iretq)); g_segemu.ret = -12;
    lkl_vec_stats_get(&a); mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_ext[E_FAULT].calls, 1); lkl_vec_stats_get(&b); CHECK_EQ(b.ext_errors, a.ext_errors + 1);

    /* everything else is not decoded into a request */
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, ud2, sizeof(ud2)); mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 0); CHECK_EQ(g_ext[E_FAULT].calls, 1);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, ljmp64, sizeof(ljmp64)); mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 0); CHECK_EQ(g_ext[E_FAULT].calls, 1);
    reset_world(); setup_frame(); umem_clear(); mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);                    /* unreadable instruction page */
    CHECK_EQ(g_segemu.calls, 0); CHECK_EQ(g_ext[E_FAULT].calls, 1); CHECK(g_copyin_calls >= 1);
    /* only a #GP (trap 9), only a hardware SIGSEGV/SIGBUS report, only in 64-bit mode, only for a user task with a usable stack */
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, iretq, sizeof(iretq)); mk_ksi(&k, 11, 1, 12, 0x7f0000500000); lkl_sv_sendsig(NULL, &k, NULL);   /* #PF */
    CHECK_EQ(g_segemu.calls, 0); CHECK_EQ(g_copyin_calls, 0);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, iretq, sizeof(iretq)); mk_ksi(&k, 4, 5, 1, 0); lkl_sv_sendsig(NULL, &k, NULL);                  /* #UD */
    CHECK_EQ(g_segemu.calls, 0); CHECK_EQ(g_copyin_calls, 0);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, iretq, sizeof(iretq)); g_tf.tf_cs = 0x87; mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);   /* compat mode: only the 32-bit forms */
    CHECK_EQ(g_segemu.calls, 0); CHECK_EQ(g_copyin_calls, 1); CHECK_EQ(g_ext[E_FAULT].calls, 1);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0, iretq, sizeof(iretq)); g_tf.tf_rip = 0; mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);        /* rip 0 */
    CHECK_EQ(g_segemu.calls, 0); CHECK_EQ(g_copyin_calls, 0);
    reset_world(); setup_frame(); umem_clear(); g_tf.tf_rip = LKL_VEC_TASK_SIZE; mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);                              /* beyond the user range */
    CHECK_EQ(g_segemu.calls, 0); CHECK_EQ(g_copyin_calls, 0);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, iretq, sizeof(iretq)); g_kt.stack_base = 0; mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);   /* no usable task */
    CHECK_EQ(g_segemu.calls, 0); CHECK_EQ(g_copyin_calls, 0);

    /* an instruction that crosses a page boundary is read in two pieces: accepted when both are readable, declined when the second is not; a short instruction at
     * the very end of a page needs no second read */
    reset_world(); setup_frame(); umem_clear(); g_tf.tf_rip = 0x401ffc; g_tf.tf_r13 = 0x20000000;
    umem_put(0, 0x401ffc, movfs_mem, 4); umem_insn(1, 0x402000, movfs_mem + 4, 3); g_segemu.mutate = mut_segemu_ok;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_segemu.rq.len, 7); CHECK_EQ(g_segemu.rq.ea, 0x20000090); CHECK_EQ(g_copyin_calls, 2);
    reset_world(); setup_frame(); umem_clear(); g_tf.tf_rip = 0x401ffc; umem_put(0, 0x401ffc, movfs_mem, 4);
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 0); CHECK_EQ(g_ext[E_FAULT].calls, 1); CHECK_EQ(g_copyin_calls, 2);
    reset_world(); setup_frame(); umem_clear(); g_tf.tf_rip = 0x401ffe; umem_put(0, 0x401ffe, iretq, 2); g_segemu.mutate = mut_segemu_ok;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_copyin_calls, 1);
    /* the first chunk is read to the page end only (never past a page when the page is the first piece) */
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, iretq, sizeof(iretq)); g_segemu.mutate = mut_segemu_ok;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL); CHECK_EQ(g_copyin_calls, 1);

    /* a page size of 4096: an instruction well inside a 2 KiB-aligned span is read in ONE piece */
    reset_world(); setup_frame(); umem_clear(); g_tf.tf_rip = 0x4017fc; g_tf.tf_r13 = 0x20000000; umem_insn(0, 0x4017fc, movfs_mem, sizeof(movfs_mem)); g_segemu.mutate = mut_segemu_ok;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL); CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_copyin_calls, 1);
    /* at the end of the user range the second piece is not even attempted */
    reset_world(); setup_frame(); umem_clear(); g_tf.tf_rip = LKL_VEC_TASK_SIZE - 4; umem_put(0, LKL_VEC_TASK_SIZE - 4, movfs_mem, 4);
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL); CHECK_EQ(g_segemu.calls, 0); CHECK_EQ(g_copyin_calls, 1);
    /* every general register as the base of the far jmp operand, and as the register source of mov %reg,%fs */
    {
        uint64_t *regs[16] = { &g_tf.tf_rax, &g_tf.tf_rcx, &g_tf.tf_rdx, &g_tf.tf_rbx, &g_tf.tf_rsp, &g_tf.tf_rbp, &g_tf.tf_rsi, &g_tf.tf_rdi,
                               &g_tf.tf_r8, &g_tf.tf_r9, &g_tf.tf_r10, &g_tf.tf_r11, &g_tf.tf_r12, &g_tf.tf_r13, &g_tf.tf_r14, &g_tf.tf_r15 };
        for (unsigned n = 0; n < 16; n++) {
            uint8_t ins[8]; size_t l = 0;

            reset_world(); setup_frame(); umem_clear(); g_segemu.mutate = mut_segemu_ok;
            for (unsigned m = 0; m < 16; m++)
                *regs[m] = 0x20000000ull + m * 0x1000;
            g_tf.tf_rax |= 0x63;            /* rax low bits: not the register under test unless n == 0 */
            if (n >= 8) ins[l++] = 0x41;
            ins[l++] = 0xff;
            if ((n & 7) == 4) { ins[l++] = 0x2c; ins[l++] = 0x24; } else if ((n & 7) == 5) { ins[l++] = 0x6d; ins[l++] = 0x00; } else ins[l++] = (uint8_t)(0x28 | (n & 7));
            umem_insn(0, 0x401000, ins, l);
            mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
            CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_segemu.rq.ea, n == 0 ? 0x20000063ull : 0x20000000ull + n * 0x1000);

            reset_world(); setup_frame(); umem_clear(); g_segemu.mutate = mut_segemu_ok;
            for (unsigned m = 0; m < 16; m++)
                *regs[m] = 0xffff0000ull + m;
            l = 0; if (n >= 8) ins[l++] = 0x41;
            ins[l++] = 0x8e; ins[l++] = (uint8_t)(0xe0 | (n & 7));
            umem_insn(0, 0x401000, ins, l);
            mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
            CHECK_EQ(g_segemu.calls, 1); CHECK_EQ(g_segemu.rq.value, n);    /* low 16 bits of the register under test (0xffff0000 + n, masked) */
        }
    }

    /* the thread left (DEAD): nothing is written back, the locks are not retaken */
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, iretq, sizeof(iretq)); g_dead = 1;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_segemu.calls, 0); CHECK_EQ(g_exit1_calls, 1); CHECK(strcmp(g_lockevents, "sp") == 0);
    g_dead = 0;
}

static struct { uint64_t ra_slot; struct trapframe tf; } g_i80;
static uint8_t g_code[64];

static unsigned g_ia32_fs_updates, g_ia32_gs_updates;
static void m_ia32_fsbase(void *td, lkl_u32 base)
{
    CHECK(td == &g_td); CHECK(g_pcb.pcb_flags & 1);
    CHECK_EQ(g_pcb.pcb_fsbase, base); g_ia32_fs_updates++;
}
static void m_ia32_gsbase(void *td, lkl_u32 base)
{
    CHECK(td == &g_td); CHECK(g_pcb.pcb_flags & 1);
    CHECK_EQ(g_pcb.pcb_gsbase, base); g_ia32_gs_updates++;
}
static void t_ia32_gdt(void)
{
    struct lkl_vec_regs r;
    reset_world(); setup_frame();
    g_kt.ia32_process = 1; g_tf.tf_cs = 0x87;
    g_tf.tf_fs = lkl_core_kabi.k_UFSSEL; g_tf.tf_gs = lkl_core_kabi.k_UGSSEL;
    lkl_vec_regs_from_tf(&g_tf, &g_pcb, 20, &r);
    CHECK_EQ(r.fs, lkl_core_kabi.k_UFSSEL); CHECK_EQ(r.gs, lkl_core_kabi.k_UGSSEL);
    g_ia32_fs_updates = g_ia32_gs_updates = 0;
    lkl_core_imports.update_gdt_fsbase = m_ia32_fsbase;
    lkl_core_imports.update_gdt_gsbase = m_ia32_gsbase;
    r.fs_base = 0x12345000; r.gs_base = 0x98765000;
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &r, 1), 0);
    CHECK_EQ(g_ia32_fs_updates, 1); CHECK_EQ(g_ia32_gs_updates, 1);
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &r, 1), 0);
    CHECK_EQ(g_ia32_fs_updates, 1); CHECK_EQ(g_ia32_gs_updates, 1);
    r.cs = lkl_core_kabi.k_UCODESEL; r.fs_base++; r.gs_base++;
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &r, 0), 0);
    CHECK_EQ(g_ia32_fs_updates, 1); CHECK_EQ(g_ia32_gs_updates, 1);
    lkl_core_imports.update_gdt_fsbase = NULL;
    lkl_core_imports.update_gdt_gsbase = NULL;

    reset_world(); setup_frame(); g_kt.ia32_process = 1; g_tf.tf_cs = 0x87;
    static const unsigned cpus[] = { 0, 1, 1, 3 };
    for (unsigned i = 0; i < sizeof(cpus) / sizeof(cpus[0]); i++) {
        g_td.td_oncpu = cpus[i]; g_tf.tf_rax = 20;
        lkl_dispatch(&g_td, NULL);
    }
#if LKL_CORE_TEST
    CHECK_EQ(lkl_vec_ia32_migration(&g_kt), (2u << 8) | 11u);
#else
    CHECK_EQ(lkl_vec_ia32_migration(&g_kt), 0); /* prod snapshots must keep reserved2 zero */
#endif
}

/* `int $0x80` that arrived as a #GP (the PS5: the IDT gate is DPL 0): error code 0x402 + the two bytes `cd 80` at the saved rip -> the i386 syscall, rip advanced by 2 */
static void mut_int80_trap_ret(struct lkl_vec_regs *r) { r->rax = 0x1234; }
static void t_int80_trap(void)
{
    ksiginfo_t k;
    static const uint8_t i80[] = { 0xcd, 0x80 }, i81[] = { 0xcd, 0x81 }, sc[] = { 0x0f, 0x05 }, i3[] = { 0xcc, 0x80 };
    struct lkl_vec_stats a, b;

    /* compat-mode (an LDT code selector): the i386 register ABI reaches Linux unchanged, tagged as the ia32 table, rip past the instruction */
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, i80, sizeof(i80));
    g_tf.tf_cs = 0x87; g_tf.tf_err = 0x402; g_tf.tf_rax = 0xaaaa000000f3ull; g_tf.tf_rbx = 0xbbbb; g_tf.tf_rcx = 0x1111; g_tf.tf_r10 = 0x2222; g_tf.tf_r11 = 0x3333;
    g_ext[E_SYS].ret = 0; g_ext[E_SYS].mutate = mut_int80_trap_ret; lkl_vec_stats_get(&a);
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_ext[E_SYS].calls, 1); CHECK_EQ(g_ext[E_FAULT].calls, 0); CHECK_EQ(g_segemu.calls, 0);
    CHECK_EQ(g_ext[E_SYS].in.rax, LKL_NR_IA32_TAG | 243); CHECK_EQ(g_ext[E_SYS].in.orig_rax, LKL_NR_IA32_TAG | 243);
    CHECK_EQ(g_ext[E_SYS].in.rip, 0x401002); CHECK_EQ(g_ext[E_SYS].in.rbx, 0xbbbb);
    CHECK_EQ(g_ext[E_SYS].in.rcx, 0x1111); CHECK_EQ(g_ext[E_SYS].in.r10, 0x2222); CHECK_EQ(g_ext[E_SYS].in.r11, 0x3333);        /* the user's own registers: no syscall shuffle */
    CHECK_EQ(g_tf.tf_rax, 0x1234); CHECK_EQ(g_tf.tf_rip, 0x401002);                                                           /* Linux's result reached the frame */
    lkl_vec_stats_get(&b); CHECK_EQ(b.int80_served, a.int80_served + 1); CHECK_EQ(b.compat_syscalls, a.compat_syscalls + 1);
    /* eip wraps at 4 GiB in compat mode, rip does not in 64-bit mode */
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0xfffffffeull, i80, sizeof(i80)); g_tf.tf_cs = 0x87; g_tf.tf_err = 0x402; g_tf.tf_rip = 0xfffffffeull; g_tf.tf_rax = 4;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL); CHECK_EQ(g_ext[E_SYS].calls, 1); CHECK_EQ(g_ext[E_SYS].in.rip, 0);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, i80, sizeof(i80)); g_tf.tf_cs = 0x43; g_tf.tf_err = 0x402; g_tf.tf_rax = 4;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL); CHECK_EQ(g_ext[E_SYS].calls, 1); CHECK_EQ(g_ext[E_SYS].in.rip, 0x401002); CHECK_EQ(g_ext[E_SYS].in.rax, LKL_NR_IA32_TAG | 4);   /* 64-bit code: the same ia32 table */
    /* anything else stays an ordinary #GP: another error code, other bytes, no readable instruction, kernel code selector */
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, i80, sizeof(i80)); g_tf.tf_cs = 0x87; g_tf.tf_err = 0x0;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL); CHECK_EQ(g_ext[E_SYS].calls, 0); CHECK_EQ(g_ext[E_FAULT].calls, 1);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, i80, sizeof(i80)); g_tf.tf_cs = 0x87; g_tf.tf_err = 0x402 + 8;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL); CHECK_EQ(g_ext[E_SYS].calls, 0); CHECK_EQ(g_ext[E_FAULT].calls, 1);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, i81, sizeof(i81)); g_tf.tf_cs = 0x87; g_tf.tf_err = 0x402;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL); CHECK_EQ(g_ext[E_SYS].calls, 0); CHECK_EQ(g_ext[E_FAULT].calls, 1);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, sc, sizeof(sc)); g_tf.tf_cs = 0x87; g_tf.tf_err = 0x402;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL); CHECK_EQ(g_ext[E_SYS].calls, 0); CHECK_EQ(g_ext[E_FAULT].calls, 1);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, i3, sizeof(i3)); g_tf.tf_cs = 0x87; g_tf.tf_err = 0x402;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL); CHECK_EQ(g_ext[E_SYS].calls, 0); CHECK_EQ(g_ext[E_FAULT].calls, 1);
    reset_world(); setup_frame(); umem_clear(); g_tf.tf_cs = 0x87; g_tf.tf_err = 0x402;                                     /* the instruction page is not readable */
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL); CHECK_EQ(g_ext[E_SYS].calls, 0); CHECK_EQ(g_ext[E_FAULT].calls, 1);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, i80, sizeof(i80)); g_tf.tf_cs = 0x20; g_tf.tf_err = 0x402;      /* ring 0 selector: never */
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL); CHECK_EQ(g_ext[E_SYS].calls, 0);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, i80, sizeof(i80)); g_tf.tf_cs = 0x87; g_tf.tf_err = 0x402; g_tf.tf_rip = 0;                                 /* rip 0 */
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL); CHECK_EQ(g_ext[E_SYS].calls, 0);
    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, i80, sizeof(i80)); g_tf.tf_cs = 0x87; g_tf.tf_err = 0x402; g_kt.stack_size = 0;               /* no usable task */
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL); CHECK_EQ(g_ext[E_SYS].calls, 0);
    g_ext[E_SYS].mutate = NULL;
}

static void t_int80(void)
{
    struct lkl_vec_stats a, b;
    unsigned long long saved_base = vec_test_kernel_base;
    uint8_t *call_site = g_code + 16;                                           /* the byte after the `call`: the stub's return address */
    int32_t rel;

    vec_test_kernel_base = (unsigned long long)(uintptr_t)g_code;
    lkl_core_imports.ia32_syscall = (void (*)(void *))(uintptr_t)(g_code + 40);   /* a fake kernel function address */
    memset(g_code, 0x90, sizeof(g_code));
    g_code[11] = 0xe8; rel = (int32_t)((g_code + 40) - call_site); memcpy(g_code + 12, &rel, 4);      /* call ia32_syscall */

#define I80_SETUP() do { reset_world(); setup_frame(); memset(&g_i80, 0, sizeof(g_i80)); g_i80.tf = g_tf; g_td.td_frame = &g_i80.tf; \
        g_i80.ra_slot = (uint64_t)(uintptr_t)call_site; g_i80.tf.tf_rcx = 0x1111; g_i80.tf.tf_r10 = 0x2222; g_i80.tf.tf_r11 = 0x3333; \
        g_i80.tf.tf_rbx = 0xbbbb0000bbbbull; g_i80.tf.tf_rdi = 0x1234; } while (0)
    /* `int $0x80`, eax 243: Linux's ia32 set_thread_area, with the user's registers untouched. */
    I80_SETUP(); g_i80.tf.tf_rax = 0xaaaa000000f3ull; lkl_vec_stats_get(&a);
    CHECK_EQ(vec_entry_is_int80(&g_i80.tf), 1);
    CHECK_EQ(lkl_fetch_syscall_args(&g_td), 0);
    CHECK_EQ(g_i80.tf.tf_rcx, 0x1111); CHECK_EQ(g_i80.tf.tf_r10, 0x2222); CHECK_EQ(g_i80.tf.tf_r11, 0x3333);        /* the syscall shuffle did NOT run */
    g_ext[E_SYS].ret = 0; CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_ext[E_SYS].calls, 1); CHECK_EQ(g_ext[E_SYS].in.rax, LKL_NR_IA32_TAG | 243); CHECK_EQ(g_ext[E_SYS].in.orig_rax, LKL_NR_IA32_TAG | 243);
    CHECK_EQ(g_ext[E_SYS].in.rbx, 0xbbbb0000bbbbull); CHECK_EQ(g_ext[E_SYS].in.rdi, 0x1234);                        /* ebx stays in rbx: Linux reads its low half */
    CHECK_EQ(g_ext[E_SYS].in.rcx, 0x1111); CHECK_EQ(g_ext[E_SYS].in.r10, 0x2222); CHECK_EQ(g_ext[E_SYS].in.r11, 0x3333);
    lkl_vec_stats_get(&b); CHECK_EQ(b.int80_served, a.int80_served + 1); CHECK_EQ(b.int80_enosys, a.int80_enosys);
    /* An ia32 time call can finish in the shared fast table, without a Linux entry. */
    I80_SETUP(); g_i80.tf.tf_rax = LKL_IA32_NR_CLOCK_GETTIME;
    g_fast_rc = VF_DONE; g_fast_rax = 777;
    lkl_fetch_syscall_args(&g_td);
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_ext[E_SYS].calls, 0); CHECK_EQ(g_i80.tf.tf_rax, 777);
    g_fast_rc = VF_NORMAL;
    /* eax 123 */
    I80_SETUP(); g_i80.tf.tf_rax = 123; lkl_fetch_syscall_args(&g_td); lkl_dispatch(&g_td, NULL);
    CHECK_EQ(g_ext[E_SYS].calls, 1); CHECK_EQ(g_ext[E_SYS].in.rax, LKL_NR_IA32_TAG | 123);
    /* All ia32 numbers reach Linux, not just the two historical Wine calls. */
    I80_SETUP(); g_i80.tf.tf_rax = 4; lkl_vec_stats_get(&a); lkl_fetch_syscall_args(&g_td); lkl_dispatch(&g_td, NULL);
    CHECK_EQ(g_ext[E_SYS].calls, 1); CHECK_EQ(g_ext[E_SYS].in.rax, LKL_NR_IA32_TAG | 4);
    CHECK_EQ(g_i80.tf.tf_rcx, 0x1111); CHECK_EQ(g_i80.tf.tf_r11, 0x3333);
    CHECK(g_pcb.pcb_flags & g_td.td_pcb->pcb_flags);
    I80_SETUP(); g_i80.tf.tf_rax = 0x1000000f3ull;      /* eax = 0xf3 would be 243 but rax is not: only eax counts, as on Linux */
    lkl_fetch_syscall_args(&g_td); lkl_dispatch(&g_td, NULL); CHECK_EQ(g_ext[E_SYS].in.rax, LKL_NR_IA32_TAG | 243);
    /* a `syscall` entry (the stub called amd64_syscall): the ordinary path, even for number 243 */
    I80_SETUP(); { int32_t r2 = (int32_t)((g_code + 56) - call_site); memcpy(g_code + 12, &r2, 4); }
    g_i80.tf.tf_rax = 243; CHECK_EQ(vec_entry_is_int80(&g_i80.tf), 0); lkl_fetch_syscall_args(&g_td); lkl_dispatch(&g_td, NULL);
    CHECK_EQ(g_ext[E_SYS].in.rax, 243); CHECK_EQ(g_i80.tf.tf_r10, 0x1111);        /* the shuffle ran: r10 = the stub's TF_RCX */
    memcpy(g_code + 12, &rel, 4);
    /* the private numbers cannot be reached by a `syscall` */
    I80_SETUP(); { int32_t r2 = (int32_t)((g_code + 56) - call_site); memcpy(g_code + 12, &r2, 4); }
    g_i80.tf.tf_rax = LKL_NR_IA32_TAG | 243; lkl_fetch_syscall_args(&g_td); lkl_dispatch(&g_td, NULL);
    CHECK_EQ(g_ext[E_SYS].in.rax, 0xffffffffull); CHECK_EQ(g_ext[E_SYS].in.orig_rax, 0xffffffffull);
    I80_SETUP(); { int32_t r2 = (int32_t)((g_code + 56) - call_site); memcpy(g_code + 12, &r2, 4); }
    g_i80.tf.tf_rax = 0xffff; lkl_fetch_syscall_args(&g_td); lkl_dispatch(&g_td, NULL); CHECK_EQ(g_ext[E_SYS].in.rax, 0xffff);      /* below the private base: unchanged */
    memcpy(g_code + 12, &rel, 4);
    I80_SETUP(); { int32_t r2 = (int32_t)((g_code + 56) - call_site); memcpy(g_code + 12, &r2, 4); }
    g_i80.tf.tf_rax = LKL_NR_PRIVATE_BASE; lkl_fetch_syscall_args(&g_td); lkl_dispatch(&g_td, NULL); CHECK_EQ(g_ext[E_SYS].in.rax, 0xffffffffull);     /* the base itself is private */
    memcpy(g_code + 12, &rel, 4);
    /* the handler address may lie BEFORE the call site (negative rel32); the return address may sit exactly at the kernel base */
    I80_SETUP(); { int32_t r2 = (int32_t)((g_code + 2) - call_site); memcpy(g_code + 12, &r2, 4); }
    lkl_core_imports.ia32_syscall = (void (*)(void *))(uintptr_t)(g_code + 2); CHECK_EQ(vec_entry_is_int80(&g_i80.tf), 1);
    lkl_core_imports.ia32_syscall = (void (*)(void *))(uintptr_t)(g_code + 40); memcpy(g_code + 12, &rel, 4);
    I80_SETUP(); vec_test_kernel_base = (unsigned long long)(uintptr_t)call_site; CHECK_EQ(vec_entry_is_int80(&g_i80.tf), 1);
    vec_test_kernel_base = (unsigned long long)(uintptr_t)call_site + 1; CHECK_EQ(vec_entry_is_int80(&g_i80.tf), 0);
    vec_test_kernel_base = (unsigned long long)(uintptr_t)g_code;
    /* not the stub: no ia32_syscall import, an address below the kernel base, a byte before it that is not a call, a call to somewhere else */
    I80_SETUP(); g_i80.tf.tf_rax = 243; lkl_core_imports.ia32_syscall = NULL; CHECK_EQ(vec_entry_is_int80(&g_i80.tf), 0);
    lkl_core_imports.ia32_syscall = (void (*)(void *))(uintptr_t)(g_code + 40);
    I80_SETUP(); vec_test_kernel_base = (unsigned long long)(uintptr_t)g_code + 32; CHECK_EQ(vec_entry_is_int80(&g_i80.tf), 0);
    vec_test_kernel_base = (unsigned long long)(uintptr_t)g_code; CHECK_EQ(vec_entry_is_int80(&g_i80.tf), 1);
    g_code[11] = 0xe9; CHECK_EQ(vec_entry_is_int80(&g_i80.tf), 0); g_code[11] = 0xe8;
    lkl_core_imports.ia32_syscall = (void (*)(void *))(uintptr_t)(g_code + 41); CHECK_EQ(vec_entry_is_int80(&g_i80.tf), 0);
    lkl_core_imports.ia32_syscall = NULL;
    vec_test_kernel_base = saved_base;
    g_td.td_frame = &g_tf;
#undef I80_SETUP
}

static void bridge_setup(void)
{
    reset_world();
    setup_frame();
    g_kt.ia32_process = 1;
    g_vdso32_entry = 0xf7000000;
    g_tf.tf_rip = g_vdso32_entry + LKL_VDSO32_LRET;
    g_tf.tf_rsp = 0xffffc100;
    g_tf.tf_rax = 0x1234567800000003ull;
    g_tf.tf_rcx = 0x9876;        /* FreeBSD saved the bridge's r10 here */
    g_tf.tf_fs = 0;
    g_tf.tf_gs = 0xa7;
}

static void mut_bridge_restart(struct lkl_vec_regs *r)
{
    r->rip -= 2;
    r->rax = 3;
}

static void mut_bridge_handler(struct lkl_vec_regs *r)
{
    r->rip = 0x40001234;
    r->rsp = 0xffffa000;
}

static void t_vdso32_bridge(void)
{
    struct lkl_vec_stats before, after;
    ksiginfo_t k;

    bridge_setup();
    umem_clear();
    lkl_vec_stats_get(&before);
    g_ext[E_SYS].mutate = mut_int80_trap_ret;
    CHECK_EQ(lkl_fetch_syscall_args(&g_td), 0);
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_ext[E_SYS].calls, 1);
    CHECK_EQ(g_ext[E_SYS].in.orig_rax, LKL_NR_IA32_TAG | 3);
    CHECK_EQ(g_ext[E_SYS].in.rcx, 0x9876);
    CHECK_EQ(g_ext[E_SYS].in.rbx, g_tf.tf_rbx);
    CHECK_EQ(g_ext[E_SYS].in.rdx, g_tf.tf_rdx);
    CHECK_EQ(g_ext[E_SYS].in.rsi, g_tf.tf_rsi);
    CHECK_EQ(g_ext[E_SYS].in.rdi, g_tf.tf_rdi);
    CHECK_EQ(g_ext[E_SYS].in.rbp, g_tf.tf_rbp);
    CHECK_EQ(g_ext[E_SYS].in.cs, 0x87);
    CHECK_EQ(g_ext[E_SYS].in.fs, 0);
    CHECK_EQ(g_ext[E_SYS].in.gs, 0xa7);
    CHECK_EQ(g_ext[E_SYS].in.rsp, 0xffffc100 + LKL_VDSO32_STACK);
    CHECK_EQ(g_ext[E_SYS].in.rip, g_vdso32_entry + LKL_VDSO32_RETURN);
    CHECK_EQ(g_tf.tf_rax, 0x1234);
    CHECK_EQ(g_tf.tf_rcx, 0x9876);
    CHECK_EQ(g_tf.tf_cs, 0x43);
    CHECK_EQ(g_tf.tf_rsp, 0xffffc100);
    CHECK_EQ(g_tf.tf_rip, g_vdso32_entry + LKL_VDSO32_LRET);
    CHECK_EQ(g_copyin_calls, 0);
    lkl_vec_stats_get(&after);
    CHECK_EQ(after.int80_served, before.int80_served);
    CHECK_EQ(after.exceptions, before.exceptions);
    CHECK_EQ(after.compat_syscalls, before.compat_syscalls + 1);

    bridge_setup();
    g_fast_rc = VF_DONE;
    g_fast_rax = 777;
    lkl_fetch_syscall_args(&g_td);
    lkl_dispatch(&g_td, NULL);
    CHECK_EQ(g_ext[E_SYS].calls, 0);
    CHECK_EQ(g_tf.tf_rax, 777);
    CHECK_EQ(g_tf.tf_rcx, 0x9876);
    CHECK_EQ(g_tf.tf_cs, 0x43);
    CHECK_EQ(g_tf.tf_rsp, 0xffffc100);
    CHECK_EQ(g_tf.tf_rip, g_vdso32_entry + LKL_VDSO32_LRET);
    g_fast_rc = VF_NORMAL;

    bridge_setup();
    g_ext[E_SYS].mutate = mut_bridge_restart;
    lkl_fetch_syscall_args(&g_td);
    lkl_dispatch(&g_td, NULL);
    CHECK_EQ(g_tf.tf_cs, 0x87);
    CHECK_EQ(g_tf.tf_rip, g_vdso32_entry);
    CHECK_EQ(g_tf.tf_rsp, 0xffffc100 + LKL_VDSO32_STACK);
    CHECK_EQ(g_tf.tf_rax, 3);

    bridge_setup();
    g_ext[E_SYS].mutate = mut_bridge_handler;
    lkl_fetch_syscall_args(&g_td);
    lkl_dispatch(&g_td, NULL);
    CHECK_EQ(g_tf.tf_cs, 0x87);
    CHECK_EQ(g_tf.tf_rip, 0x40001234);
    CHECK_EQ(g_tf.tf_rsp, 0xffffa000);

    /* Kicks before and after the actual syscall must save compat state. */
    const unsigned int offsets[] = { LKL_VDSO32_LONG, LKL_VDSO32_SYSCALL, LKL_VDSO32_LRET };
    for (unsigned int i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
        bridge_setup();
        g_tf.tf_rip = g_vdso32_entry + offsets[i];
        mk_ksi(&k, lkl_core_kabi.k_LKL_KICK_SIG, 0, 0, 0);
        lkl_sv_sendsig(NULL, &k, NULL);
        CHECK_EQ(g_ext[E_RESUME].calls, 1);
        CHECK_EQ(g_ext[E_RESUME].in.cs, 0x87);
        CHECK_EQ(g_ext[E_RESUME].in.rcx, 0x9876);
        CHECK_EQ(g_ext[E_RESUME].in.rsp, 0xffffc100 + LKL_VDSO32_STACK);
        CHECK_EQ(g_ext[E_RESUME].in.rip, g_vdso32_entry +
                 (offsets[i] == LKL_VDSO32_LRET ? LKL_VDSO32_RETURN : 0));
    }

    /* Disabled, wrong task ABI, or a different IP: keep the x86-64 route. */
    for (unsigned int i = 0; i < 3; i++) {
        bridge_setup();
        g_tf.tf_rax = 3;
        if (i == 0)
            g_vdso32_entry = 0;
        else if (i == 1)
            g_kt.ia32_process = 0;
        else
            g_tf.tf_rip++;
        lkl_fetch_syscall_args(&g_td);
        lkl_dispatch(&g_td, NULL);
        CHECK_EQ(g_ext[E_SYS].in.orig_rax, 3);
        CHECK_EQ(g_ext[E_SYS].in.cs, 0x43);
    }
}

static void t_finish(void)
{
    memset(&g_native_vec, 0, sizeof(g_native_vec)); g_native_vec.sv_size = 500; g_native_vec.sv_table = g_native_table;
    g_native_vec.sv_flags = 0x1234; g_native_vec.sv_mask = 0xff;
    memcpy(&g_linux_vec, &g_native_vec, sizeof(g_linux_vec)); memset(g_linux_table, 0xaa, sizeof(g_linux_table));
    g_linux_vec.sv_table = g_linux_table;
    CHECK_EQ(lkl_vec_linux64_finish((uint8_t *)&g_linux_vec, (uint8_t *)g_linux_table, 600), 0);
    CHECK_EQ(g_linux_vec.sv_size, 1);
    CHECK(g_linux_vec.sv_table == g_linux_table);
    CHECK(g_linux_vec.sv_fetch_syscall_args == (void *)&lkl_fetch_syscall_args);
    CHECK(g_linux_vec.sv_set_syscall_retval == (void *)&lkl_set_syscall_retval);
    CHECK(g_linux_vec.sv_sendsig == (void *)&lkl_sv_sendsig);
    CHECK(g_linux_vec.sv_trap == (void *)&lkl_sv_trap);
    CHECK_EQ(g_linux_vec.sv_flags, 0x1234);                 /* untouched fields keep the native clone */
    CHECK_EQ(g_linux_vec.sv_mask, 0xff);
    CHECK(g_linux_table[0].sy_call == (void *)&lkl_dispatch);
    CHECK_EQ(g_linux_table[0].sy_narg, 6);
    CHECK_EQ(g_linux_table[0].sy_thrcnt, 1);
    CHECK_EQ(g_linux_table[0].sy_entry, 0); CHECK_EQ(g_linux_table[0].sy_return, 0);
    CHECK_EQ(g_linux_table[0].sy_auevent, 0);
#ifdef MOCK_14
    CHECK_EQ(g_linux_table[0].sy_flags, 0);
#else
    CHECK_EQ(g_linux_table[0].sy_flags, 0);
#endif
    CHECK_EQ(((uint8_t *)&g_linux_table[1])[0], 0xaa);      /* nothing beyond entry 0 touched */
    /* missing offsets are refused */
    struct lkl_kabi saved = lkl_core_kabi;
    lkl_core_kabi.sysentvec_sv_trap = LKL_KABI_ABSENT;
    CHECK_EQ(lkl_vec_linux64_finish((uint8_t *)&g_linux_vec, (uint8_t *)g_linux_table, 600), LKL_EINVAL);
    lkl_core_kabi = saved;
    CHECK_EQ(lkl_vec_linux64_finish(NULL, (uint8_t *)g_linux_table, 600), LKL_EINVAL);
}

static void t_fetch(void)
{
    static const unsigned codes[] = { 0, 198, 1, 59, 231, 463, 100000 };
    for (unsigned i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        reset_world(); setup_frame();
        g_tf.tf_rax = codes[i];
        CHECK_EQ(lkl_fetch_syscall_args(&g_td), 0);
        CHECK_EQ(g_td.td_sa.code, codes[i]);                /* 0 and 198 are plain numbers, not SYS_syscall/__syscall */
        CHECK(g_td.td_sa.callp == &g_linux_table[0]);       /* one dispatcher entry for every number */
        CHECK_EQ(g_td.td_sa.args[0], 0x11);                 /* args[0] is still rdi: no indirect-call shift */
        CHECK_EQ(g_td.td_sa.args[1], 0x22);
        CHECK_EQ(g_td.td_sa.args[2], 0x33);
        CHECK_EQ(g_td.td_sa.args[3], 0x44);                 /* r10 (arrived in TF_RCX) */
        CHECK_EQ(g_td.td_sa.args[4], 0x55);
        CHECK_EQ(g_td.td_sa.args[5], 0x66);
        CHECK_EQ(g_tf.tf_r10, 0x44);                        /* tf_r10 = tf_rcx */
        CHECK_EQ(g_tf.tf_rcx, 0x401000);                    /* tf_rcx = tf_rip */
        CHECK_EQ(g_tf.tf_r11, 0x246);                       /* tf_r11 = tf_rflags */
        CHECK_EQ(g_td.td_retval[0], 0); CHECK_EQ(g_td.td_retval[1], 0x33);
#ifdef MOCK_14
        CHECK_EQ(g_td.td_sa.original_code, codes[i]);
#else
        CHECK_EQ(g_td.td_sa.narg, 6);
#endif
    }
    /* never touches user memory (no copyin import exists here): a Linux syscall with 6 register args is complete */
}

/* Stock 11.0's syscallenter passes a stack-local record to the two-argument
 * callback; the mock thread deliberately keeps an unused td_sa as a canary. */
static void t_stack_fetch(void)
{
    struct lkl_kabi saved = lkl_core_kabi;
    struct syscall_args sa;
    int (*fetch)(void *, void *);

    reset_world(); setup_frame();
    g_td.td_sa.code = 0xfeed;
    g_td.td_sa.args[0] = 0xdead;
    lkl_core_kabi.thread_td_sa = LKL_KABI_ABSENT;
    lkl_core_kabi.fork_req_fr_flags2 = LKL_KABI_ABSENT;
    lkl_core_kabi.capabilities = LKL_KABI_CAP_STACK_SYSCALL_ARGS;
    CHECK_EQ(lkl_vec_linux64_finish((uint8_t *)&g_linux_vec,
        (uint8_t *)g_linux_table, 600), 0);
    CHECK(g_linux_vec.sv_fetch_syscall_args ==
        (void *)&lkl_fetch_syscall_args_stack);
    fetch = (int (*)(void *, void *))g_linux_vec.sv_fetch_syscall_args;
    memset(&sa, 0xa5, sizeof(sa));
    g_tf.tf_rax = 198; /* Linux number, not FreeBSD's indirect SYS___syscall */
    CHECK_EQ(fetch(&g_td, &sa), 0);
    CHECK_EQ(sa.code, 198);
    CHECK(sa.callp == &g_linux_table[0]);
#ifdef MOCK_14
    CHECK_EQ(sa.original_code, 198);
#else
    CHECK_EQ(sa.narg, 6);
#endif
    CHECK_EQ(sa.args[0], 0x11);
    CHECK_EQ(sa.args[1], 0x22);
    CHECK_EQ(sa.args[2], 0x33);
    CHECK_EQ(sa.args[3], 0x44);
    CHECK_EQ(sa.args[4], 0x55);
    CHECK_EQ(sa.args[5], 0x66);
    CHECK_EQ(sa.args[6], 0);
    CHECK_EQ(sa.args[7], 0);
    CHECK_EQ(g_td.td_sa.code, 0xfeed);
    CHECK_EQ(g_td.td_sa.args[0], 0xdead);
    CHECK_EQ(g_td.td_retval[0], 0);
    CHECK_EQ(g_td.td_retval[1], 0x33);
    CHECK_EQ(g_tf.tf_r10, 0x44);
    CHECK_EQ(g_tf.tf_rcx, 0x401000);
    CHECK_EQ(g_tf.tf_r11, 0x246);
    g_ext[E_SYS].ret = 0;
    CHECK_EQ(lkl_dispatch(&g_td, sa.args), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_ext[E_SYS].calls, 1);
    CHECK_EQ(g_ext[E_SYS].in.orig_rax, 198);
    lkl_core_kabi = saved;
}

static void t_retval(void)
{
    reset_world(); setup_frame(); g_tf.tf_rax = 0x1234; g_tf.tf_rip = 0x500;
    lkl_set_syscall_retval(&g_td, LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_tf.tf_rax, 0x1234); CHECK_EQ(g_tf.tf_rip, 0x500);
    lkl_set_syscall_retval(&g_td, LKL_VEC_ERESTART);
    CHECK_EQ(g_tf.tf_rip, 0x4fe);
    lkl_set_syscall_retval(&g_td, 22);                      /* EINVAL */
    CHECK_EQ(g_tf.tf_rax, (uint64_t)-22);
    lkl_set_syscall_retval(&g_td, 35);                      /* FreeBSD EAGAIN -> Linux 11 */
    CHECK_EQ(g_tf.tf_rax, (uint64_t)-11);
}

static void t_regs(void)
{
    struct lkl_vec_regs r, back;
    reset_world(); setup_frame();
    g_tf.tf_rax = 0xaaa; g_tf.tf_rbx = 0xbbb; g_tf.tf_rcx = 0xccc; g_tf.tf_r10 = 0x1010; g_tf.tf_r11 = 0x1111;
    g_pcb.pcb_gsbase = 0x7f0000002000;
    lkl_vec_regs_from_tf(&g_tf, &g_pcb, 42, &r);
    CHECK_EQ(r.rax, 0xaaa); CHECK_EQ(r.rbx, 0xbbb); CHECK_EQ(r.rcx, 0xccc); CHECK_EQ(r.r10, 0x1010); CHECK_EQ(r.r11, 0x1111);
    CHECK_EQ(r.rdi, 0x11); CHECK_EQ(r.rsi, 0x22); CHECK_EQ(r.rdx, 0x33); CHECK_EQ(r.r8, 0x55); CHECK_EQ(r.r9, 0x66);
    CHECK_EQ(r.r12, 0xc12); CHECK_EQ(r.r13, 0xc13); CHECK_EQ(r.r14, 0xc14); CHECK_EQ(r.r15, 0xc15); CHECK_EQ(r.rbp, 0xb2);
    CHECK_EQ(r.rip, 0x401000); CHECK_EQ(r.rsp, 0x7ffffffde000); CHECK_EQ(r.rflags, 0x246);
    CHECK_EQ(r.cs, 0x43); CHECK_EQ(r.ss, 0x3b); CHECK_EQ(r.orig_rax, 42);
    CHECK_EQ(r.fs_base, 0x7f0000001000); CHECK_EQ(r.gs_base, 0x7f0000002000);
    /* the field order really is pt_regs: r15 first */
    CHECK(offsetof(struct lkl_vec_regs, r15) == 0 && offsetof(struct lkl_vec_regs, rip) == 16 * 8 && offsetof(struct lkl_vec_regs, fs_base) == 21 * 8);

    /* round trip, with every GPR changed */
    struct lkl_vec_regs n = r;
    n.rax = 1; n.rbx = 2; n.rcx = 3; n.rdx = 4; n.rsi = 5; n.rdi = 6; n.rbp = 7; n.r8 = 8; n.r9 = 9; n.r10 = 10; n.r11 = 11;
    n.r12 = 12; n.r13 = 13; n.r14 = 14; n.r15 = 15; n.rip = 0x402000; n.rsp = 0x7ffffffdf000;
    n.rflags = 0x246 | 0x3000 /* IOPL=3 */ | 0x4000 /* NT */ | 0x20000 /* VM */ | 0x100000 /* VIF */ | 0x200000 /* ID */ | 0x40000 /* AC */;
    n.cs = 0x1111; n.ss = 0x2222; n.orig_rax = 99;
    n.fs_base = 0x7f0000009000; n.gs_base = 0x7f000000a000;
    g_pcb.pcb_flags = 0;
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0);
    CHECK_EQ(g_tf.tf_rax, 1); CHECK_EQ(g_tf.tf_rbx, 2); CHECK_EQ(g_tf.tf_rcx, 3); CHECK_EQ(g_tf.tf_rdx, 4); CHECK_EQ(g_tf.tf_rsi, 5);
    CHECK_EQ(g_tf.tf_rdi, 6); CHECK_EQ(g_tf.tf_rbp, 7); CHECK_EQ(g_tf.tf_r8, 8); CHECK_EQ(g_tf.tf_r9, 9); CHECK_EQ(g_tf.tf_r10, 10);
    CHECK_EQ(g_tf.tf_r11, 11); CHECK_EQ(g_tf.tf_r12, 12); CHECK_EQ(g_tf.tf_r13, 13); CHECK_EQ(g_tf.tf_r14, 14); CHECK_EQ(g_tf.tf_r15, 15);
    CHECK_EQ(g_tf.tf_rip, 0x402000); CHECK_EQ(g_tf.tf_rsp, 0x7ffffffdf000);
    CHECK_EQ(g_tf.tf_rflags, 0x40000 | 0x246);              /* IOPL/NT/VM/VIF/ID dropped, AC kept, IF set */
    CHECK_EQ(g_tf.tf_cs, 0x43); CHECK_EQ(g_tf.tf_ss, 0x3b); /* selectors not taken from Linux */
    CHECK_EQ(g_tf.tf_err, 2);                               /* trap bookkeeping untouched */
    CHECK_EQ(g_pcb.pcb_fsbase, 0x7f0000009000); CHECK_EQ(g_pcb.pcb_gsbase, 0x7f000000a000);
    CHECK_EQ(g_tf.tf_fs, 0x43); CHECK_EQ(g_tf.tf_gs, 0x4b);
    CHECK(g_pcb.pcb_flags & 1);                             /* PCB_FULL_IRET */
    lkl_vec_regs_from_tf(&g_tf, &g_pcb, 99, &back);
    CHECK_EQ(back.rax, 1); CHECK_EQ(back.rip, 0x402000); CHECK_EQ(back.fs_base, 0x7f0000009000);

    /* rflags always has IF and the reserved bit 1, even if Linux cleared them */
    n.rflags = 0; lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0); CHECK_EQ(g_tf.tf_rflags, 0x202);

    /* fs/gs bases at or above TASK_SIZE are refused and counted; the old base stays */
    struct lkl_vec_stats st0, st1;
    lkl_vec_stats_get(&st0);
    n.fs_base = 0x00007ffffffff000ull; n.gs_base = 0xffff800000000000ull;
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 2);
    CHECK_EQ(g_pcb.pcb_fsbase, 0x7f0000009000); CHECK_EQ(g_pcb.pcb_gsbase, 0x7f000000a000);
    lkl_vec_stats_get(&st1); CHECK_EQ(st1.base_rejects - st0.base_rejects, 2);
    n.fs_base = 0x00007fffffffefffull;                      /* last valid byte */
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 1);     /* gs still bad */
    CHECK_EQ(g_pcb.pcb_fsbase, 0x00007fffffffefffull);
}

/* Preemption-safety of the base write-back.  The syscall entry cleared PCB_FULL_IRET while the live FSBASE/KGSBASE MSRs hold the user's bases; cpu_switch with
 * the flag clear saves the live (old) MSR base over pcb_fsbase/pcb_gsbase.  So lkl_vec_regs_to_tf must have PCB_FULL_IRET set BEFORE any base store.  The core
 * calls VEC_BASE_STORED(pcb) right after each store (a test-only hook; no code in production): a store that lands while the flag is clear is exactly the
 * window in which a switch-out loses the new base ("gpgv segfault at 10 in ld-linux ip+0x13eeb").  Single-threaded and deterministic (no data race). */
static unsigned g_ord_stores, g_ord_violations;
static void ord_hook(void *pcb)
{
    g_ord_stores++;
    if (!(__atomic_load_n(&((struct pcb *)pcb)->pcb_flags, __ATOMIC_RELAXED) & 1))
        g_ord_violations++;
}
static void t_regs_base_order(void)
{
    struct lkl_vec_regs n;
    reset_world(); setup_frame();
    lkl_vec_regs_from_tf(&g_tf, &g_pcb, 0, &n);
    g_ord_stores = g_ord_violations = 0;
    vec_test_base_stored = ord_hook;
    for (unsigned long i = 1; i <= 1000; i++) {
        n.fs_base = 0x7f0000000000ul + i * 16;
        n.gs_base = 0x7e0000000000ul + i * 16;
        g_pcb.pcb_flags = 0;                                    /* syscall entry clears PCB_FULL_IRET */
        CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0);
        CHECK(g_pcb.pcb_flags & 1);
        CHECK_EQ(g_pcb.pcb_fsbase, n.fs_base); CHECK_EQ(g_pcb.pcb_gsbase, n.gs_base);
    }
    vec_test_base_stored = NULL;
    CHECK_EQ(g_ord_stores, 2000);                               /* both bases stored every iteration */
    CHECK_EQ(g_ord_violations, 0);
    /* a refused base is never stored and never reaches the hook */
    g_ord_stores = 0; vec_test_base_stored = ord_hook;
    n.fs_base = 0xffff800000000000ull; n.gs_base = g_pcb.pcb_gsbase;
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 1);
    vec_test_base_stored = NULL;
    CHECK_EQ(g_ord_stores, 0);
}

/* Read side: user wrfsbase/wrgsbase change the LIVE MSR behind the pcb's back (the syscall entry cleared PCB_FULL_IRET), so lkl_vec_regs_from_tf must run the
 * pcb-sync protocol (vec_sync_user_bases) BEFORE it reads pcb_fsbase/pcb_gsbase; otherwise Linux sees the stale base, hands it back unchanged, and the
 * exit-path reload (ld_fs/ld_gs) overwrites the user's wrfsbase value.  The hook models the live MSR; the real asm is exercised by fixtures/wrfs_probe.c. */
#define LIVE_FS 0x7f00000aaaa0ull
#define LIVE_GS 0x7f00000bbbb0ull
static unsigned g_sync_calls;
static void sync_hook(void *pcbv)
{
    struct pcb *pcb = pcbv;
    g_sync_calls++;
    if (!(pcb->pcb_flags & 1)) { pcb->pcb_fsbase = LIVE_FS; pcb->pcb_gsbase = LIVE_GS; pcb->pcb_flags |= 1; }
}
static void t_regs_live_bases(void)
{
    struct lkl_vec_regs r, n;
    reset_world(); setup_frame();
    g_pcb.pcb_fsbase = 0x1000; g_pcb.pcb_gsbase = 0x2000; g_pcb.pcb_flags = 0;     /* stale pcb bases, flag cleared by the entry */
    g_sync_calls = 0; vec_test_sync_bases = sync_hook;
    lkl_vec_regs_from_tf(&g_tf, &g_pcb, 42, &r);
    CHECK_EQ(g_sync_calls, 1); CHECK_EQ(r.fs_base, LIVE_FS); CHECK_EQ(r.gs_base, LIVE_GS); CHECK(g_pcb.pcb_flags & 1);
    /* Linux did not touch the bases: the write-back must keep the live values (the wrfsbase survives the syscall) */
    n = r;
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0);
    CHECK_EQ(g_pcb.pcb_fsbase, LIVE_FS); CHECK_EQ(g_pcb.pcb_gsbase, LIVE_GS); CHECK(g_pcb.pcb_flags & 1);
    /* arch_prctl in the same call: the Linux value wins */
    n.fs_base = 0x7f0000123450ull;
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_pcb.pcb_fsbase, 0x7f0000123450ull); CHECK_EQ(g_pcb.pcb_gsbase, LIVE_GS);
    /* flag already set (a trap entry that saved the bases itself): the pcb is authoritative, nothing is replaced */
    g_pcb.pcb_fsbase = 0x3000; g_pcb.pcb_gsbase = 0x4000; g_pcb.pcb_flags = 1;
    lkl_vec_regs_from_tf(&g_tf, &g_pcb, 42, &r);
    CHECK_EQ(r.fs_base, 0x3000); CHECK_EQ(r.gs_base, 0x4000);
    vec_test_sync_bases = NULL;
}

/* The CR4.FSGSBASE cache is initialised concurrently by per-CPU entries: every caller must see the same value, the CR4 reader runs at least once, and (under TSAN) the
 * initialisation is a race-free relaxed atomic access. */
static _Atomic unsigned g_cr4_reads;
static unsigned long cr4_mock_on(void) { atomic_fetch_add(&g_cr4_reads, 1); return 0x10000ul | 0x4a0; }
static unsigned long cr4_mock_off(void) { atomic_fetch_add(&g_cr4_reads, 1); return 0x4a0; }
extern int vec_fsgsbase_cache;
static _Atomic int g_cache_go;
static _Atomic unsigned g_cache_wrong;
static void *cache_thr(void *arg)
{
    int want = (int)(long)arg;
    while (!atomic_load_explicit(&g_cache_go, memory_order_acquire)) ;
    for (int i = 0; i < 2000; i++)
        if (vec_test_fsgsbase_enabled() != want)
            atomic_fetch_add(&g_cache_wrong, 1);
    return NULL;
}
static void t_fsgsbase_cache(void)
{
    for (int want = 0; want <= 1; want++) {
        pthread_t t[4];
        vec_fsgsbase_cache = -1;
        vec_test_read_cr4 = want ? cr4_mock_on : cr4_mock_off;
        atomic_store(&g_cr4_reads, 0); atomic_store(&g_cache_go, 0); atomic_store(&g_cache_wrong, 0);
        for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, cache_thr, (void *)(long)want);
        atomic_store_explicit(&g_cache_go, 1, memory_order_release);
        for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
        CHECK_EQ(atomic_load(&g_cache_wrong), 0);
        CHECK(atomic_load(&g_cr4_reads) >= 1 && atomic_load(&g_cr4_reads) <= 4);   /* read once per racing initialiser at most; never per call */
        CHECK_EQ(vec_fsgsbase_cache, want);
    }
    vec_test_read_cr4 = NULL; vec_fsgsbase_cache = -1;
}


static void t_translations(void)
{
    CHECK_EQ(lkl_vec_signal_to_linux(10), 7);  CHECK_EQ(lkl_vec_signal_to_linux(11), 11); CHECK_EQ(lkl_vec_signal_to_linux(4), 4);
    CHECK_EQ(lkl_vec_signal_to_linux(8), 8);   CHECK_EQ(lkl_vec_signal_to_linux(5), 5);   CHECK_EQ(lkl_vec_signal_to_linux(12), 31);
    CHECK_EQ(lkl_vec_code_to_linux(8, 1), 2);  CHECK_EQ(lkl_vec_code_to_linux(8, 2), 1);  CHECK_EQ(lkl_vec_code_to_linux(8, 3), 3);
    CHECK_EQ(lkl_vec_code_to_linux(11, 1), 1); CHECK_EQ(lkl_vec_code_to_linux(11, 2), 2); CHECK_EQ(lkl_vec_code_to_linux(10, 1), 1);
    static const int map[][2] = { {1, 6}, {3, 3}, {6, 16}, {9, 13}, {10, 1}, {12, 14}, {14, 17}, {18, 0}, {19, 2}, {20, 4}, {21, 5},
        {22, 7}, {23, 8}, {24, 9}, {25, 10}, {26, 11}, {27, 12}, {28, 18}, {29, 19}, {30, 15}, {0, 255}, {2, 255}, {99, 255}, {-1, 255} };
    for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        CHECK_EQ(lkl_vec_trapno_to_linux(map[i][0]), map[i][1]);
}

static unsigned long long rdtsc_(void) { unsigned lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return ((unsigned long long)hi << 32) | lo; }
/* the mocked kernel entry: stamps and step stamps with known spacing, then burns TSC so the core's after-call stamps are later than the kernel's release stamp */
static void sclat_mutate(struct lkl_vec_regs *r)
{
    unsigned long long t = rdtsc_();

    (void)r;
    g_stamps.enter = t + 10; g_stamps.acquired = t + 60; g_stamps.released = t + 1400;
    g_sclat_step[0] = t + 60; g_sclat_step[1] = t + 160; g_sclat_step[2] = t + 210; g_sclat_step[3] = t + 260; g_sclat_step[4] = t + 1260; g_sclat_step[5] = t + 1360;
    g_sclat_step[6] = 777; g_sclat_step[7] = g_sclat_is;
    g_sclat_valid = 1;
    while (rdtsc_() < t + 1500)
        ;
}

static void t_sclat(void)
{
    static struct lkl_vec_sclat h;
    unsigned c, s, b;
    unsigned long long total;

    /* bucket geometry: 4 per octave, the middle of the bucket */
    CHECK_EQ(lkl_vec_sclat_bucket_mid(0), 0); CHECK_EQ(lkl_vec_sclat_bucket_mid(3), 3);
    CHECK_EQ(lkl_vec_sclat_bucket_mid(18), 52);         /* [48, 56) */
    CHECK_EQ(lkl_vec_sclat_bucket_mid(35), 960);        /* [896, 1024) */
    /* off: nothing recorded */
    reset_world(); setup_frame(); lkl_vec_perf_enable(LKL_VEC_PERF_DETAIL); lkl_vec_sclat_enable(0);
    g_ext[E_SYS].mutate = sclat_mutate; g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    lkl_vec_sclat_take(&h);
    for (c = 0, total = 0; c < LKL_VEC_SCLAT_CLASSES; c++) total += h.n[c];
    CHECK_EQ(total, 0);
    g_sclat_valid = 0;
    /* on: one getpid entry lands in class 0 with each stage in the bucket of its exact span */
    reset_world(); setup_frame(); lkl_vec_sclat_enable(1);
    g_ext[E_SYS].mutate = sclat_mutate; g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    lkl_vec_sclat_take(&h);
    CHECK_EQ(h.n[0], 1);
    for (c = 1; c < LKL_VEC_SCLAT_CLASSES; c++) CHECK_EQ(h.n[c], 0);
    for (s = 0; s < LKL_VEC_SCLAT_STAGES; s++) {
        unsigned long long hn = 0;
        for (b = 0; b < LKL_VEC_SCLAT_BUCKETS; b++) hn += h.h[0][s][b];
        CHECK_EQ(hn, 1);                                  /* every stage histogrammed exactly once */
    }
    CHECK_EQ(h.h[0][2][18], 1);                           /* lease 50 */
    {
        unsigned long long bind = 100, imp = 50, pre = 50, body = 1000, expo = 100;
        unsigned bb[5];
        const unsigned long long vals[5] = { bind, imp, pre, body, expo };
        unsigned i;

        for (i = 0; i < 5; i++) { unsigned long long v = vals[i]; unsigned msb = 63 - __builtin_clzll(v); bb[i] = (msb - 1) * 4 + (unsigned)((v >> (msb - 2)) & 3); }
        CHECK_EQ(h.h[0][3][bb[0]], 1); CHECK_EQ(h.h[0][4][bb[1]], 1); CHECK_EQ(h.h[0][5][bb[2]], 1); CHECK_EQ(h.h[0][6][bb[3]], 1); CHECK_EQ(h.h[0][7][bb[4]], 1);
    }
    /* the window is zeroed by take; an entry whose kernel step stamps are not valid (another thread's comm) records nothing */
    lkl_vec_sclat_take(&h);
    for (c = 0, total = 0; c < LKL_VEC_SCLAT_CLASSES; c++) total += h.n[c];
    CHECK_EQ(total, 0);
    reset_world(); setup_frame(); g_ext[E_SYS].mutate = NULL; g_tf.tf_rax = 0; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    lkl_vec_sclat_take(&h);
    for (c = 0, total = 0; c < LKL_VEC_SCLAT_CLASSES; c++) total += h.n[c];
    CHECK_EQ(total, 0);
    /* the per-syscall held time: any task (not only comm "sclat") while the knob is on lands in the row of its number; the histograms only take the sclat thread */
    {
        struct lkl_vec_sysstats a, bq;

        g_sclat_is = 0;
        lkl_vec_sysstats_get(&a);
        reset_world(); setup_frame(); lkl_vec_sclat_enable(1); g_ext[E_SYS].mutate = sclat_mutate; g_tf.tf_rax = 9; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0;
        CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
        lkl_vec_sysstats_get(&bq);
        CHECK_EQ(bq.row[9].n - a.row[9].n, 1); CHECK_EQ(bq.row[9].held_n - a.row[9].held_n, 1); CHECK_EQ(bq.row[9].held_ns - a.row[9].held_ns, 777);
        CHECK(bq.row[9].held_max_ns >= 777); CHECK_EQ(bq.row[9].linux_held - a.row[9].linux_held, 1340);
        lkl_vec_sclat_take(&h);
        for (c = 0, total = 0; c < LKL_VEC_SCLAT_CLASSES; c++) total += h.n[c];
        CHECK_EQ(total, 0);
        /* knob off: no held time recorded */
        lkl_vec_sclat_enable(0); g_sclat_valid = 0;
        lkl_vec_sysstats_get(&a);
        reset_world(); setup_frame(); g_ext[E_SYS].mutate = sclat_mutate; g_tf.tf_rax = 9; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0;
        CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
        lkl_vec_sysstats_get(&bq);
        CHECK_EQ(bq.row[9].n - a.row[9].n, 1); CHECK_EQ(bq.row[9].held_n - a.row[9].held_n, 0);
        lkl_vec_sclat_enable(1); g_sclat_is = 1; g_sclat_valid = 0;
    }
    /* class mapping */
    reset_world(); setup_frame(); g_ext[E_SYS].mutate = sclat_mutate; g_tf.tf_rax = 202; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    reset_world(); setup_frame(); g_ext[E_SYS].mutate = sclat_mutate; g_tf.tf_rax = 435; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    lkl_vec_sclat_take(&h);
    CHECK_EQ(h.n[3], 1); CHECK_EQ(h.n[7], 1);
    g_ext[E_SYS].mutate = NULL;
    lkl_vec_sclat_enable(0); lkl_vec_perf_enable(0);
}

static void t_perf(void)
{
    struct lkl_snap_perf sp;
    unsigned long long hn;
    unsigned p, b;

    /* off (default): nothing is counted */
    reset_world(); setup_frame(); lkl_vec_perf_enable(0);
    g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    memset(&sp, 0, sizeof(sp)); lkl_vec_perf_get(&sp);
    CHECK_EQ(sp.entries[0], 0); CHECK_EQ(sp.flags & LKL_PERF_F_ON, 0);
    /* on: one syscall entry with kernel stamps 100/150/400 -> LEASE_WAIT 50 (bucket 6), LINUX 250 (bucket 8) */
    reset_world(); setup_frame(); lkl_vec_perf_enable(LKL_VEC_PERF_DETAIL);
    g_stamps.enter = 100; g_stamps.acquired = 150; g_stamps.released = 400;
    g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    memset(&sp, 0, sizeof(sp)); lkl_vec_perf_get(&sp);
    CHECK_EQ(sp.flags & LKL_PERF_F_ON, LKL_PERF_F_ON);
    CHECK_EQ(sp.entries[0], 1); CHECK_EQ(sp.entries[1], 0); CHECK_EQ(sp.entries[2], 0);
    CHECK_EQ(sp.phase_sum[LKL_PERF_LEASE_WAIT], 50); CHECK_EQ(sp.phase_max[LKL_PERF_LEASE_WAIT], 50);
    CHECK_EQ(sp.phase_sum[LKL_PERF_LINUX], 250);
    CHECK_EQ(sp.phase_hist[LKL_PERF_LEASE_WAIT][6], 1); CHECK_EQ(sp.phase_hist[LKL_PERF_LINUX][8], 1);
    for (p = 0; p < LKL_PERF_PHASES; p++) {         /* every phase of the entry is histogrammed exactly once */
        hn = 0;
        for (b = 0; b < LKL_PERF_HIST; b++) hn += sp.phase_hist[p][b];
        CHECK_EQ(hn, 1);
    }
    /* turning it off keeps the counters readable and stops counting; turning it on again zeroes them */
    lkl_vec_perf_enable(0);
    reset_world(); setup_frame(); g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td);
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    memset(&sp, 0, sizeof(sp)); lkl_vec_perf_get(&sp);
    CHECK_EQ(sp.entries[0], 1); CHECK_EQ(sp.flags & LKL_PERF_F_ON, 0);
    lkl_vec_perf_enable(LKL_VEC_PERF_DETAIL); memset(&sp, 0, sizeof(sp)); lkl_vec_perf_get(&sp); CHECK_EQ(sp.entries[0], 0);
    lkl_vec_perf_enable(0);

    /* Release fault timing does not turn on syscall entry instrumentation. */
    lkl_vec_perf_enable(LKL_VEC_PERF_FAULT);
    reset_world(); setup_frame();
    g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    g_tf.tf_addr = 0x7f0012345000; g_tf.tf_err = 0x6;
    g_ext[E_PF].ret = 0;
    CHECK_EQ(lkl_sv_trap(&g_td), 0);
    memset(&sp, 0, sizeof(sp)); lkl_vec_perf_get(&sp);
    CHECK_EQ(sp.flags, 0); CHECK_EQ(sp.entries[0], 0); CHECK_EQ(sp.entries[1], 0);
    {
        lkl_u64 calls, pre, ext, post;

        lkl_vec_fault_perf_get(&calls, &pre, &ext, &post);
        CHECK_EQ(calls, 1); CHECK(pre > 0); CHECK(ext > 0); CHECK(post > 0);
    }
    lkl_vec_perf_enable(0);
}

static void t_user_time(void)
{
    /* td_uticks delta between entries is noted (ns) for the next entry; first entry only takes the baseline */
    struct lkl_kabi saved = lkl_core_kabi;

    reset_world(); setup_frame();
    lkl_core_kabi.thread_td_uticks = (lkl_u32)offsetof(struct thread, td_rb_inact); lkl_core_kabi.k_UTICK_NS = 7874016;
    g_noted_ns = 0; g_noted_calls = 0;
    lkl_vec_set_vcpus(4);
    g_td.td_oncpu = 1;
    g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0;
    *(unsigned *)((char *)&g_td + lkl_core_kabi.thread_td_uticks) = 50;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN); CHECK_EQ(g_noted_calls, 0);
    g_td.td_oncpu = 2;
    *(unsigned *)((char *)&g_td + lkl_core_kabi.thread_td_uticks) = 55;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN); CHECK_EQ(g_noted_ns, 5ull * 7874016);
    CHECK_EQ(g_noted_cpu, 2);
    g_td.td_oncpu = 0xff;
    *(unsigned *)((char *)&g_td + lkl_core_kabi.thread_td_uticks) = 56;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_noted_ns, 6ull * 7874016); CHECK_EQ(g_noted_cpu, 2);
    lkl_vec_set_vcpus(1);
    lkl_core_kabi = saved;
}

/* ---- LKL_BOOT_F_TRACE: the syscall / process-lifecycle trace ring ------------------------------------------------------ */
static uint64_t g_trace_rax, g_trace_orig_rax;
static void m_trace_rax(struct lkl_vec_regs *r) { r->rax = g_trace_rax; if (g_trace_orig_rax) r->orig_rax = g_trace_orig_rax; }
/* Each writer produces at least n events and then KEEPS producing (bounded: 20 s of real time, 900000 events) until the reader has delivered a record WHILE the
 * writers were running (g_trace_reader_seen): the concurrent-delivery assertion no longer depends on how the scheduler happens to interleave a fixed number of
 * reader rounds with the writers.  `produced` is what the ring must account for (written + dropped). */
struct trace_writer { int id, n; long produced; };
static _Atomic int g_trace_reader_seen, g_trace_writers_done;
static void *trace_writer_main(void *p)
{
    struct trace_writer *w = p;
    struct timespec t0, now;
    int i;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (i = 0; i < 900000; i++) {
        if (i >= w->n) {
            if (atomic_load(&g_trace_reader_seen)) break;
            if ((i & 1023) == 0) {
                clock_gettime(CLOCK_MONOTONIC, &now);
                if (now.tv_sec - t0.tv_sec >= 20) break;
            }
        }
        vec_trace_syscall(&g_kt, 1000 + (unsigned)w->id, (lkl_u64)i, (lkl_s64)w->id * 1000000 + i, 0);
    }
    w->produced = i;
    atomic_fetch_add(&g_trace_writers_done, 1);
    return NULL;
}

static void t_trace(void)
{
    static struct lkl_trace_event ring[8];
    struct lkl_trace_event ev[32];
    struct lkl_snap_trace h;
    lkl_u64 next, lost;
    unsigned n;

    /* off (the default): nothing is recorded, the reader reports a disabled empty ring, a dispatched syscall costs only the branch */
    reset_world(); setup_frame();
    CHECK_EQ(vec_trace_on(), 0);
    g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 7;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    memset(&h, 0, sizeof(h));
    CHECK_EQ(lkl_vec_trace_read(0, ev, 32, &next, &lost, &h), 0); CHECK_EQ(h.flags & LKL_TRACE_F_ON, 0);
    CHECK(lkl_vec_trace_stop() == NULL);

    /* on: one paired record per syscall with identity, number, the final result and ordered TSC stamps */
    memset(ring, 0, sizeof(ring));
    lkl_vec_trace_start(ring, 8);
    reset_world(); setup_frame();
    g_kt.linux_tgid = 4242; g_kt.linux_tid = 4243;
    g_ext[E_SYS].mutate = m_trace_rax;
    g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0; g_trace_rax = 4242;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    g_tf.tf_rax = 2; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0; g_trace_rax = (uint64_t)-2;   /* open() -> ENOENT */
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    memset(&h, 0, sizeof(h));
    n = lkl_vec_trace_read(0, ev, 32, &next, &lost, &h);
    CHECK_EQ(n, 2); CHECK_EQ(next, 3); CHECK_EQ(lost, 0); CHECK_EQ(h.written, 2); CHECK_EQ(h.first_seq, 1); CHECK_EQ(h.flags & LKL_TRACE_F_ON, 1);
    CHECK_EQ(h.ring_events, 8); CHECK_EQ(h.event_size, 128);
    CHECK_EQ(ev[0].seq, 1); CHECK_EQ(ev[0].type, LKL_TRACE_SYSCALL); CHECK_EQ(ev[0].nr, 39); CHECK_EQ(ev[0].value, 4242);
    CHECK_EQ(ev[0].pid, 4242); CHECK_EQ(ev[0].tid, 4243); CHECK_EQ(ev[0].flags, 0); CHECK(ev[0].ts_exit >= ev[0].ts_entry && ev[0].ts_entry != 0);
    CHECK_EQ(ev[1].seq, 2); CHECK_EQ(ev[1].nr, 2); CHECK_EQ(ev[1].value, -2);
    /* a reader resuming from next sees nothing new; from seq 2 it sees one event */
    CHECK_EQ(lkl_vec_trace_read(next, ev, 32, &next, &lost, NULL), 0);
    CHECK_EQ(lkl_vec_trace_read(2, ev, 32, &next, &lost, NULL), 1); CHECK_EQ(ev[0].seq, 2);

    /* a call the raw fast table served is traced too, marked FAST, with its result and without entering Linux */
    g_fast_rc = VF_DONE; g_fast_rax = 1234567;
    g_tf.tf_rax = 228; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].calls = 0;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    g_fast_rc = VF_NORMAL;
    CHECK_EQ(g_ext[E_SYS].calls, 0);
    CHECK_EQ(lkl_vec_trace_read(3, ev, 32, &next, &lost, NULL), 1);
    CHECK_EQ(ev[0].nr, 228); CHECK_EQ(ev[0].flags, LKL_TRACE_FLAG_FAST); CHECK_EQ(ev[0].value, 1234567); CHECK_EQ(ev[0].seq, 3);
    /* a successful execve is flagged NORETURN with value 0 (the old image never sees a return: the registers are the new image's start);
     * a failing one keeps its -errno.  The EXEC record's path is written by core/proc from the Linux side (exe_file), not read from guest memory. */
    g_tf.tf_rax = 59; lkl_fetch_syscall_args(&g_td);
    g_ext[E_SYS].ret = 0; g_trace_rax = 0; g_trace_orig_rax = (uint64_t)-1;          /* the new image's start registers carry orig_rax = -1 */
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    g_trace_orig_rax = 0;
    g_tf.tf_rax = 59; lkl_fetch_syscall_args(&g_td); g_trace_rax = (uint64_t)-2;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(lkl_vec_trace_read(4, ev, 32, &next, &lost, NULL), 2);
    CHECK_EQ(ev[0].nr, 59); CHECK_EQ(ev[0].flags & LKL_TRACE_FLAG_NORETURN, LKL_TRACE_FLAG_NORETURN); CHECK_EQ(ev[0].value, 0);
    CHECK_EQ(ev[1].nr, 59); CHECK_EQ(ev[1].flags, 0); CHECK_EQ(ev[1].value, -2);
    {   /* native faults: the last one delivered to Linux is remembered; a syscall ends the window; FAULT is written only from that memory */
        struct lkl_vec_regs fr;

        g_tf.tf_addr = 0xdead000; g_tf.tf_err = 6;
        (void)fr;
        CHECK_EQ(lkl_sv_trap(&g_td), 0);
        CHECK_EQ(g_kt.fault_valid, 1); CHECK_EQ(g_kt.fault_addr, 0xdead000); CHECK_EQ(g_kt.fault_trap, 14);
        vec_trace_fault(&g_kt, 11);
        CHECK_EQ(g_kt.fault_valid, 0);
        CHECK_EQ(lkl_vec_trace_read(6, ev, 32, &next, &lost, NULL), 1);
        CHECK_EQ(ev[0].type, LKL_TRACE_FAULT); CHECK_EQ(ev[0].value, 11); CHECK_EQ(ev[0].aux, 0xdead000); CHECK_EQ(ev[0].nr, 14); CHECK_EQ(ev[0].pid, 4242);
        vec_trace_fault(&g_kt, 11);                                              /* nothing remembered: no record */
        CHECK_EQ(lkl_vec_trace_read(7, ev, 32, &next, &lost, NULL), 0);
        CHECK_EQ(lkl_sv_trap(&g_td), 0); CHECK_EQ(g_kt.fault_valid, 1);
        g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0; g_trace_rax = 1;
        CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
        CHECK_EQ(g_kt.fault_valid, 0);                                           /* a syscall in between: the fault is not blamed for a later signal */
        vec_trace_fault(&g_kt, 11);
        CHECK_EQ(lkl_vec_trace_read(7, ev, 32, &next, &lost, NULL), 1);         /* only the getpid record of that syscall */
        CHECK_EQ(ev[0].type, LKL_TRACE_SYSCALL);
    }
    vec_trace_exec(4242, 4243, "/usr/lib/systemd/systemd-logind", 31);
    vec_trace_fork(&g_kt, 4300, 77);
    vec_trace_exit(&g_kt, 0x100, 0);
    vec_trace_exit(&g_kt, 9, LKL_TRACE_FLAG_THREAD);
    n = lkl_vec_trace_read(8, ev, 32, &next, &lost, &h);
    CHECK_EQ(n, 4); CHECK_EQ(ev[0].type, LKL_TRACE_EXEC); CHECK_EQ(ev[0].path_len, 31); CHECK(!memcmp(ev[0].path, "/usr/lib/systemd/systemd-logind", 31));
    CHECK_EQ(ev[0].pid, 4242); CHECK_EQ(ev[1].type, LKL_TRACE_FORK); CHECK_EQ(ev[1].pid, 4242); CHECK_EQ(ev[1].value, 4300); CHECK_EQ(ev[1].aux, 77);
    CHECK_EQ(ev[2].type, LKL_TRACE_EXIT); CHECK_EQ(ev[2].value, 0x100); CHECK_EQ(ev[2].flags, 0);
    CHECK_EQ(ev[3].type, LKL_TRACE_EXIT); CHECK_EQ(ev[3].flags, LKL_TRACE_FLAG_THREAD);
    /* a path longer than the record keeps its TAIL (the basename identifies the program) and says so */
    {
        char big[200];

        memset(big, 'd', sizeof(big)); big[sizeof(big) - 1] = '\0';
        memcpy(big + sizeof(big) - 8, "polkitd", 8);
        vec_trace_exec(1, 1, big, (lkl_u32)strlen(big));
        CHECK_EQ(lkl_vec_trace_read(12, ev, 1, &next, &lost, NULL), 1);
        CHECK_EQ(ev[0].path_len, LKL_TRACE_PATH_MAX); CHECK_EQ(ev[0].flags & LKL_TRACE_FLAG_PATH_TAIL, LKL_TRACE_FLAG_PATH_TAIL);
        CHECK(!memcmp(ev[0].path + LKL_TRACE_PATH_MAX - 7, "polkitd", 7));
    }

    /* overflow: the ring keeps the newest 8; a reader that asks for an overwritten seq is told how many were lost, never handed stale data */
    lkl_vec_trace_start(ring, 8);
    for (int i = 0; i < 20; i++) vec_trace_syscall(&g_kt, 100 + (unsigned)i, 1, i, 0);
    memset(&h, 0, sizeof(h));
    n = lkl_vec_trace_read(1, ev, 32, &next, &lost, &h);
    CHECK_EQ(h.written, 20); CHECK_EQ(h.overwritten, 12); CHECK_EQ(h.first_seq, 13);
    CHECK_EQ(n, 8); CHECK_EQ(lost, 12); CHECK_EQ(next, 21);
    for (unsigned i = 0; i < n; i++) { CHECK_EQ(ev[i].seq, 13 + i); CHECK_EQ(ev[i].nr, 112 + i); CHECK_EQ(ev[i].value, (long long)(12 + i)); }
    CHECK_EQ(lkl_vec_trace_read(15, ev, 2, &next, &lost, NULL), 2); CHECK_EQ(ev[0].seq, 15); CHECK_EQ(lost, 0); CHECK_EQ(next, 17);   /* in range: exact */
    CHECK_EQ(lkl_vec_trace_read(0, ev, 3, &next, &lost, NULL), 3); CHECK_EQ(ev[0].seq, 13); CHECK_EQ(lost, 12);                          /* 0 = oldest kept */
    /* a record whose check fails (interleaved by lapped writers) is never handed out: dropped, counted as lost and as torn */
    lkl_vec_trace_start(ring, 8);
    for (int i = 0; i < 3; i++) vec_trace_syscall(&g_kt, 200 + (unsigned)i, 1, i, 0);
    ring[1].value ^= 0x55;
    memset(&h, 0, sizeof(h));
    n = lkl_vec_trace_read(1, ev, 8, &next, &lost, &h);
    CHECK_EQ(n, 2); CHECK_EQ(ev[0].seq, 1); CHECK_EQ(ev[1].seq, 3); CHECK_EQ(lost, 1); CHECK_EQ(h.torn, 1); CHECK_EQ(next, 4);
    /* restarting resets the counters; stopping hands the buffer back and disables recording */
    lkl_vec_trace_start(ring, 8);
    memset(&h, 0, sizeof(h)); CHECK_EQ(lkl_vec_trace_read(0, ev, 8, &next, &lost, &h), 0); CHECK_EQ(h.written, 0);
    CHECK(lkl_vec_trace_stop() == ring);
    CHECK_EQ(vec_trace_on(), 0);
    vec_trace_syscall(&g_kt, 1, 1, 1, 0);                                                         /* ignored */
    CHECK_EQ(lkl_vec_trace_read(0, ev, 8, &next, &lost, &h), 0);

    /* a writer preempted mid-record (its slot BUSY with a ticket a whole lap behind): the next lap's writer must not overtake it - it records
     * nothing, no ticket is consumed (gapless), the drop is counted - and when the stalled writer finishes the stream continues exactly */
    lkl_vec_trace_start(ring, 8);
    for (int i = 0; i < 8; i++) vec_trace_syscall(&g_kt, 300 + (unsigned)i, 1, i, 0);           /* tickets 1..8, head 8 */
    ring[0].seq = LKL_TRACE_SEQ_BUSY | 1;                                                       /* ticket 1's writer "stalled" in its slot */
    vec_trace_syscall(&g_kt, 400, 1, 99, 0);                                                    /* wants ticket 9 = slot 0: dropped */
    vec_trace_syscall(&g_kt, 401, 1, 98, 0);
    memset(&h, 0, sizeof(h));
    n = lkl_vec_trace_read(2, ev, 8, &next, &lost, &h);
    CHECK_EQ(h.written, 8); CHECK_EQ(h.dropped, 2);
    CHECK_EQ(n, 7); CHECK_EQ(ev[0].seq, 2); CHECK_EQ(ev[6].seq, 8); CHECK_EQ(next, 9);          /* seq 1 (the busy slot) is not handed out */
    CHECK_EQ(lkl_vec_trace_read(1, ev, 8, &next, &lost, &h), 0); CHECK_EQ(next, 1);              /* a read at the busy ticket stops: not ready */
    ring[0].seq = 1;                                                                            /* the stalled writer publishes */
    vec_trace_syscall(&g_kt, 402, 1, 97, 0);                                                    /* ticket 9 now lands in slot 0 */
    memset(&h, 0, sizeof(h));
    n = lkl_vec_trace_read(2, ev, 8, &next, &lost, &h);
    CHECK_EQ(h.written, 9); CHECK_EQ(h.dropped, 2); CHECK_EQ(n, 8); CHECK_EQ(ev[7].seq, 9); CHECK_EQ(ev[7].nr, 402); CHECK_EQ(next, 10);
    CHECK(lkl_vec_trace_stop() == ring);

    /* concurrent producers into a tiny ring while a reader validates every record it gets: no torn/mixed record (nr/value/ts agree) */
    {
        pthread_t th[4];
        struct trace_writer w[4];
        lkl_u64 cursor = 0, seen = 0;
        volatile int stop = 0;

        long produced = 0;
        struct timespec t0, now;
        int done = 0;

        atomic_store(&g_trace_reader_seen, 0); atomic_store(&g_trace_writers_done, 0);
        lkl_vec_trace_start(ring, 8);
        for (int i = 0; i < 4; i++) { w[i].id = i; w[i].n = 20000; w[i].produced = 0; pthread_create(&th[i], NULL, trace_writer_main, &w[i]); }
        (void)stop;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        /* read (and validate every record) for as long as any writer runs; the writers keep going (bounded, 20 s of real time) until a record has been delivered
         * to this reader while they ran, so the reader always overlaps them */
        while (!done) {
            n = lkl_vec_trace_read(cursor, ev, 8, &cursor, &lost, NULL);
            for (unsigned i = 0; i < n; i++) {
                int id = (int)ev[i].nr - 1000;

                CHECK(id >= 0 && id < 4);
                CHECK_EQ(ev[i].value / 1000000, id);                                              /* value encodes the writer id like nr does */
                CHECK_EQ(ev[i].ts_entry, (lkl_u64)(ev[i].value % 1000000));
                seen++;
            }
            if (seen > 0) atomic_store(&g_trace_reader_seen, 1);
            clock_gettime(CLOCK_MONOTONIC, &now);
            done = atomic_load(&g_trace_writers_done) == 4;
            if (!done && now.tv_sec - t0.tv_sec >= 25) break;                                   /* writers stuck: the checks below fail */
        }
        for (int i = 0; i < 4; i++) { pthread_join(th[i], NULL); produced += w[i].produced; }
        memset(&h, 0, sizeof(h));
        (void)lkl_vec_trace_read(0, ev, 0, &next, &lost, &h);
        CHECK_EQ(h.written + h.dropped, (lkl_u64)produced); CHECK(seen > 0);   /* every produced event is either in the stream or counted dropped; the reader got records while the writers ran */
        CHECK_EQ(h.torn, 0);                                                    /* slots are exclusive: a reader never sees a mixed record */
        fprintf(stderr, "t_trace concurrent: delivered %llu, written %llu, dropped(lapped slot) %llu, torn %llu\n", (unsigned long long)seen,
                (unsigned long long)h.written, (unsigned long long)h.dropped, (unsigned long long)h.torn);
        n = lkl_vec_trace_read(0, ev, 8, &next, &lost, &h);                                       /* after quiescence the newest 8 are all there, in order */
        CHECK_EQ(n, 8); CHECK_EQ(next, h.written + 1);
        for (unsigned i = 0; i < n; i++) CHECK_EQ(ev[i].seq, h.written - 7 + i);
    }
    CHECK(lkl_vec_trace_stop() == ring);
    g_ext[E_SYS].mutate = NULL;
}

static void t_ia32_trace(void)
{
    static struct lkl_trace_event ring[8];
    struct lkl_trace_event ev[8];
    lkl_u64 next, lost;

    reset_world(); setup_frame();
    g_kt.ia32_process = 1; g_tf.tf_cs = 0x87;
    lkl_vec_trace_start(ring, 8);
    g_ext[E_SYS].mutate = m_trace_rax;
    g_tf.tf_rax = 20; g_trace_rax = 4242; g_trace_orig_rax = 0;
    lkl_fetch_syscall_args(&g_td);
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    g_tf.tf_rax = 0xffffffffu; g_trace_rax = (uint32_t)-38;
    lkl_fetch_syscall_args(&g_td);
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    g_tf.tf_rax = 11; g_trace_rax = 0; g_trace_orig_rax = (uint64_t)-1;
    lkl_fetch_syscall_args(&g_td);
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(lkl_vec_trace_read(0, ev, 8, &next, &lost, NULL), 3);
    CHECK_EQ(ev[0].nr, 20); CHECK_EQ(ev[0].value, 4242);
    CHECK_EQ(ev[0].flags, LKL_TRACE_FLAG_IA32);
    CHECK_EQ(ev[1].nr, 0xffffffffu); CHECK_EQ(ev[1].value, -38);
    CHECK_EQ(ev[1].flags, LKL_TRACE_FLAG_IA32);
    CHECK_EQ(ev[2].nr, 11); CHECK_EQ(ev[2].value, 0);
    CHECK_EQ(ev[2].flags, LKL_TRACE_FLAG_IA32 | LKL_TRACE_FLAG_NORETURN);
    CHECK_EQ(lost, 0);
    CHECK(lkl_vec_trace_stop() == ring);
    g_trace_orig_rax = 0;
}


/* ---- segment ABI (docs/KERNEL_LKL_SEGMENT_ABI.md 6.1): cs/ss/fs/gs through the register image, compat-mode syscalls ----------------------------- */
static void m_seg_fs_gs_ss(struct lkl_vec_regs *r) { r->fs = 0x8f; r->gs = 0; r->cs = 0x87; r->ss = 0x97; r->rax = 5; }

static void t_segments(void)
{
    struct lkl_vec_regs r, n;
    struct lkl_vec_stats a, b;

    /* native -> Linux image: the standard selector and the null selector are both "base-driven" (0); anything else is shown as is */
    reset_world(); setup_frame();
    g_tf.tf_fs = 0x43; g_tf.tf_gs = 0x4b;                       /* mock UFSSEL / UGSSEL */
    lkl_vec_regs_from_tf(&g_tf, &g_pcb, 1, &r); CHECK_EQ(r.fs, 0); CHECK_EQ(r.gs, 0);
    g_tf.tf_fs = 0; g_tf.tf_gs = 0;
    lkl_vec_regs_from_tf(&g_tf, &g_pcb, 1, &r); CHECK_EQ(r.fs, 0); CHECK_EQ(r.gs, 0);
    g_tf.tf_fs = 0x97; g_tf.tf_gs = 0x8f;
    lkl_vec_regs_from_tf(&g_tf, &g_pcb, 1, &r); CHECK_EQ(r.fs, 0x97); CHECK_EQ(r.gs, 0x8f);
    g_tf.tf_cs = 0x87; g_tf.tf_ss = 0x8f;                       /* compat-mode code: the real selectors are carried */
    lkl_vec_regs_from_tf(&g_tf, &g_pcb, 1, &r); CHECK_EQ(r.cs, 0x87); CHECK_EQ(r.ss, 0x8f);
    CHECK(offsetof(struct lkl_vec_regs, fs) == 23 * 8 && offsetof(struct lkl_vec_regs, gs) == 24 * 8);

    /* Linux image -> native: accepted selectors */
    reset_world(); setup_frame(); lkl_vec_regs_from_tf(&g_tf, &g_pcb, 1, &n);
    lkl_vec_stats_get(&a);
    n.fs = 0; n.gs = 0;
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_fs, 0x43); CHECK_EQ(g_tf.tf_gs, 0x4b);
    n.fs = 0x87; n.gs = 0x1fff * 0 + (511 * 8 + 7);           /* slot 16 / the last allowed slot */
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_fs, 0x87); CHECK_EQ(g_tf.tf_gs, 511 * 8 + 7);
    n.fs = 0; n.gs = 0;
    n.cs = 0x43; n.ss = 0x3b;                                   /* the native 64-bit selectors */
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_cs, 0x43); CHECK_EQ(g_tf.tf_ss, 0x3b);
    n.cs = 0x87; n.ss = 0x8f;                                   /* an LDT code / data selector (compat-mode code) */
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_cs, 0x87); CHECK_EQ(g_tf.tf_ss, 0x8f);
    n.cs = 0x43; n.ss = 0x3b;                                   /* and back to 64-bit mode */
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_cs, 0x43); CHECK_EQ(g_tf.tf_ss, 0x3b);
    /* Task ABI, not CS width: ELF32 keeps a real null FS; ELF64/WoW64 retains its base-driven native selector. */
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 1), 0); CHECK_EQ(g_tf.tf_fs, 0);
    n.cs = 0x87;
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 1), 0); CHECK_EQ(g_tf.tf_fs, 0);
    n.fs = 0x87;
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 1), 0); CHECK_EQ(g_tf.tf_fs, 0x87);
    n.fs = 0;
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_fs, 0x43);
    n.cs = 0x43;
    CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_cs, 0x43);
    lkl_vec_stats_get(&b); CHECK_EQ(b.sel_rejects - a.sel_rejects, 0);

    /* refused: the hardware keeps a valid selector, the refusal is counted, the write-back is NOT an error */
    lkl_vec_stats_get(&a);
    n.cs = 0x33; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_cs, 0x43);          /* Linux's own __USER_CS */
    n.cs = 0x23; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_cs, 0x43);          /* __USER32_CS: a GDT slot, never valid here */
    n.cs = 0x85; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_cs, 0x43);          /* LDT but RPL 1 */
    n.cs = 0x10087; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_cs, 0x43);       /* upper bits */
    n.cs = 512 * 8 + 7; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_cs, 0x43); /* beyond the LDT limit */
    n.cs = 0x100000087ull; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_cs, 0x43);   /* the upper 32 bits count */
    n.cs = 0x43;
    n.ss = 0x2b; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_ss, 0x3b);
    n.ss = 0; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_ss, 0x3b);
    n.ss = 0x10000008full; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_ss, 0x3b);
    n.ss = 0x3b;
    n.fs = 0x23; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_fs, 0x43);          /* a GDT selector: falls back to base-driven */
    n.fs = 0x87 | 0x10000; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_fs, 0x43);
    n.fs = 0x100000087ull; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_fs, 0x43);
    n.fs = 0;
    n.gs = 0x63; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_gs, 0x4b);          /* Linux's TLS GDT slot */
    n.gs = 0x2b; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_gs, 0x4b);
    n.gs = 0x10000008full; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_gs, 0x4b);
    lkl_vec_stats_get(&b); CHECK_EQ(b.sel_rejects - a.sel_rejects, 15);

    /* Compat-mode int80 carries its original i386 register ABI into Linux. */
    reset_world(); setup_frame(); g_tf.tf_rax = 39; g_tf.tf_cs = 0x87; g_tf.tf_rcx = 0x1234; lkl_fetch_syscall_args(&g_td);
    CHECK_EQ(g_tf.tf_rcx, 0x1234);
    lkl_vec_stats_get(&a);
    g_ext[E_SYS].ret = 0;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_ext[E_SYS].calls, 1); CHECK_EQ(g_ext[E_SYS].in.rax, LKL_NR_IA32_TAG | 39);
    CHECK(g_pcb.pcb_flags & 1);
    CHECK_EQ(g_tf.tf_cs, 0x87);
    lkl_vec_stats_get(&b); CHECK_EQ(b.compat_syscalls - a.compat_syscalls, 1);
    g_tf.tf_cs = 0x33; /* native 32-bit code selector takes the same ia32 path */
    g_tf.tf_rax = 39; CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_ext[E_SYS].calls, 2); CHECK_EQ(g_ext[E_SYS].in.rax, LKL_NR_IA32_TAG | 39);
    g_tf.tf_cs = 0x43;                                                                                   /* 64-bit code, including its `int $0x80`: unchanged */
    g_tf.tf_rax = 39; CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_ext[E_SYS].calls, 3);

    /* Linux changes the image during an entry (sigreturn into compat code, a modify_ldt-driven %fs load): it reaches the trapframe */
    reset_world(); setup_frame(); g_tf.tf_rax = 1; lkl_fetch_syscall_args(&g_td);
    g_ext[E_SYS].mutate = m_seg_fs_gs_ss;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_tf.tf_fs, 0x8f); CHECK_EQ(g_tf.tf_gs, 0x4b); CHECK_EQ(g_tf.tf_cs, 0x87); CHECK_EQ(g_tf.tf_ss, 0x97); CHECK_EQ(g_tf.tf_rax, 5);
    g_ext[E_SYS].mutate = NULL;
    /* the LDT size is the tunable the loader read (kabi LDT_MAX): selectors up to that many slots are real, 0 = unknown = 512, clamped to 4..8192 */
    {
        uint32_t saved = lkl_core_kabi.k_LDT_MAX;
        static const struct { uint32_t k; unsigned n; } cases[] = { { 512, 512 }, { 0, 512 }, { 1024, 1024 }, { 8192, 8192 }, { 100000, 8192 }, { 1, 4 }, { 3, 4 }, { 4, 4 }, { 5, 5 } };

        for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
            struct lkl_vec_regs n;

            lkl_core_kabi.k_LDT_MAX = cases[c].k;
            CHECK_EQ(lkl_vec_ldt_entries(), cases[c].n);
            reset_world(); setup_frame(); memset(&n, 0, sizeof(n)); lkl_vec_regs_from_tf(&g_tf, &g_pcb, 0, &n);
            n.fs = (cases[c].n - 1) * 8 + 7; n.gs = 0; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_fs, n.fs);          /* the last real slot */
            n.fs = cases[c].n * 8 + 7;                CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK(g_tf.tf_fs != n.fs);                  /* one past: refused (counted, not an error) */
            n.fs = 0; n.cs = (cases[c].n - 1) * 8 + 7; CHECK_EQ(lkl_vec_regs_to_tf(&g_tf, &g_pcb, &n, 0), 0); CHECK_EQ(g_tf.tf_cs, n.cs);
        }
        lkl_core_kabi.k_LDT_MAX = saved;
    }
}

static void set_futex_internal_error(struct lkl_vec_regs *r) { r->rax = (uint64_t)-512; }
static void set_futex_eagain(struct lkl_vec_regs *r) { r->rax = (uint64_t)-11; }

/* ---- the per-thread wait recorder (vec_wrec.h): the real dispatcher notes every slow-path entry under the thread's record ---------------- */
static unsigned g_wrec_sleep_us;
static void wrec_sleep(struct lkl_vec_regs *r) { (void)r; usleep(g_wrec_sleep_us); }
static void wrec_rax0(struct lkl_vec_regs *r) { r->rax = 0; }
static void wrec_rax1(struct lkl_vec_regs *r) { r->rax = 1; }
static int wrec_find(struct lkl_wrec *out)
{
    for (unsigned s = 0; s < LKL_WREC_SLOTS; s++)
        if (lkl_vec_wrec_read(s, out) && out->tid == 4243)
            return 1;
    return 0;
}
static void t_wrec(void)
{
    struct lkl_wrec w;
    struct lkl_wrec_slow ev[4];
    lkl_u64 next, lost, claims, evicts, slow_n;

    lkl_vec_wrec_clear();
    reset_world(); setup_frame();
    g_kt.linux_tid = 4243; g_kt.linux_tgid = 4242;
    strcpy(g_td.td_name, "hl2_linux");
    /* a short syscall is counted and makes no row */
    g_tf.tf_rax = 39; g_ext[E_SYS].ret = 0;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK(wrec_find(&w));
    CHECK_EQ(w.n, 1); CHECK_EQ(w.tgid, 4242); CHECK(!strcmp(w.comm, "hl2_linux")); CHECK_EQ(w.sys[0].n, 0); CHECK_EQ(w.cur_start, 0);
    /* two futex waits (FUTEX_WAIT_BITSET | PRIVATE, 2 ms each) make a row of the address; a FUTEX_WAKE of 2 ms is a syscall row */
    g_ext[E_SYS].mutate = wrec_sleep; g_wrec_sleep_us = 2000;
    for (int i = 0; i < 2; i++) { g_tf.tf_rax = 202; g_tf.tf_rdi = 0x7f1c00a0; g_tf.tf_rsi = 9 | 128; CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN); }
    g_tf.tf_rax = 202; g_tf.tf_rdi = 0x7f1c00a0; g_tf.tf_rsi = 1 | 128; CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK(wrec_find(&w));
    CHECK_EQ(w.n, 4);
    CHECK_EQ(w.fx[0].key, 0x7f1c00a0); CHECK_EQ(w.fx[0].n, 2); CHECK_EQ(w.fx[0].aux, 9); CHECK(w.fx[0].total >= 2 * LKL_WREC_ROW_TSC); CHECK_EQ(w.fx[1].n, 0);
    CHECK_EQ(w.sys[0].key, 202); CHECK_EQ(w.sys[0].n, 1);
    /* an ioctl: its fd and request */
    g_wrec_sleep_us = 1000;
    g_tf.tf_rax = 16; g_tf.tf_rdi = 14; g_tf.tf_rsi = 0xc0406449u; CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK(wrec_find(&w));
    CHECK_EQ(w.io[0].key, (14ull << 32) | 0xc0406449u); CHECK_EQ(w.io[0].n, 1);
    /* a page fault: counted with its address, no row */
    g_ext[E_SYS].mutate = NULL;
    g_ext[E_PF].mutate = wrec_sleep; g_ext[E_PF].ret = 0; g_wrec_sleep_us = 1000;
    g_tf.tf_addr = 0x7f0012345000; g_tf.tf_err = 0x6;
    CHECK_EQ(lkl_sv_trap(&g_td), 0);
    CHECK(wrec_find(&w));
    CHECK_EQ(w.fault_n, 1); CHECK_EQ(w.fault_addr, 0x7f0012345000ull); CHECK(w.fault_total >= LKL_WREC_ROW_TSC); CHECK_EQ(w.n, 6);
    /* the futex entries by outcome, whatever their length: a wait that finds the word changed, a wake that woke nobody, a wake that woke one, a wait that slept and was woken */
    {
        lkl_u32 e0, w0, w1, s0;

        CHECK(wrec_find(&w)); e0 = w.fxc_n[LKL_WREC_FXC_EAGAIN]; w0 = w.fxc_n[LKL_WREC_FXC_WAKE0]; w1 = w.fxc_n[LKL_WREC_FXC_WAKE1]; s0 = w.fxc_n[LKL_WREC_FXC_WAIT0];
        g_ext[E_PF].mutate = NULL; g_ext[E_SYS].mutate = set_futex_eagain;
        g_tf.tf_rax = 202; g_tf.tf_rdi = 0x7f1c00b0; g_tf.tf_rsi = 9 | 128; CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
        g_ext[E_SYS].mutate = wrec_rax0;
        g_tf.tf_rax = 202; g_tf.tf_rdi = 0x7f1c00b0; g_tf.tf_rsi = 1 | 128; CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
        g_tf.tf_rax = 202; g_tf.tf_rdi = 0x7f1c00b0; g_tf.tf_rsi = 0 | 128; CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
        g_ext[E_SYS].mutate = wrec_rax1;
        g_tf.tf_rax = 202; g_tf.tf_rdi = 0x7f1c00b0; g_tf.tf_rsi = 1 | 128; CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
        CHECK(wrec_find(&w));
        CHECK_EQ(w.fxc_n[LKL_WREC_FXC_EAGAIN], e0 + 1); CHECK_EQ(w.fxc_n[LKL_WREC_FXC_WAKE0], w0 + 1); CHECK_EQ(w.fxc_n[LKL_WREC_FXC_WAIT0], s0 + 1); CHECK_EQ(w.fxc_n[LKL_WREC_FXC_WAKE1], w1 + 1);
        CHECK(w.fxc_t[LKL_WREC_FXC_WAKE1] > 0 || w.fxc_n[LKL_WREC_FXC_WAKE1] > 0);
        g_ext[E_SYS].mutate = NULL;
    }
    /* where the thread ran: each user interval is classed by the CPU this entry finds the thread on against the one the entry before found it on (CPUs 0-7 and 8-15 are the two CCXs), the vCPU
     * is read when an entry ends, and the reschedule flag the last lease release left is counted once */
    {
        static const int cpus[] = { 3, 3, 5, 12, 12 };
        struct lkl_wrec a, b;
        int i;

        g_ext[E_PF].mutate = NULL; g_ext[E_SYS].mutate = NULL;
        g_td.td_oncpu = 3; g_task_vcpu = 0; g_tf.tf_rax = 39; CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);      /* the CPU and vCPU compared against */
        CHECK(wrec_find(&a));
        for (i = 0; i < 5; i++) {
            g_td.td_oncpu = cpus[i];
            g_task_vcpu = i >= 2 ? 2 : 0;
            g_kt.pri_yield = i == 1;                                 /* what ps5_pri.c leaves at the release */
            g_tf.tf_rax = 39; CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
            CHECK_EQ(g_kt.pri_yield, 0);
        }
        CHECK(wrec_find(&b));
        CHECK_EQ(b.ui_n[0] - a.ui_n[0], 3); CHECK_EQ(b.ui_n[1] - a.ui_n[1], 1); CHECK_EQ(b.ui_n[2] - a.ui_n[2], 1);
        CHECK(b.ui_t[0] > a.ui_t[0]); CHECK(b.ui_t[1] > a.ui_t[1]); CHECK(b.ui_t[2] > a.ui_t[2]);
        CHECK_EQ(b.vmig - a.vmig, 1); CHECK_EQ(b.yields - a.yields, 1);
        g_td.td_oncpu = 0; g_task_vcpu = 0;
    }
    /* the native thread's user ticks: the first call takes the baseline, later ones add the ticks since */
    {
        struct lkl_wrec u;

        wrec_zero(&u, sizeof(u));
        wrec_user(&u, 5, 7813000u); CHECK_EQ(u.user_ns, 0);
        u.n = 1; wrec_user(&u, 7, 7813000u); CHECK_EQ(u.user_ns, 2ull * 7813000u);
        wrec_user(&u, 7, 7813000u); CHECK_EQ(u.user_ns, 2ull * 7813000u);
        wrec_user(&u, 3, 0); CHECK_EQ(u.user_ns, 2ull * 7813000u);       /* no tick length: nothing is added */
    }
    /* a stall of 300 ms is an event of the ring, with the call's numbers */
    lkl_vec_wrec_stats(&claims, &evicts, &slow_n);
    CHECK_EQ(slow_n, 0);
    CHECK(wrec_find(&w)); CHECK(w.wait_total >= 2 * LKL_WREC_ROW_TSC); CHECK(w.wait_total < w.total);   /* the two 2 ms futex waits are idle time, however short; the wake and the syscalls are not */
    g_ext[E_SYS].mutate = wrec_sleep; g_wrec_sleep_us = 300000;
    /* a 300 ms epoll_wait is an idle thread: its time is wait_total and it is NOT a stall of the ring */
    g_tf.tf_rax = 232; g_tf.tf_rdi = 5; g_tf.tf_rsi = 6; CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(lkl_vec_wrec_slow_read(0, ev, 4, &next, &lost), 0);
    CHECK(wrec_find(&w)); CHECK(w.wait_total >= LKL_WREC_SLOW_TSC); CHECK(w.total >= w.wait_total);
    /* a 300 ms pread64 is a stall: an event of the ring, with the call's numbers, and not idle time */
    g_tf.tf_rax = 17; g_tf.tf_rdi = 5; g_tf.tf_rsi = 6; CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(lkl_vec_wrec_slow_read(0, ev, 4, &next, &lost), 1);
    CHECK_EQ(next, 1); CHECK_EQ(lost, 0);
    CHECK_EQ(ev[0].tid, 4243); CHECK_EQ(ev[0].nr, 17); CHECK_EQ(ev[0].kind, LKL_WREC_K_SYSCALL); CHECK_EQ(ev[0].a0, 5); CHECK_EQ(ev[0].a1, 6); CHECK(ev[0].dur >= LKL_WREC_SLOW_TSC);
    {
        lkl_u64 idle = w.wait_total;
        CHECK(wrec_find(&w)); CHECK(w.total >= idle + LKL_WREC_SLOW_TSC); CHECK_EQ(w.wait_total, idle);
    }
    /* the ktask goes: its record is free */
    lkl_vec_ktask_unregister(&g_kt);
    CHECK(!wrec_find(&w));
    lkl_vec_wrec_stats(&claims, &evicts, &slow_n);
    CHECK_EQ(claims, 1); CHECK_EQ(evicts, 0);
    g_ext[E_SYS].mutate = NULL; g_ext[E_PF].mutate = NULL;
}

/* A 32-bit game's entries (the i386 table: the arguments stay in ebx, ecx, edx, esi, edi, ebp): the recorder keys on ebx / ecx, not on rdi / rsi, which are the 5th / 4th argument there.  The first
 * console run (pf158) printed hl2_linux's futex waits as a0=0 a1=<the timeout pointer> because it read rdi / rsi. */
static void wrec_ia32(uint64_t nr, uint64_t ebx, uint64_t ecx, unsigned sleep_us)
{
    static const uint8_t i80[] = { 0xcd, 0x80 };
    ksiginfo_t k;

    reset_world(); setup_frame(); umem_clear(); umem_insn(0, 0x401000, i80, sizeof(i80));
    g_kt.linux_tid = 4243; g_kt.linux_tgid = 4242;
    strcpy(g_td.td_name, "hl2_linux");
    g_ext[E_SYS].ret = 0; g_ext[E_SYS].mutate = wrec_sleep; g_wrec_sleep_us = sleep_us;
    g_tf.tf_cs = 0x87; g_tf.tf_err = 0x402; g_tf.tf_rax = nr; g_tf.tf_rbx = ebx; g_tf.tf_rcx = ecx; g_tf.tf_rsi = 0x1111; g_tf.tf_rdi = 0x2222;
    mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_ext[E_SYS].calls, 1);
}
static void t_wrec_ia32(void)
{
    struct lkl_wrec w;
    struct lkl_wrec_slow ev[2];
    lkl_u64 next, lost;

    lkl_vec_wrec_clear();
    /* futex(0xf40c0878, FUTEX_WAIT_BITSET | PRIVATE, ...): a row of the address and op in ebx / ecx, not of rdi (uaddr2) / rsi (the timeout) */
    wrec_ia32(240, 0xf40c0878u, 9 | 128, 2000);
    CHECK(wrec_find(&w));
    CHECK_EQ(w.tgid, 4242);
    CHECK_EQ(w.fx[0].key, 0xf40c0878u); CHECK_EQ(w.fx[0].aux, 9); CHECK_EQ(w.fx[0].n, 1); CHECK_EQ(w.sys[0].n, 0); CHECK_EQ(w.wait_total, w.total);        /* its only entry is a 2 ms wait: idle time */
    /* ioctl(14, 0xc0406449): fd and request */
    wrec_ia32(54, 14, 0xc0406449u, 1000);
    CHECK(wrec_find(&w));
    CHECK_EQ(w.io[0].key, (14ull << 32) | 0xc0406449u); CHECK_EQ(w.io[0].n, 1);
    /* a 300 ms poll is an idle thread: wait_total, no ring event; a 300 ms pread64 is a stall, with ebx / ecx as its a0 / a1 and the tagged number, and not idle time (each wrec_ia32 starts a fresh
     * record: reset_world frees the previous task's) */
    wrec_ia32(168, 0xbbbb, 0xcccc, 300000);
    CHECK(wrec_find(&w));
    CHECK(w.wait_total >= LKL_WREC_SLOW_TSC);
    CHECK_EQ(lkl_vec_wrec_slow_read(0, ev, 2, &next, &lost), 0);
    wrec_ia32(180, 0xbbbb, 0xcccc, 300000);
    CHECK_EQ(lkl_vec_wrec_slow_read(0, ev, 2, &next, &lost), 1);
    CHECK_EQ(ev[0].nr, LKL_WREC_NR_IA32 + 180); CHECK_EQ(ev[0].a0, 0xbbbb); CHECK_EQ(ev[0].a1, 0xcccc); CHECK_EQ(ev[0].tid, 4243);
    CHECK(wrec_find(&w));
    CHECK_EQ(w.wait_total, 0); CHECK(w.total >= LKL_WREC_SLOW_TSC);
    g_ext[E_SYS].mutate = NULL;
    lkl_vec_wrec_clear();
}

static void t_futex_errno_log(void)
{
    reset_world(); setup_frame(); g_ring_n = g_ring_lines = 0;
    g_tf.tf_rax = 202; g_tf.tf_rsi = 0x189;
    g_ext[E_SYS].mutate = set_futex_internal_error;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_tf.tf_rax, (uint64_t)-512);
    CHECK_EQ(g_ring_lines, 1);
    CHECK(strstr(g_ring, "op=9 flags=384 errno=-512 linux=-512 action=0") != NULL);

    /* A front-door failure replaces an otherwise valid Linux result. */
    g_tf.tf_rax = 202; g_ext[E_SYS].mutate = set_futex_eagain; g_ext[E_SYS].ret = -5;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_ring_lines, 2);
    CHECK(strstr(g_ring, "errno=-5 linux=-11 action=-5") != NULL);

    g_tf.tf_rax = 202; g_ext[E_SYS].ret = 0;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_ring_lines, 2); /* EAGAIN is expected. */
    g_tf.tf_rax = 202; g_tf.tf_rsi = 0x81; g_ext[E_SYS].mutate = set_futex_internal_error;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_ring_lines, 2); /* A different opcode has different legal errnos. */
}

static void t_dispatch(void)
{
    struct lkl_vec_stats st;
    reset_world(); setup_frame();
    g_tf.tf_rax = 39;                                       /* getpid */
    CHECK_EQ(lkl_fetch_syscall_args(&g_td), 0);
    g_ext[E_SYS].ret = 0;
    CHECK_EQ(lkl_dispatch(&g_td, g_td.td_sa.args), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_ext[E_SYS].calls, 1);
    CHECK(g_ext[E_SYS].task == (void *)0x1234);
    CHECK_EQ(g_ext[E_SYS].in.orig_rax, 39); CHECK_EQ(g_ext[E_SYS].in.rax, 39);
    CHECK_EQ(g_ext[E_SYS].in.rdi, 0x11); CHECK_EQ(g_ext[E_SYS].in.r10, 0x44);
    CHECK_EQ(g_ext[E_SYS].in.rcx, 0x401000); CHECK_EQ(g_ext[E_SYS].in.r11, 0x246); CHECK_EQ(g_ext[E_SYS].in.rip, 0x401000);
    CHECK_EQ(g_ext[E_SYS].in.rsp, 0x7ffffffde000); CHECK_EQ(g_ext[E_SYS].in.fs_base, 0x7f0000001000);
    CHECK_EQ(g_entry_calls, 1);                             /* inside a host entry frame */
    CHECK_EQ(g_cos_calls, 1);                               /* on the task's LKL stack */
    CHECK(g_cos_top == (void *)(g_kt.stack_base + g_kt.stack_size));
    CHECK_EQ(g_stack_set_calls, 1); CHECK_EQ(g_stack_set_base, g_kt.stack_base); CHECK(g_stack_cleared >= 1);
    CHECK(g_pcb.pcb_flags & 1);
    CHECK_EQ(g_exit1_calls, 0);

    /* Linux result is written back: rax, and r8-r10 preserved (that is what FULL_IRET is for) */
    g_ext[E_SYS].mutate = NULL;
    reset_world(); setup_frame(); g_tf.tf_rax = 1; lkl_fetch_syscall_args(&g_td);
    static void (*mut)(struct lkl_vec_regs *) = NULL; (void)mut;
    {
        void mutate(struct lkl_vec_regs *r) { r->rax = 0x7777; r->r8 = 0x88; r->r9 = 0x99; r->r10 = 0xaa; r->rip += 2; }
        g_ext[E_SYS].mutate = mutate;
    }
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_tf.tf_rax, 0x7777); CHECK_EQ(g_tf.tf_r8, 0x88); CHECK_EQ(g_tf.tf_r9, 0x99); CHECK_EQ(g_tf.tf_r10, 0xaa);
    CHECK_EQ(g_tf.tf_rip, 0x401002);

    /* negative result: errno in rax, resume */
    reset_world(); setup_frame(); g_tf.tf_rax = 1; lkl_fetch_syscall_args(&g_td);
    g_ext[E_SYS].ret = -14;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_tf.tf_rax, (uint64_t)-14);
    lkl_vec_stats_get(&st); CHECK(st.ext_errors >= 1);

    /* lifecycle: hook installed */
    reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td);
    lkl_vec_set_ops(&g_ops); g_ext[E_SYS].ret = 4;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_ops_calls, 1); CHECK_EQ(g_ops_action, 4); CHECK_EQ(g_tf.tf_rax, 0x777);   /* hook may edit regs; written back */
    g_ops_ret = LKL_VEC_NORETURN; g_tf.tf_rax = 0x5; g_ext[E_SYS].ret = 1;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_ops_calls, 2); CHECK_EQ(g_ops_action, 1); CHECK_EQ(g_tf.tf_rax, 0x5);      /* NORETURN: no write-back */

    /* a lifecycle hook that slept on the lease and lent the thread a priority (kt->pri_slept): the frame runs AFTER the main entry's LEAVE, so the lend must end right after the frame, whatever the hook returns */
    for (int lcr = 0; lcr <= LKL_VEC_DONE; lcr++) {
        reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td); lkl_vec_set_ops(&g_ops); g_ext[E_SYS].ret = 4; g_ops_ret = lcr;
        g_pri_ktp = &g_kt; g_pri_calls = g_pri_entry = g_pri_leave = g_pri_leak = 0; g_pri_lend = 0; lkl_host_pri_hook = pri_hook_fn; g_ops_flag = 1;
        (void)lkl_dispatch(&g_td, NULL);
        CHECK_EQ(g_pri_leave, 1); CHECK_EQ(g_kt.pri_slept, 0);
        g_ops_flag = 0; lkl_host_pri_hook = NULL; g_pri_lend = 1;
    }
    g_ops_ret = 0;

    /* lifecycle without a hook: EXIT leaves the thread, others fail with -ENOSYS */
    reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td);
    g_ext[E_SYS].ret = 1;
    lkl_dispatch(&g_td, NULL);
    CHECK_EQ(g_exit1_calls, 1); CHECK_EQ(g_exit1.rval, 0); CHECK_EQ(g_exit1.sig, 0); CHECK(g_exit1.td == &g_td);
    reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 3;
    lkl_dispatch(&g_td, NULL);
    CHECK_EQ(g_exit1_calls, 0); CHECK_EQ(g_tf.tf_rax, (uint64_t)-38);
    reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 6;     /* Out-of-range lifecycle action. */
    lkl_vec_set_ops(&g_ops);
    lkl_dispatch(&g_td, NULL);
    CHECK_EQ(g_ops_calls, 0); CHECK_EQ(g_tf.tf_rax, (uint64_t)-38);

    /* DEAD during the call (unwound entry): exit1(SIGKILL), registers untouched */
    reset_world(); setup_frame(); g_tf.tf_rax = 7; lkl_fetch_syscall_args(&g_td); g_entry_result = LKL_HOST_ENTRY_DEAD;
    lkl_dispatch(&g_td, NULL);
    CHECK_EQ(g_exit1_calls, 1); CHECK_EQ(g_exit1.sig, 9); CHECK_EQ(g_ext[E_SYS].calls, 0); CHECK_EQ(g_tf.tf_rax, 7);
    CHECK(g_stack_cleared >= 1);                            /* the stack override is cleared after an unwind */
    /* core already DEAD at entry: Linux is never entered */
    reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td); g_dead = 1;
    lkl_dispatch(&g_td, NULL);
    CHECK_EQ(g_exit1_calls, 1); CHECK_EQ(g_exit1.sig, 9); CHECK_EQ(g_entry_calls, 0);
    /* unwound by the thread_exit host op = lifecycle EXIT */
    reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td); g_entry_result = LKL_HOST_ENTRY_EXIT;
    lkl_dispatch(&g_td, NULL);
    CHECK_EQ(g_exit1_calls, 1); CHECK_EQ(g_exit1.sig, 0);

    /* no / unusable ktask: -ENOSYS, no Linux entry */
    reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td); g_td.td_emuldata = NULL;
    lkl_dispatch(&g_td, NULL);
    CHECK_EQ(g_tf.tf_rax, (uint64_t)-38); CHECK_EQ(g_entry_calls, 0);
    reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td); g_kt.stack_base = 0;
    lkl_dispatch(&g_td, NULL); CHECK_EQ(g_tf.tf_rax, (uint64_t)-38); CHECK_EQ(g_entry_calls, 0);
    lkl_vec_stats_get(&st); CHECK(st.no_task >= 2); CHECK(st.syscalls >= 8);
}

static int hook_vfork(void *td, struct lkl_ktask *kt, long action, struct lkl_vec_regs *regs)
{ if (action != 4) return LKL_VEC_RESUME; return lkl_vec_vfork_wait(td, kt, regs) ? LKL_VEC_NORETURN : LKL_VEC_DONE; }
static const struct lkl_vec_ops g_vfork_ops = { hook_vfork, NULL, NULL, NULL, NULL };


struct lkl_ktask *vec_ktask_of(void *td);                /* vec_dispatch.c (hidden visibility, same test binary) */
int vec_tid_running(const struct lkl_ktask *kt, lkl_u32 tid);
/* td_emuldata is not proof of an endpoint (struct thread is recycled without clearing it): garbage, unregistered, or a ktask of
 * another thread must be rejected without ever being dereferenced (0x10 would fault). */
/* the endpoint registry holds thousands of tasks (a guest with 4000 threads): every one registers, is found by its td, and unregisters */
static void t_ktask_capacity(void)
{
    enum { N = 10000 };
    static struct lkl_ktask kts[N];
    static struct thread tds[N];
    int failed = 0, found = 0;

    reset_world();
    for (int i = 0; i < N; i++) {
        kts[i].handle = (void *)(uintptr_t)(0x1000 + i); kts[i].stack_base = 0x1000; kts[i].stack_size = 8192;
        tds[i].td_tid = 80000 + i;
        if (lkl_vec_ktask_register(&kts[i]) != 0)
            failed++;
        lkl_vec_ktask_set_native(&kts[i], &tds[i], &g_proc);
        tds[i].td_emuldata = &kts[i];
    }
    CHECK_EQ(failed, 0);
    for (int i = 0; i < N; i++)
        found += vec_ktask_of(&tds[i]) == &kts[i];
    CHECK_EQ(found, N);
    for (int i = 0; i < N; i += 2)
        lkl_vec_ktask_unregister(&kts[i]);
    found = 0;
    for (int i = 0; i < N; i++)
        found += vec_ktask_of(&tds[i]) == &kts[i];
    CHECK_EQ(found, N / 2);                                  /* the even ones are gone, the odd ones are still found through the tombstones */
    for (int i = 0; i < N; i += 2)                           /* the freed slots are reused */
        CHECK_EQ(lkl_vec_ktask_register(&kts[i]), 0);
    for (int i = 0; i < N; i++)
        lkl_vec_ktask_unregister(&kts[i]);
    for (int i = 0; i < N; i++)
        CHECK(vec_ktask_of(&tds[i]) == NULL);
    reset_world();
}

/* the probe window is exactly 128 slots: 128 keys with the same hash all register, the 129th is refused (and an unregistered/foreign pointer is never "found") */
static void t_ktask_probes(void)
{
    static struct lkl_ktask *keys[130];
    unsigned long long v = 0x10000;
    unsigned n = 0, target = 0x1234;
    int ok = 0, refused = 0;
    /* The capacity test's reset_world() leaves g_kt registered. Its ASLR-dependent hash may occupy one of these 128 slots; isolate the registry before asserting the exact probe budget, then restore the fixture. */
    lkl_vec_ktask_unregister(&g_kt);
    CHECK(vec_ktask_of(&g_td) == NULL);

    while (n < 129) {
        unsigned h = (unsigned)((((v >> 4) * 0x9E3779B97F4A7C15ull) >> 50) & 16383u);       /* the registry's hash for 16384 slots */

        if (h == target)
            keys[n++] = (struct lkl_ktask *)(uintptr_t)v;
        v += 16;
    }
    for (unsigned i = 0; i < 129; i++) {
        if (lkl_vec_ktask_register(keys[i]) == 0) ok++; else refused++;
    }
    CHECK_EQ(ok, 128); CHECK_EQ(refused, 1);
    for (unsigned i = 0; i < 129; i++)
        lkl_vec_ktask_unregister(keys[i]);
    reset_world();
}

/* Is a Linux thread on a host CPU: by its tid, within the caller's process only; a thread that is gone or was displaced by one of the same hash is not known */
static void t_tid_running(void)
{
    static struct lkl_ktask a, b, c;
    static struct thread ta, tb, tc;
    struct { struct lkl_ktask *kt; struct thread *td; int tgid, tid; } t[] = { { &a, &ta, 500, 501 }, { &b, &tb, 500, 502 }, { &c, &tc, 600, 501 + 4096 } };

    for (unsigned i = 0; i < 3; i++) {
        t[i].kt->linux_tgid = t[i].tgid; t[i].kt->linux_tid = t[i].tid;
        t[i].td->td_tid = 90000 + i; t[i].td->td_state = 4;
        CHECK_EQ(lkl_vec_ktask_register(t[i].kt), 0);
        if (i < 2)
            lkl_vec_ktask_set_native(t[i].kt, t[i].td, &g_proc);
    }
    CHECK_EQ(vec_tid_running(&a, 502), 1);
    tb.td_state = 3;                                        /* in line for a CPU */
    CHECK_EQ(vec_tid_running(&a, 502), 0);
    tb.td_state = 1;                                        /* asleep */
    CHECK_EQ(vec_tid_running(&a, 502), 0);
    CHECK_EQ(vec_tid_running(&a, 503), -1);
    CHECK_EQ(vec_tid_running(&c, 502), -1);                 /* a thread of another process */
    CHECK_EQ(vec_tid_running(&b, 501), 1);
    lkl_vec_ktask_set_native(&c, &tc, &g_proc);             /* takes the place of 501 */
    CHECK_EQ(vec_tid_running(&b, 501), -1);
    CHECK_EQ(vec_tid_running(&c, 501 + 4096), 1);
    lkl_vec_ktask_unregister(&a);                           /* not its place any more: the later thread keeps it */
    CHECK_EQ(vec_tid_running(&c, 501 + 4096), 1);
    lkl_vec_ktask_unregister(&c);
    CHECK_EQ(vec_tid_running(&c, 501 + 4096), -1);
    lkl_vec_ktask_unregister(&b);
    CHECK_EQ(vec_tid_running(&a, 502), -1);
}

static void t_stale_emuldata(void)
{
    struct thread other;
    struct lkl_ktask foreign;

    reset_world(); setup_frame();
    g_td.td_emuldata = (void *)0x10;                        /* garbage */
    CHECK_EQ(lkl_vec_sleep_priority(), 0);
    lkl_vec_sleep_interrupted();                            /* must not crash */
    CHECK(vec_ktask_of(&g_td) == NULL);
    g_td.td_emuldata = &g_kt;                               /* registered, belongs to this thread: trusted */
    CHECK(vec_ktask_of(&g_td) == &g_kt);
    /* A foreign curthread reuses the same native address and inherits
     * the slot while the old ktask is still registered. */
    g_td.td_tid++;
    g_kt.in_entry = 1;
    g_kt.pri_slept = 1;
    CHECK(vec_ktask_of(&g_td) == NULL);
    CHECK_EQ(lkl_vec_sleep_priority(), 0);
    g_pri_calls = 0;
    lkl_host_pri_hook = pri_hook_fn;
    lkl_vec_pri_end(&g_kt);
    CHECK_EQ(g_pri_calls, 0);
    CHECK_EQ(g_kt.pri_slept, 1);
    lkl_host_pri_hook = NULL;
    g_td.td_tid--;
    lkl_vec_ktask_unregister(&g_kt);                        /* the endpoint was freed: the pointer in the recycled thread is stale */
    CHECK(vec_ktask_of(&g_td) == NULL);
    CHECK_EQ(lkl_vec_sleep_priority(), 0);
    CHECK_EQ(lkl_vec_ktask_register(&g_kt), 0); CHECK_EQ(lkl_vec_ktask_register(&g_kt), -1);   /* duplicate refused */
    lkl_vec_ktask_set_native(&g_kt, &g_td, &g_proc);
    memset(&foreign, 0, sizeof(foreign)); memset(&other, 0, sizeof(other));
    other.td_tid = g_td.td_tid;
    CHECK_EQ(lkl_vec_ktask_register(&foreign), 0);
    lkl_vec_ktask_set_native(&foreign, &other, &g_proc);
    CHECK(vec_ktask_of(&g_td) == &g_kt);
    g_td.td_emuldata = &foreign;                            /* registered but for a different thread (address reuse): rejected */
    CHECK(vec_ktask_of(&g_td) == NULL);
    lkl_vec_ktask_unregister(&foreign);
    g_td.td_emuldata = &g_kt;
}

static void t_vfork(void)
{
    /* FORK_CHILD(vfork): the hook runs vfork_wait + resume on the LKL stack; registers written by the helper only */
    reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td);
    lkl_vec_set_ops(&g_vfork_ops); g_ext[E_SYS].ret = 4; g_ext[E_SYS].mutate = set_pid77; g_vfork_ret = 0; g_vfork_calls = 0;
    int cos0 = g_cos_calls;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_vfork_calls, 1); CHECK_EQ(g_ext[E_RESUME].calls, 1); CHECK_EQ(g_ext[E_RESUME].in.rax, 77);
    CHECK_EQ(g_tf.tf_rax, 77);                              /* the child's pid from the syscall result, passed through the wait */
    CHECK_EQ(g_cos_calls, cos0 + 2);                        /* syscall entry + the vfork wait both ran on the LKL stack */
    CHECK(g_pcb.pcb_flags & 1); CHECK_EQ(g_exit1_calls, 0);
    /* a failing wait (-EINTR: fatal signal) still resumes with the child's pid: the parent dies at exit-to-user */
    reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td); lkl_vec_set_ops(&g_vfork_ops);
    g_ext[E_SYS].ret = 4; g_ext[E_SYS].mutate = set_pid77; g_vfork_ret = -4;
    lkl_dispatch(&g_td, NULL); CHECK_EQ(g_tf.tf_rax, 77u); CHECK_EQ(g_ext[E_RESUME].calls, 1);
    /* the resume after the wait found a fatal signal: the thread leaves (default policy without lifecycle hook for EXIT) */
    reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td); lkl_vec_set_ops(&g_vfork_ops);
    g_ext[E_SYS].ret = 4; g_ext[E_SYS].mutate = NULL; g_vfork_ret = 0; g_ext[E_RESUME].ret = 1;
    g_exit1_calls = 0; lkl_dispatch(&g_td, NULL);
    CHECK_EQ(g_vfork_calls, 3);
    CHECK_EQ(g_exit1_calls, 0);                             /* action 1 handled by the test hook as RESUME */
    /* default policy (no hook) for an EXIT found by the nested resume */
    lkl_vec_set_ops(NULL);
    {
        struct lkl_vec_regs z; memset(&z, 0, sizeof(z)); g_ext[E_RESUME].ret = 1; g_exit1_calls = 0;
        CHECK_EQ(lkl_vec_vfork_wait(&g_td, &g_kt, &z), 1); CHECK_EQ(g_exit1_calls, 1);
    }
}

static void t_trap(void)
{
    reset_world(); setup_frame();
    g_tf.tf_addr = 0x7f0012345000; g_tf.tf_err = 0x6;       /* user write fault, not present */
    g_tf.tf_rax = 0x1; g_ext[E_PF].ret = 0;
    CHECK_EQ(lkl_sv_trap(&g_td), 0);
    CHECK_EQ(g_ext[E_PF].calls, 1); CHECK_EQ(g_ext[E_PF].address, 0x7f0012345000); CHECK_EQ(g_ext[E_PF].err, 6);
    CHECK_EQ(g_ext[E_PF].in.orig_rax, (uint64_t)-1);
    CHECK_EQ(g_ext[E_PF].in.rip, 0x401000);
    CHECK_EQ(g_ext[E_PF].in.rcx, 0x44); CHECK_EQ(g_ext[E_PF].in.r11, 0xdead);   /* a trap frame has real rcx/r11: no syscall remap */
    CHECK(g_pcb.pcb_flags & 1); CHECK_EQ(g_cos_calls, 1);
    /* Linux selected SIGSEGV: the handler image in regs is installed, still 0 */
    {
        void mutate(struct lkl_vec_regs *r) { r->rip = 0x403000; r->rsp -= 0x300; r->rdi = 11; }
        g_ext[E_PF].mutate = mutate;
    }
    CHECK_EQ(lkl_sv_trap(&g_td), 0); CHECK_EQ(g_tf.tf_rip, 0x403000); CHECK_EQ(g_tf.tf_rdi, 11);
    /* lifecycle EXIT from a fault (fatal SIGSEGV): thread leaves, still returns 0 */
    g_ext[E_PF].mutate = NULL; g_ext[E_PF].ret = 1; g_exit1_calls = 0;
    CHECK_EQ(lkl_sv_trap(&g_td), 0); CHECK_EQ(g_exit1_calls, 1);
    /* no ktask: not handled, native path runs */
    g_td.td_emuldata = NULL; g_ext[E_PF].calls = 0;
    CHECK_EQ(lkl_sv_trap(&g_td), 1); CHECK_EQ(g_ext[E_PF].calls, 0);
}

/* A fault Linux cannot answer (the mm has no native projection after a failed exec: -ENODEV) must END the task, not resume at the same rip: the slot2 snap hook
 * refaulted 186k times/s for ever (vec_page_faults ~= vec_ext_errors).  First: Linux SIGKILL queued + resume (Linux ends in EXIT); if the thread is
 * already killed and still cannot make progress: the FreeBSD process ends (exit1 SIGKILL).  A negative SYSCALL result stays an errno in rax. */
/* The priority policy hook (lkl_host_pri_hook): called once per entry that runs Linux, with the entry's td and the ENTRY role, before the frame; never when the core is DEAD, never when unset. */
static void t_pri_hook(void)
{
    reset_world(); setup_frame(); g_pri_calls = g_pri_entry = g_pri_leave = 0; g_pri_lend = 1; lkl_host_pri_hook = pri_hook_fn;
    g_ext[E_SYS].mutate = NULL; g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_pri_calls, 2); CHECK_EQ(g_pri_entry, 1); CHECK_EQ(g_pri_leave, 1); CHECK_EQ(g_pri_role, LKL_PRI_ROLE_LEAVE); CHECK(g_pri_td == (void *)&g_td);   /* ENTRY lent: LEAVE follows the frame */
    reset_world(); setup_frame(); g_pri_calls = g_pri_entry = g_pri_leave = 0; g_tf.tf_addr = 0x123340; g_tf.tf_err = 0x4; g_ext[E_PF].ret = 0; g_ext[E_PF].mutate = NULL;
    CHECK_EQ(lkl_sv_trap(&g_td), 0);
    CHECK_EQ(g_pri_entry, 1); CHECK_EQ(g_pri_leave, 1);
    /* a lifecycle EXIT out of the frame still ends the lend */
    reset_world(); setup_frame(); g_pri_calls = g_pri_entry = g_pri_leave = 0; g_tf.tf_addr = 0x123340; g_tf.tf_err = 0x4; g_ext[E_PF].ret = 1; g_exit1_calls = 0;
    CHECK_EQ(lkl_sv_trap(&g_td), 0);
    CHECK_EQ(g_exit1_calls, 1); CHECK_EQ(g_pri_entry, 1); CHECK_EQ(g_pri_leave, 1);
    /* ENTRY declines (already better / refused / borrowed): no LEAVE */
    reset_world(); setup_frame(); g_pri_calls = g_pri_entry = g_pri_leave = 0; g_pri_lend = 0; g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_pri_entry, 1); CHECK_EQ(g_pri_leave, 0);
    g_pri_lend = 1;
    reset_world(); setup_frame(); g_pri_calls = 0; g_dead = 1; g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0;
    (void)lkl_dispatch(&g_td, NULL);
    CHECK_EQ(g_pri_calls, 0);
    /* a thread that lent ITSELF before a lease sleep during this entry (kt->pri_slept, set by the policy inside the frame) gets LEAVE although ENTRY declined; one that is still flagged at the next entry gets LEAK first */
    g_pri_ktp = &g_kt; g_pri_lend = 0;
    reset_world(); setup_frame(); g_pri_calls = g_pri_entry = g_pri_leave = g_pri_leak = 0; g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0; g_kt.pri_slept = 1;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_pri_leak, 1); CHECK(g_pri_seq_ok); CHECK_EQ(g_pri_entry, 1); CHECK_EQ(g_pri_leave, 0); CHECK_EQ(g_kt.pri_slept, 0);       /* flagged before the entry: ended at the START of it */
    reset_world(); setup_frame(); g_pri_calls = g_pri_entry = g_pri_leave = g_pri_leak = 0; g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0; g_kt.pri_slept = 0; g_pri_flag_in_entry = 1;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_pri_leak, 0); CHECK_EQ(g_pri_entry, 1); CHECK_EQ(g_pri_leave, 1); CHECK_EQ(g_kt.pri_slept, 0);       /* flagged inside the frame although ENTRY declined: LEAVE follows it */
    g_pri_flag_in_entry = 0;
    /* a frame that flags it: the same entry ends it on the way out, DEAD / EXIT unwinds included */
    reset_world(); setup_frame(); g_pri_calls = g_pri_entry = g_pri_leave = g_pri_leak = 0; g_tf.tf_addr = 0x123340; g_tf.tf_err = 0x4; g_ext[E_PF].ret = 1; g_exit1_calls = 0; g_pri_ktp = &g_kt;
    g_kt.pri_slept = 0; g_pri_flag_in_entry = 1;
    CHECK_EQ(lkl_sv_trap(&g_td), 0);
    CHECK_EQ(g_exit1_calls, 1); CHECK_EQ(g_pri_leave, 1); CHECK_EQ(g_pri_leak, 0); CHECK_EQ(g_kt.pri_slept, 0);
    g_pri_flag_in_entry = 0;
    g_pri_lend = 1;
    g_dead = 0; lkl_host_pri_hook = NULL;
    reset_world(); setup_frame(); g_pri_calls = 0; g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td); g_ext[E_SYS].ret = 0;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_pri_calls, 0);
    g_pri_lend = 1;
}

static void t_unresumable_fault(void)
{
    struct lkl_vec_stats st0, st1;

    /* page fault, -ENODEV: kill queued, resume asked of Linux, the EXIT it reports ends the thread; user mode is never re-entered at this rip */
    reset_world(); setup_frame(); memset(&g_qs, 0, sizeof(g_qs));
    g_tf.tf_addr = 0x123340; g_tf.tf_err = 0x4; g_ext[E_PF].ret = -19; g_ext[E_RESUME].ret = 1;
    lkl_vec_stats_get(&st0);
    CHECK_EQ(lkl_sv_trap(&g_td), 0);
    CHECK_EQ(g_ext[E_PF].calls, 1);
    CHECK_EQ(g_qs.calls, 1); CHECK_EQ(g_qs.si.signo, 9); CHECK(g_qs.task == (void *)0x1234);
    CHECK_EQ(g_ext[E_RESUME].calls, 1); CHECK_EQ(g_kt.killed, 1); CHECK_EQ(g_exit1_calls, 1); CHECK_EQ(g_exit1.sig, 0);   /* EXIT lifecycle, default policy */
    lkl_vec_stats_get(&st1); CHECK(st1.ext_errors == st0.ext_errors + 1);
    CHECK(strstr(g_ring, "core: vec unresumable fault tgid=") != NULL && strstr(g_ring, " addr=0x123340 pf err=4 action=-19\n") != NULL);   /* the ring line names it */
    /* Linux's resume found nothing to run (still no EXIT): the task returns to user mode ONCE (the same state as a tail kill); the next fault, with the task
     * already killed, ends the FreeBSD process instead of looping */
    reset_world(); setup_frame(); memset(&g_qs, 0, sizeof(g_qs));
    g_tf.tf_addr = 0x123340; g_tf.tf_err = 0x4; g_ext[E_PF].ret = -19; g_ext[E_RESUME].ret = 0;
    CHECK_EQ(lkl_sv_trap(&g_td), 0);
    CHECK_EQ(g_qs.calls, 1); CHECK_EQ(g_kt.killed, 1); CHECK_EQ(g_exit1_calls, 0);
    CHECK_EQ(lkl_sv_trap(&g_td), 0);                                  /* the refault */
    CHECK_EQ(g_qs.calls, 1); CHECK_EQ(g_exit1_calls, 1); CHECK_EQ(g_exit1.sig, 9);
    /* the loop is gone: however many times the same fault repeats, the second one onwards never resumes the image (exit1 each time: the thread is leaving) */
    for (int i = 0; i < 1000; i++) {
        g_exit1_calls = 0;
        (void)lkl_sv_trap(&g_td);
        CHECK_EQ(g_exit1_calls, 1);
    }
    /* the core goes DEAD while Linux answers the fault (the quiesced lease refuses the entry: -1): the thread leaves like a DEAD unwind; no SIGKILL into stopped Linux,
     * no resume, no unresumable line in the ring */
    {
        void go_dead(struct lkl_vec_regs *r) { (void)r; g_dead = 1; }
        reset_world(); setup_frame(); memset(&g_qs, 0, sizeof(g_qs)); g_ring_n = 0; g_ring[0] = 0;
        g_tf.tf_addr = 0x123340; g_tf.tf_err = 0x4; g_ext[E_PF].ret = -1; g_ext[E_PF].mutate = go_dead; g_ext[E_RESUME].ret = 0;
        lkl_vec_stats_get(&st0);
        CHECK_EQ(lkl_sv_trap(&g_td), 0);
        CHECK_EQ(g_qs.calls, 0); CHECK_EQ(g_ext[E_RESUME].calls, 0); CHECK_EQ(g_exit1_calls, 1); CHECK_EQ(g_exit1.sig, 9);
        lkl_vec_stats_get(&st1); CHECK(st1.dead_exits == st0.dead_exits + 1); CHECK(st1.ext_errors == st0.ext_errors);
        CHECK(strstr(g_ring, "unresumable") == NULL);
        g_ext[E_PF].mutate = NULL; g_dead = 0;
    }
    /* a negative SYSCALL result is still just an errno for user mode */
    reset_world(); setup_frame(); g_tf.tf_rax = 1; lkl_fetch_syscall_args(&g_td); memset(&g_qs, 0, sizeof(g_qs));
    g_ext[E_SYS].ret = -19;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    CHECK_EQ(g_tf.tf_rax, (uint64_t)-19); CHECK_EQ(g_qs.calls, 0); CHECK_EQ(g_exit1_calls, 0);
}

static void mk_ksi(ksiginfo_t *k, int sig, int code, int trapno, uint64_t addr)
{
    memset(k, 0, sizeof(*k)); k->ksi_signo = sig; k->ksi_code = code; k->ksi_trapno = trapno; k->ksi_addr = (void *)(uintptr_t)addr;
}

static void t_sendsig(void)
{
    ksiginfo_t k;
    reset_world(); setup_frame();
    /* exception: #GP -> SIGSEGV(SEGV_MAPERR?) as FreeBSD reports: signo 11 code 1 trapno T_PROTFLT 9 */
    mk_ksi(&k, 11, 1, 9, 0); g_tf.tf_err = 0x13;
    lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_ext[E_FAULT].calls, 1); CHECK_EQ(g_ext[E_FAULT].signal, 11); CHECK_EQ(g_ext[E_FAULT].code, 0x80);
    CHECK_EQ(g_ext[E_FAULT].trap, 13); CHECK_EQ(g_ext[E_FAULT].err, 0x13); CHECK_EQ(g_ext[E_FAULT].address, 0);
    CHECK_EQ(g_ext[E_FAULT].in.orig_rax, (uint64_t)-1);
    CHECK(strcmp(g_lockevents, "spPS") == 0);               /* drop ps_mtx, then proc; retake proc, then ps_mtx */
    CHECK_EQ(g_exit1_calls, 0);

    /* what FreeBSD really sends for #GP in user mode (P2): SIGBUS/BUS_OBJERR with an address: Linux gets SIGSEGV, SI_KERNEL, address 0 */
    reset_world(); setup_frame(); mk_ksi(&k, 10, 3, 9, 0x401000); g_tf.tf_err = 0x60; lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_ext[E_FAULT].signal, 11); CHECK_EQ(g_ext[E_FAULT].code, 0x80); CHECK_EQ(g_ext[E_FAULT].trap, 13); CHECK_EQ(g_ext[E_FAULT].err, 0x60); CHECK_EQ(g_ext[E_FAULT].address, 0);
    /* the same signal from another trap keeps the ordinary translation (alignment check #AC: SIGBUS) */
    reset_world(); setup_frame(); mk_ksi(&k, 10, 3, 14, 0x7f00beef); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_ext[E_FAULT].signal, 7); CHECK_EQ(g_ext[E_FAULT].trap, 17); CHECK_EQ(g_ext[E_FAULT].address, 0x7f00beef);
    /* SIGBUS/alignment, FPE code swap, SIGSYS never hardware */
    reset_world(); setup_frame(); mk_ksi(&k, 10, 1, 14, 0x7f00dead); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_ext[E_FAULT].signal, 7); CHECK_EQ(g_ext[E_FAULT].trap, 17); CHECK_EQ(g_ext[E_FAULT].address, 0x7f00dead);
    reset_world(); setup_frame(); mk_ksi(&k, 8, 2, 18, 0x401234); lkl_sv_sendsig(NULL, &k, NULL);   /* FPE_INTDIV (2 on FreeBSD) at T_DIVIDE */
    CHECK_EQ(g_ext[E_FAULT].signal, 8); CHECK_EQ(g_ext[E_FAULT].code, 1); CHECK_EQ(g_ext[E_FAULT].trap, 0);
    reset_world(); setup_frame(); mk_ksi(&k, 4, 5, 1, 0x401000); lkl_sv_sendsig(NULL, &k, NULL);      /* #UD: FreeBSD ILL_PRVOPC (5) */
    CHECK_EQ(g_ext[E_FAULT].signal, 4); CHECK_EQ(g_ext[E_FAULT].trap, 6); CHECK_EQ(g_ext[E_FAULT].code, 2);   /* Linux ILL_ILLOPN */
    reset_world(); setup_frame(); mk_ksi(&k, 5, 1, 3, 0x401001); lkl_sv_sendsig(NULL, &k, NULL);      /* int3 */
    CHECK_EQ(g_ext[E_FAULT].signal, 5); CHECK_EQ(g_ext[E_FAULT].trap, 3);
    CHECK_EQ(g_ext[E_FAULT].code, 0x80); CHECK_EQ(g_ext[E_FAULT].address, 0);                          /* Linux int3: SI_KERNEL, si_addr 0 (gdb's breakpoint test), not FreeBSD's TRAP_BRKPT + rip */
    reset_world(); setup_frame(); mk_ksi(&k, 5, 2, 10, 0x401002); lkl_sv_sendsig(NULL, &k, NULL);     /* #DB single-step: TRAP_TRACE with the rip, unchanged */
    CHECK_EQ(g_ext[E_FAULT].signal, 5); CHECK_EQ(g_ext[E_FAULT].code, 2); CHECK_EQ(g_ext[E_FAULT].address, 0x401002);

    /* page fault arriving through sendsig (PS5 without sv_trap): page-fault entry, not the exception one */
    reset_world(); setup_frame(); g_tf.tf_err = 0x4; mk_ksi(&k, 11, 1, 12, 0x7f0000500000);
    lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_ext[E_PF].calls, 1); CHECK_EQ(g_ext[E_FAULT].calls, 0);
    CHECK_EQ(g_ext[E_PF].address, 0x7f0000500000); CHECK_EQ(g_ext[E_PF].err, 4);
    reset_world(); setup_frame(); mk_ksi(&k, 10, 2, 12, 0x7f0000500000); lkl_sv_sendsig(NULL, &k, NULL);   /* SIGBUS from vm_fault */
    CHECK_EQ(g_ext[E_PF].calls, 1);

    /* kick: resume, no fault translation */
    reset_world(); setup_frame(); mk_ksi(&k, 126, 0, 0, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_ext[E_RESUME].calls, 1); CHECK_EQ(g_ext[E_FAULT].calls, 0); CHECK_EQ(g_ext[E_PF].calls, 0);
    CHECK_EQ(g_ext[E_RESUME].in.orig_rax, (uint64_t)-1);
    {
        void mutate(struct lkl_vec_regs *r) { r->rip = 0x409000; r->rdi = 14; }
        g_ext[E_RESUME].mutate = mutate;
        mk_ksi(&k, 126, 0, 0, 0);
        lkl_sv_sendsig(NULL, &k, NULL);
        CHECK_EQ(g_tf.tf_rip, 0x409000); CHECK_EQ(g_tf.tf_rdi, 14);
    }
    /* kick that makes the task exit: locks stay dropped (exit1 takes the proc lock itself) */
    reset_world(); setup_frame(); g_ext[E_RESUME].ret = 1; mk_ksi(&k, 126, 0, 0, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_exit1_calls, 1); CHECK(strcmp(g_lockevents, "sp") == 0);

    /* FreeBSD-originated signals (SI_USER code 0x10001, or a non-hardware signo): forwarded, never enter Linux */
    reset_world(); setup_frame(); lkl_vec_set_ops(&g_ops); mk_ksi(&k, 15, 0x10001, 0, 0);
    lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_fwd_calls, 1); CHECK_EQ(g_fwd_sig, 15); CHECK_EQ(g_entry_calls, 0); CHECK(strcmp(g_lockevents, "spPS") == 0);
    reset_world(); setup_frame(); lkl_vec_set_ops(&g_ops); mk_ksi(&k, 11, 0x10001, 0, 0); lkl_sv_sendsig(NULL, &k, NULL);   /* kill(SIGSEGV) */
    CHECK_EQ(g_fwd_calls, 1); CHECK_EQ(g_ext[E_FAULT].calls, 0);
    /* no hook: default forwarding maps the number and queues SI_USER to the Linux group */
    reset_world(); memset(&g_qs, 0, sizeof(g_qs)); setup_frame(); mk_ksi(&k, 15, 0x10001, 0, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_fwd_calls, 0); CHECK_EQ(g_entry_calls, 0); CHECK_EQ(g_qs.calls, 1);
    CHECK_EQ(g_qs.si.signo, 15); CHECK_EQ(g_qs.si.code, 0); CHECK(g_qs.task == (void *)0x1234); CHECK(strcmp(g_lockevents, "spPS") == 0);
    reset_world(); memset(&g_qs, 0, sizeof(g_qs)); setup_frame(); mk_ksi(&k, 30, 0x10001, 0, 0); lkl_sv_sendsig(NULL, &k, NULL);   /* FreeBSD SIGUSR1 */
    CHECK_EQ(g_qs.si.signo, 10);
    reset_world(); memset(&g_qs, 0, sizeof(g_qs)); setup_frame(); mk_ksi(&k, 29, 0x10001, 0, 0); lkl_sv_sendsig(NULL, &k, NULL);   /* SIGINFO: no equivalent */
    CHECK_EQ(g_qs.calls, 0);

    /* no ktask: signal consumed, locks untouched (caller still holds them) */
    reset_world(); setup_frame(); g_td.td_emuldata = NULL; mk_ksi(&k, 11, 1, 9, 0); lkl_sv_sendsig(NULL, &k, NULL);
    CHECK_EQ(g_nlock, 0); CHECK_EQ(g_entry_calls, 0);
}

static void t_signal_map(void)
{
    static const int m[][2] = { {1,1},{2,2},{3,3},{4,4},{5,5},{6,6},{7,0},{8,8},{9,9},{10,7},{11,11},{12,31},{13,13},{14,14},{15,15},
        {16,23},{17,19},{18,20},{19,18},{20,17},{21,21},{22,22},{23,29},{24,24},{25,25},{26,26},{27,27},{28,28},{29,0},{30,10},{31,12},
        {0,0},{32,0},{-1,0} };
    for (unsigned i = 0; i < sizeof(m) / sizeof(m[0]); i++)
        CHECK_EQ(lkl_vec_signal_forward_map(m[i][0]), m[i][1]);
    struct lkl_ktask *none = NULL;
    g_qs.calls = 0; g_qs.ret = -3;
    reset_world(); g_qs.ret = -3; g_qs.calls = 0;
    CHECK_EQ(lkl_vec_forward_default(&g_td, &g_kt, 15, 0x10001), -3);       /* Linux errno passes through */
    CHECK_EQ(lkl_vec_forward_default(&g_td, none, 15, 0), 0);
}

static int g_kill_calls; static struct lkl_ktask *g_kill_kt;
static void hook_kill(struct lkl_ktask *kt) { g_kill_calls++; g_kill_kt = kt; }
static const struct lkl_vec_ops g_ops_kill = { NULL, NULL, hook_kill, NULL, NULL };
static void kill_pending(void) { g_td.td_siglist[0] |= 1u << 8; }
static void (*g_inject)(void);
static void inject_mutate(struct lkl_vec_regs *r) { (void)r; if (g_inject) g_inject(); }
static void inj_kick(void) { CHECK_EQ(lkl_vec_kick_defer(&g_kt), 0); }
static void inj_kill(void) { kill_pending(); }

static void t_kick(void)
{
    const int KICK = (int)lkl_core_kabi.k_LKL_KICK_SIG;
    reset_world();
    lkl_vec_kick(&g_kt);
    CHECK(g_tdsignal_td == &g_td); CHECK_EQ(g_tdsignal_sig, KICK); g_tdsignal_sig = 0;
    CHECK_EQ(g_tdsig_lockev, 'P');                              /* tdsignal requires PROC_LOCK */
    CHECK(strcmp(g_lockevents, "Pp") == 0);
    lkl_vec_kick(&g_kt);
    CHECK(g_tdsignal_td == &g_td); CHECK_EQ(g_tdsignal_sig, KICK);
    g_tdsignal_sig = 0; lkl_vec_kick(NULL); CHECK_EQ(g_tdsignal_sig, 0);
    /* A remote wake resolves the captured native identity before locking.
     * Recycle the address with the same emuldata; no signal or foreign lock. */
    reset_world();
    g_pcpu.pc_curthread = NULL;
    lkl_vec_kick(&g_kt);
    CHECK_EQ(g_tdsignal_sig, KICK);
    CHECK_EQ(g_tdsig_lockev, 'P');
    g_nlock = g_tdsignal_sig = 0;
    g_td.td_tid++;
    lkl_vec_kick(&g_kt);
    CHECK_EQ(g_nlock, 0);
    CHECK_EQ(g_tdsignal_sig, 0);

    /* kick while the thread is inside an entry frame: remembered, not signalled; sent when the frame ends */
    reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td);
    g_ext[E_SYS].mutate = inject_mutate; g_inject = inj_kick;
    CHECK_EQ(lkl_dispatch(&g_td, NULL), LKL_VEC_EJUSTRETURN);
    g_inject = NULL;
    CHECK_EQ(g_tdsignal_sig, KICK); CHECK_EQ(g_tdsig_lockev, 'P');   /* delivered after the frame, still under the proc lock */
    CHECK_EQ(g_kt.in_entry, 0); CHECK_EQ(g_kt.kick_pending, 0);
    struct lkl_vec_stats st; lkl_vec_stats_get(&st); CHECK(st.kicks_deferred >= 1);
    /* a kick with no frame running does not leave a stale deferral behind */
    reset_world(); g_tdsignal_sig = 0; lkl_vec_kick(&g_kt); CHECK_EQ(g_kt.kick_pending, 1);
    setup_frame(); lkl_fetch_syscall_args(&g_td); g_tdsignal_sig = 0;
    lkl_dispatch(&g_td, NULL); CHECK_EQ(g_tdsignal_sig, KICK);     /* the next frame end re-sends (harmless duplicate) */
    /* delivery of the kick signal clears the pending flag and resumes Linux */
    reset_world(); setup_frame(); g_kt.kick_pending = 1;
    {
        ksiginfo_t k; memset(&k, 0, sizeof(k)); k.ksi_info.si_signo = KICK; k.ksi_info.si_code = 0x10001;
        g_ext[E_RESUME].ret = 0;
        lkl_sv_sendsig(NULL, &k, NULL);
        CHECK_EQ(g_kt.kick_pending, 0); CHECK_EQ(g_ext[E_RESUME].calls, 1);
    }
}

static void t_sleep_and_kill(void)
{
    const int PCATCH = (int)lkl_core_kabi.k_PCATCH;
    struct lkl_vec_stats st;

    /* priority: PCATCH only for an endpoint thread inside an entry frame, not killed, nothing else pending */
    reset_world();
    CHECK_EQ(lkl_vec_sleep_priority(), 0);                          /* not in an entry frame */
    g_kt.in_entry = 1;
    CHECK_EQ(lkl_vec_sleep_priority(), PCATCH);
    g_td.td_siglist[0] = 1u << 14;                                  /* SIGTERM pending: delivered at the user boundary */
    CHECK_EQ(lkl_vec_sleep_priority(), 0);
    g_td.td_siglist[0] = 0; g_proc.p_siglist[3] = 1u << 29;         /* the kick (126) pending process-wide */
    CHECK_EQ(lkl_vec_sleep_priority(), 0);
    g_proc.p_siglist[3] = 0; g_td.td_siglist[0] = 1u << 8;          /* only SIGKILL: still interruptible */
    CHECK_EQ(lkl_vec_sleep_priority(), PCATCH);
    g_td.td_siglist[0] = 0; g_kt.killed = 1;
    CHECK_EQ(lkl_vec_sleep_priority(), 0);                          /* after the kill: no PCATCH until Linux returns EXIT */
    g_pcpu.pc_curthread = NULL; CHECK_EQ(lkl_vec_sleep_priority(), 0);
    { static struct thread kth; memset(&kth, 0, sizeof(kth)); kth.td_proc = &g_proc; g_pcpu.pc_curthread = &kth;
      CHECK_EQ(lkl_vec_sleep_priority(), 0); lkl_vec_sleep_interrupted(); }   /* a kthread: no ktask */

    /* interrupted: not SIGKILL -> nothing queued; SIGKILL -> kill_task once, killed set */
    reset_world(); lkl_vec_set_ops(&g_ops_kill); g_kill_calls = 0; g_kt.in_entry = 1;
    lkl_vec_sleep_interrupted(); CHECK_EQ(g_kill_calls, 0); CHECK_EQ(g_kt.killed, 0);
    g_td.td_siglist[0] = 1u << 14; lkl_vec_sleep_interrupted(); CHECK_EQ(g_kill_calls, 0);
    g_td.td_siglist[0] = 1u << 8; lkl_vec_sleep_interrupted();
    CHECK_EQ(g_kill_calls, 1); CHECK(g_kill_kt == &g_kt); CHECK_EQ(g_kt.killed, 1);
    lkl_vec_sleep_interrupted(); CHECK_EQ(g_kill_calls, 1);         /* once */
    lkl_vec_stats_get(&st); CHECK(st.sleep_kills >= 1 && st.sleep_eintr >= 3);
    g_kt.in_entry = 0; g_kt.killed = 0; lkl_vec_sleep_interrupted(); CHECK_EQ(g_kill_calls, 1);   /* outside a frame: ignored */
    reset_world(); g_kt.in_entry = 1; g_td.td_siglist[0] = 1u << 8;   /* process-level SIGKILL too, no kill_task hook installed */
    g_td.td_siglist[0] = 0; g_proc.p_siglist[0] = 1u << 8; lkl_vec_sleep_interrupted(); CHECK_EQ(g_kt.killed, 1);

    /* SIGKILL pending when an entry ends (not seen by a sleep): queue Linux SIGKILL, force exit through Linux */
    reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td); memset(&g_qs, 0, sizeof(g_qs));
    g_ext[E_SYS].mutate = inject_mutate; g_inject = inj_kill; g_ext[E_RESUME].ret = 1;      /* resume reports EXIT */
    lkl_dispatch(&g_td, NULL); g_inject = NULL;
    CHECK_EQ(g_qs.calls, 1); CHECK_EQ(g_qs.si.signo, 9); CHECK(g_qs.task == (void *)0x1234);
    CHECK_EQ(g_ext[E_RESUME].calls, 1); CHECK_EQ(g_kt.killed, 1); CHECK_EQ(g_exit1_calls, 1);   /* default policy: EXIT ends the thread */
    lkl_vec_stats_get(&st); CHECK(st.tail_kills >= 1);
    /* the resume found nothing (Linux could not act): back to user mode once, no loop */
    reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td); memset(&g_qs, 0, sizeof(g_qs));
    g_ext[E_SYS].mutate = inject_mutate; g_inject = inj_kill; g_ext[E_RESUME].ret = 0;
    lkl_dispatch(&g_td, NULL); g_inject = NULL;
    CHECK_EQ(g_qs.calls, 1); CHECK_EQ(g_ext[E_RESUME].calls, 1); CHECK_EQ(g_exit1_calls, 0);
    /* already killed: no second queue */
    reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td); memset(&g_qs, 0, sizeof(g_qs)); g_kt.killed = 1; kill_pending();
    lkl_dispatch(&g_td, NULL); CHECK_EQ(g_qs.calls, 0); CHECK_EQ(g_ext[E_RESUME].calls, 0);
}

static int g_det_calls; static void *g_det_td; static struct lkl_ktask *g_det_kt;
static void hook_detach(void *td, struct lkl_ktask *kt) { g_det_calls++; g_det_td = td; g_det_kt = kt; }
static const struct lkl_vec_ops g_ops_detach = { NULL, NULL, NULL, hook_detach, NULL };
static int g_frame_ran; static void *g_frame_arg;
static int frame_fn(void *arg) { g_frame_ran++; g_frame_arg = arg; return 0; }

static void t_orphan_support(void)
{
    const int PCATCH = (int)lkl_core_kabi.k_PCATCH;

    /* P_SINGLE_EXIT / P_STOPPED_SINGLE: PCATCH sleeps would return EINTR forever, so the priority drops to 0; the first interrupted
     * sleep counts as a kill (the process is exiting) */
    reset_world(); g_kt.in_entry = 1;
    CHECK_EQ(lkl_vec_sleep_priority(), PCATCH);
    g_proc.p_flag |= 0x400; CHECK_EQ(lkl_vec_sleep_priority(), 0);
    g_proc.p_flag = 0x80000; CHECK_EQ(lkl_vec_sleep_priority(), 0);
    g_proc.p_flag = 0x400000; CHECK_EQ(lkl_vec_sleep_priority(), 0);
    g_proc.p_flag = 0; CHECK_EQ(lkl_vec_sleep_priority(), PCATCH);
    lkl_vec_set_ops(&g_ops_kill); g_kill_calls = 0; g_proc.p_flag = 0x400;
    lkl_vec_sleep_interrupted(); CHECK_EQ(g_kill_calls, 1); CHECK_EQ(g_kt.killed, 1);        /* exit1 in progress: Linux kills the group */
    /* ... and the end of an entry forces the exit through Linux (the user boundary would suicide the thread) */
    reset_world(); setup_frame(); lkl_fetch_syscall_args(&g_td); memset(&g_qs, 0, sizeof(g_qs));
    g_ext[E_SYS].mutate = inject_mutate; g_ext[E_RESUME].ret = 1;
    { void inj_single(void) { g_proc.p_flag |= 0x400; } g_inject = inj_single; lkl_dispatch(&g_td, NULL); g_inject = NULL; }
    CHECK_EQ(g_qs.calls, 1); CHECK_EQ(g_ext[E_RESUME].calls, 1); CHECK_EQ(g_exit1_calls, 1);

    /* a kick never signals an exiting process (tdsendsignal asserts !P_WEXIT) */
    reset_world(); g_tdsignal_sig = 0; g_proc.p_flag = 0x2000; lkl_vec_kick(&g_kt); CHECK_EQ(g_tdsignal_sig, 0);
    CHECK(strcmp(g_lockevents, "Pp") == 0);

    /* sv_thread_detach reaches the hook with this thread's ktask; no hook / no ktask: harmless */
    reset_world(); lkl_vec_set_ops(&g_ops_detach); g_det_calls = 0;
    lkl_sv_thread_detach(&g_td); CHECK_EQ(g_det_calls, 1); CHECK(g_det_td == &g_td && g_det_kt == &g_kt);
    g_td.td_emuldata = NULL; lkl_sv_thread_detach(&g_td); CHECK_EQ(g_det_calls, 1);
    lkl_vec_set_ops(NULL); g_td.td_emuldata = &g_kt; lkl_sv_thread_detach(&g_td);
    CHECK(g_linux_vec.sv_thread_detach == (void *)&lkl_sv_thread_detach);                  /* installed by lkl_vec_linux64_finish */

    /* an entry frame for a thread without a trapframe (the orphan adopter): runs on the task's LKL stack */
    reset_world(); g_frame_ran = 0; g_cos_calls = 0;
    CHECK_EQ(lkl_vec_run_frame(&g_kt, frame_fn, (void *)0x77), LKL_HOST_ENTRY_NORMAL);
    CHECK_EQ(g_frame_ran, 1); CHECK(g_frame_arg == (void *)0x77); CHECK_EQ(g_cos_calls, 1);
    CHECK(g_cos_top == (void *)(g_kt.stack_base + g_kt.stack_size)); CHECK(g_stack_cleared >= 1);
    g_kt.stack_base = 0; CHECK(lkl_vec_run_frame(&g_kt, frame_fn, NULL) != LKL_HOST_ENTRY_NORMAL); CHECK_EQ(g_frame_ran, 1);
    reset_world(); g_dead = 1; CHECK(lkl_vec_run_frame(&g_kt, frame_fn, NULL) != LKL_HOST_ENTRY_NORMAL); CHECK_EQ(g_frame_ran, 1);
    reset_world(); g_kt.stack_base = (uint64_t)(uintptr_t)g_stack;
    /* a frame that lent the thread a priority before a lease sleep: ended when the frame returns (and not otherwise) */
    g_pri_ktp = &g_kt; g_pri_calls = g_pri_entry = g_pri_leave = g_pri_leak = 0; lkl_host_pri_hook = pri_hook_fn;
    CHECK_EQ(lkl_vec_run_frame(&g_kt, frame_fn, NULL), LKL_HOST_ENTRY_NORMAL); CHECK_EQ(g_pri_leave, 0);
    g_pri_flag_in_entry = 1; CHECK_EQ(lkl_vec_run_frame(&g_kt, frame_fn, NULL), LKL_HOST_ENTRY_NORMAL); g_pri_flag_in_entry = 0;
    CHECK_EQ(g_pri_leave, 1); CHECK_EQ(g_kt.pri_slept, 0); lkl_host_pri_hook = NULL;
}

static void t_rt_map_and_read0(void)
{
    CHECK_EQ(lkl_vec_signal_forward_map(64), 0); CHECK_EQ(lkl_vec_signal_forward_map(65), 34);
    CHECK_EQ(lkl_vec_signal_forward_map(94), 63); CHECK_EQ(lkl_vec_signal_forward_map(95), 0);
    CHECK_EQ(lkl_vec_signal_forward_map(126), 0);                   /* the reserved kick is never forwarded */
    struct lkl_vec_stats a, b;
    reset_world(); setup_frame(); lkl_vec_stats_get(&a);
    g_tf.tf_rax = 0; lkl_fetch_syscall_args(&g_td); lkl_dispatch(&g_td, NULL);
    g_tf.tf_rax = 39; lkl_fetch_syscall_args(&g_td); lkl_dispatch(&g_td, NULL);
    lkl_vec_stats_get(&b); CHECK_EQ(b.syscall_read0, a.syscall_read0 + 1); CHECK_EQ(b.syscalls, a.syscalls + 2);
}

int main(void)
{
    mock_fill_kabi(&lkl_core_kabi);
    lkl_core_imports.magic = LKL_KIMPORTS_MAGIC; lkl_core_imports.version = LKL_KIMPORTS_VERSION;
    lkl_core_imports.exit1 = (void *)m_exit1; lkl_core_imports.tdsignal = (void *)m_tdsignal;
    lkl_core_imports.mtx_lock_flags_ = (void *)m_mtx_lock; lkl_core_imports.mtx_unlock_flags_ = (void *)m_mtx_unlock;
    lkl_core_imports.tdfind = m_tdfind;
    lkl_core_imports.copyin = (void *)m_copyin;
    lkl_core_imports.copyout = (void *)m_copyout;
    vec_test_curthread = curthread_mock;
    (void)m_lock;
    t_finish();
    t_fetch();
    t_stack_fetch();
    t_retval();
    t_regs();
    t_regs_base_order();
    t_regs_live_bases();
    t_fsgsbase_cache();
    t_segments();
    t_translations();
    t_dispatch();
    t_futex_errno_log();
    t_wrec();
    t_wrec_ia32();
    t_perf();
    t_sclat();
    t_trace();
    t_ia32_trace();
    t_user_time();
    t_vfork();
    t_ktask_capacity();
    t_ktask_probes();
    t_tid_running(); t_stale_emuldata();
    t_sleep_and_kill();
    t_orphan_support();
    t_rt_map_and_read0();
    t_trap();
    t_unresumable_fault();
    t_pri_hook();
    t_sendsig();
    t_segemu();
    t_segemu32();
    t_umip();
    t_ia32_gdt();
    t_int80();
    t_int80_trap();
    t_vdso32_bridge();
    t_signal_map();
    t_kick();
    printf("core/vec host test (%s): %d checks, %d failed\n",
#ifdef MOCK_14
           "14.4 layouts",
#else
           "11.4 layouts",
#endif
           g_checks, g_failed);
    return g_failed ? 1 : 0;
}
