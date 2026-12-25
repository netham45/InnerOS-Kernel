/*
 * core_entry_k1_host.c - K1 host-side tests: BOOT/HALT/RESET/LOG_READ/DEAD
 * state machine and the test ops, against mocks of the host layer, the device
 * layer and LKL itself (no kernel is started).  Linked with the real
 * core/entry sources by core_entry_host.py; the K0 tests live in
 * core_entry_host.c, which provides CHECK macros and fresh() via the shared
 * declarations below.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "lkl_keep.h"
#include "vec_fast.h"
#include "vec_trace.h"
#include "lkl_host.h"
#include "lkl_dev.h"
#include "lkl_core_test_abi.h"
#include "lkl_ctl_test.h"
#include "lkl_host_selftest.h"
#include "lkl_mm.h"
#include "lkl_net.h"
#include "lkl_proc.h"
#include "lkl_console.h"
#include "lkl_frame.h"
#include "lkl_bridge.h"
#include "lease_internal.h"
#include "snap_kernel_internal.h"

int lkl_blob_ctl(void *td, unsigned op, void *arg, unsigned callflags);
extern int (*test_copyout_hook)(const void *src, void *dst, unsigned long n);
int lkl_core_log_read(void *arg, unsigned cf);
int lkl_core_teardown(lkl_u32 timeout_ms);

/* ---- shared with core_entry_host.c ---------------------------------------- */
extern int checks, failures;
void k1_fresh(void);                 /* fresh core + INIT done */
void *k1_td(void);
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); checks++; \
    if (_a != _b) { failures++; printf("FAIL %s:%d: %s == %s (%lld != %lld)\n", __FILE__, __LINE__, #a, #b, _a, _b); } } while (0)

/* ---- mocks ------------------------------------------------------------------ */
static char trace[512];
static void T(const char *s) { strncat(trace, s, sizeof(trace) - strlen(trace) - 1); strncat(trace, ",", sizeof(trace) - strlen(trace) - 1); }
/* The comma-separated names appear in the trace in this order (other entries may sit between them). */
static int trace_in_order(const char *names)
{
    const char *at = trace;
    char name[16];

    while (*names) {
        size_t n = strcspn(names, ",");
        const char *hit;

        snprintf(name, sizeof(name), "%.*s,", (int)n, names);
        hit = strstr(at, name);
        if (hit == NULL)
            return 0;
        at = hit + strlen(name);
        names += n + (names[n] == ',');
    }
    return 1;
}

struct lkl_host_operations lkl_core_host_ops;
int lkl_host_irq_configure(lkl_u32 ncpus) { (void)ncpus; return 0; }
lkl_u32 lkl_host_irq_pump_count(void) { return 1; }
#ifdef LKL_SMP
static unsigned m_smp_host_registrations;
int lkl_host_register_smp_ops(void)
{
    m_smp_host_registrations++;
    return 0;
}
#endif
static int m_thread_ran, m_thread_creates;
static int m_defer_thread, m_halt_worker_defer; static void (*m_def_fn)(void *); static void *m_def_arg;
static lkl_thread_t mock_thread_create(void (*f)(void *), void *arg)
{
    m_thread_creates++;
    if (m_defer_thread) { m_def_fn = f; m_def_arg = arg; return 7; }
    f(arg); m_thread_ran++; return 1;
}
lkl_thread_t lkl_host_device_thread_create(void (*f)(void *), void *arg) { return mock_thread_create(f, arg); }
void lkl_dev_set_worker_create(lkl_thread_t (*create)(void (*f)(void *), void *arg)) { (void)create; }   /* the device models are not linked here */
/* core/host/host_stack.c's stack switch, the same instructions: this tier does not link the host layer. */
__asm__(".pushsection .text\n"
        ".globl lkl_call_on_stack\n"
        "lkl_call_on_stack:\n"
        "	pushq	%rbp\n"
        "	movq	%rsp, %rbp\n"
        "	andq	$-16, %rdi\n"
        "	movq	%rdi, %rsp\n"
        "	movq	%rdx, %rdi\n"
        "	call	*%rsi\n"
        "	movq	%rbp, %rsp\n"
        "	popq	%rbp\n"
        "	ret\n"
        ".popsection\n");
/* A deferred lease sampler must not defer the independent bounded HALT worker. */
lkl_thread_t lkl_host_thread_create_bounded(void (*f)(void *), void *arg, lkl_u32 ms)
{
    int defer = m_defer_thread;
    lkl_thread_t tid;

    (void)ms;
    m_defer_thread = m_halt_worker_defer;
    tid = mock_thread_create(f, arg);
    m_defer_thread = defer;
    return tid;
}
int lkl_host_thread_join_bounded(lkl_thread_t tid, lkl_u32 ms)
{
    (void)ms;
    return lkl_core_host_ops.thread_join(tid);
}
/* core/entry/wakewd.c: the always-on wake watchdog thread.  The mock thread_create runs its body inline, so these tests do not link the real one (tests/core_wakewd_host.c drives it). */
int lkl_core_wake_watch_start(void) { return 0; }
int lkl_core_wake_watch_stop(void) { return 0; }
int host_thread_fini(void) { return 0; }
static void mock_thread_detach(void) { }
static unsigned long long mock_time(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}
/* Lease watchdog mocks use the production snapshot layouts. */
static unsigned m_peek_irq; static unsigned long long m_host_irq_pending, m_peek_irq_age;
extern unsigned long long lease_irq_stuck_reports;
unsigned long long lkl_host_irq_pending(void) { return m_host_irq_pending; }
unsigned lkl_mm_shortage_backoff(void) { return 0; }
void lkl_mm_test_shortage(unsigned n) { (void)n; }          /* core/mm: the fault-entry backoff (no host memory model here) */
static int m_runstate = 4;                                                   /* the holder's host td_state the mock reports: 4 on a CPU */
int lkl_host_thread_runstate(void *td) { (void)td; return m_runstate; }
static unsigned long long m_peek_seq[64]; static int m_peek_n, m_peek_i, m_wait_timeouts, m_wait_calls, m_peek_calls;
static unsigned m_ctl_budget, m_ctl_budget_seen, m_ctl_arm_calls, m_ctl_armed;
static unsigned int m_ncpus = 1;
static unsigned long long m_cpu1_age;
unsigned int lkl_ncpus(void) { return m_ncpus; }
int lkl_cpu_lease_peek_cpu(int cpu, struct k_peek *o)
{
    if (cpu == 1 && m_ncpus == 2) {
        m_peek_calls++;
        memset(o, 0, sizeof(*o)); o->version = 1; o->owner = 0x66;
        m_cpu1_age += 10; o->held_ms = m_cpu1_age;
        return 0;
    }
    if (cpu > 0 && (unsigned)cpu < m_ncpus) {
        *o = (struct k_peek){ .version = 1, .cur_pid = 100 + cpu };
        return 0;
    }
    unsigned long long ms = m_peek_i < m_peek_n ? m_peek_seq[m_peek_i] : 0;
    CHECK(cpu == 0);
    m_peek_calls++;
    memset(o, 0, sizeof(*o)); o->version = 1;
    if (m_peek_i < m_peek_n) m_peek_i++;
    o->irq_flags = m_peek_irq;
    o->irq_pend_ms = m_peek_irq_age;
    if (ms) { o->owner = 0x55; o->held_ms = ms; o->hold_hint = 1; o->pc = 0x1234; o->cur_pid = 42; strcpy(o->cur_comm, "systemd"); }
    return 0;
}
int lkl_cpu_lease_peek(struct k_peek *o) { return lkl_cpu_lease_peek_cpu(0, o); }
#ifdef LKL_SMP
static unsigned m_resteer_calls, m_resteer_cpu_mask;
extern unsigned long long lease_irq_resteered;
unsigned int lkl_irq_resteer_cpu(int cpu)
{
    m_resteer_calls++;
    m_resteer_cpu_mask |= 1u << cpu;
    return 1;
}
lkl_u64 lkl_thread_borrowed_schedule_refusals(void) { return 3; }
int lkl_thread_borrowed_schedule_site(unsigned int cpu, unsigned int recent,
                                       unsigned long *site, lkl_u64 *count,
                                       int *pid, unsigned long *state)
{
    if (cpu != 2 || recent != 0)
        return 0;
    *site = 0x4567;
    *count = 42;
    *pid = 123;
    *state = 1;
    return 1;
}
int lkl_cpu_token_acct_snapshot(unsigned int cpu, struct lkl_snap_lease_cpu_acct *out)
{
    CHECK(cpu < m_ncpus);
    *out = (struct lkl_snap_lease_cpu_acct){ .holds = 5 + cpu };
    return 0;
}
void lkl_cpu_acct_bind_snapshot(struct lkl_snap_lease_bind_acct *out)
{
    *out = (struct lkl_snap_lease_bind_acct){
        .binds = 7, .first = 3, .sleep = 2, .exit = 2, .native_time_flushes = 11,
    };
}
#endif
int lkl_cpu_acct_holdhist_snapshot(struct k_holdhist *o)
{
    m_ctl_budget_seen = m_ctl_budget;                   /* the Linux-entering step of a lease snapshot: what budget does the thread carry here? */
    memset(o, 0, sizeof(*o));
    o->count[0][10] = 3; o->count[0][20] = 1; o->count[4][5] = 2;
    o->tsc[0][10] = 3000; o->tsc[0][20] = 900000; o->tsc[4][5] = 60;
    o->max_tsc = 900000; o->max_kind = 0; o->max_key = 7; o->max_switches = 2;
    return 0;
}
/* Kernel accounting / census mocks use the production snapshot layouts. */
static unsigned m_census_valid = LKL_SNAP_CENSUS_V_LOCKINFO;
static int m_census_n = 3, m_census_rc, m_acct_calls, m_census_calls;
int lkl_ext_user_cpu_acct_snapshot(struct k_cpu_acct *o)
{
    unsigned i;
    lkl_u64 value;
    m_acct_calls++;
    memset(o, 0, sizeof(*o)); o->version = 1;
    for (i = 1; i < sizeof(*o) / sizeof(value); i++) {
        value = 1000 + i;
        memcpy((char *)o + i * sizeof(value), &value, sizeof(value));
    }
    return 0;
}
static int m_irq_calls;
int lkl_cpu_acct_irqs_snapshot(struct k_irq_timer *o)
{
    m_irq_calls++;
    memset(o, 0, sizeof(*o));
    o->version = 1;
    o->sirq_count[1] = 31; o->sirq_tsc[1] = 32; o->sirq_max[1] = 33;
    o->irq_count[63] = 41; o->irq_tsc[63] = 42; o->irq_max[63] = 43;
    o->irq_exit_count = 51; o->defer_count = 61;
    return 0;
}
void lkl_host_timer_counts(lkl_u64 *set, lkl_u64 *callout, lkl_u64 *run)
{
    *set = 71; *callout = 72; *run = 73;
}
int lkl_ext_user_uaccess_profile_snapshot(unsigned long long *bytes, unsigned long long *pages) { *bytes = 4096; *pages = 3; return 0; }
void lkl_host_unwind_inhibit(int delta) { (void)delta; }
void lkl_host_test_critical(int enter) { (void)enter; }
void lkl_host_dead_unwind_counts(unsigned long long *u, unsigned long long *b) { *u = 6161; *b = 6262; }
unsigned long arch_local_save_flags(void) { return 0; }
void arch_local_irq_restore(unsigned long f) { (void)f; }
int lkl_ext_user_mm_profile_snapshot(unsigned long long *n, unsigned long long *f) { *n = 7171; *f = 3; return 0; }
int lkl_ext_user_lockless_profile_snapshot(unsigned long long *maps, unsigned long long *violations) { *maps = 5151; *violations = 0; return 0; }
int lkl_ext_user_ldt_snapshot(unsigned long long *o) { o[0] = 512; o[1] = 447; o[2] = 7; o[3] = 4242; o[4] = 447; o[5] = 2; return 0; }
int lkl_ext_user_wine_patch_snapshot(unsigned long long *o) { o[0] = 1; o[1] = 31; o[2] = 2; o[3] = 9; o[4] = 0; o[5] = 4; return 0; }
int lkl_ext_user_fault_log_snapshot(unsigned long long *rec, unsigned long long *drops, unsigned long long *supp) { *rec = 8181; *drops = 3; *supp = 2; return 0; }
int lkl_ext_user_entry_diag_snapshot(unsigned long long *o)
{
    for (int i = 0; i < 4; i++) { o[i] = 600 + i; o[4 + i] = 700 + i; o[8 + i] = (unsigned long long)-5 + i; }   /* counts / last syscall / last result (-EIO = -5 ... ) */
    o[12] = 41; o[13] = 42;
    return 0;
}
unsigned long long lkl_ext_user_uaccess_guard_rejections(void) { return 17; }
int lkl_ext_user_fault_profile_snapshot(struct k_fault_profile_ext *o)
{
    unsigned i;
    lkl_u64 value;
    for (i = 0; i < sizeof(*o) / sizeof(value); i++) {
        value = 2000 + i;
        memcpy((char *)o + i * sizeof(value), &value, sizeof(value));
    }
    return 0;
}
static int m_native_ready_rc;
int lkl_ext_user_native_ready_snapshot(struct k_native_ready *o) { if (m_native_ready_rc) return m_native_ready_rc; o->hits = 11; o->misses = 22; return 0; }
int lkl_ext_user_inval_profile_snapshot(struct k_inval_profile *o)
{
    unsigned i, j;
    for (i = 0; i < 9; i++)
        for (j = 0; j < 8; j++) o->count[i][j] = 3000 + i * 8 + j;
    return 0;
}
int lkl_external_guest_census_snapshot(struct k_guest_census *out)
{
    struct lkl_snap_census_task *t = out->tasks;
    int i;
    m_census_calls++;
    if (m_census_rc) return m_census_rc;
    out->version = 1; out->scanned = 40; out->count = (lkl_u64)m_census_n; out->overflow = 5; out->sleep_base = 0xabc000; out->valid = m_census_valid;
    for (i = 0; i < m_census_n; i++) { memset(&t[i], 0, sizeof(t[i])); t[i].pid = 10 + i; t[i].sleep_pc[1] = 77 + i; t[i].sleep_pc[11] = 500 + i; t[i].blocked_since_ms = 9000 + i; t[i].lock_owner_pid = 4242;
        t[i].lock_owner_state = 2; t[i].lock_waiters = 7 + i; t[i].mm_id = 0x1000 + i; strcpy(t[i].comm, "task"); }
    return 0;
}
int lkl_host_wait_ms(lkl_u32 *w, lkl_u32 v, lkl_u32 ms) { (void)w; (void)v; (void)ms; return m_wait_calls++ < m_wait_timeouts ? 2 : 0; }
void lkl_host_wake(const void *w) { (void)w; }
/* control-thread lease budget (core/entry/lease.c): the host layer's per-thread value and the kernel's hook installation */
void lkl_host_ctl_budget_set(lkl_u32 ms) { m_ctl_budget = ms; }
lkl_u32 lkl_host_ctl_budget(void) { return m_ctl_budget; }
int lkl_host_wait_ms_teardown(lkl_u32 *w, lkl_u32 v, lkl_u32 ms) { (void)w; (void)v; (void)ms; return 2; }
int lkl_host_wait_ms_intr(lkl_u32 *w, lkl_u32 v, lkl_u32 ms) { (void)w; (void)v; (void)ms; return 2; }
/* the missed-wake accounted waits (core/host/lkl_mw.h; implemented in host_wait.c) are the plain mocks here; host_mw.c (the counter table) is linked in by core_entry_host.py */
#include "lkl_mw.h"
int lkl_mw_wait_ms(struct lkl_mw_w *mw, lkl_u32 *w, lkl_u32 v, lkl_u32 ms) { (void)mw; return lkl_host_wait_ms(w, v, ms); }
int lkl_mw_wait_ms_intr(struct lkl_mw_w *mw, lkl_u32 *w, lkl_u32 v, lkl_u32 ms) { (void)mw; return lkl_host_wait_ms_intr(w, v, ms); }
void lkl_cpu_ctl_arm(unsigned int (*b)(void), unsigned int (*s)(void), int (*w)(unsigned int, unsigned int), void (*n)(void))
{ m_ctl_arm_calls++; m_ctl_armed = b != NULL && s != NULL && w != NULL && n != NULL; }
int lkl_cpu_get(void) { return 1; }
static unsigned int m_cpu_prof_flags;
void lkl_cpu_prof_configure(unsigned int flags) { m_cpu_prof_flags = flags; }
unsigned long long lkl_guest_clock_origin_ns(void) { return 0; }
unsigned long long lkl_guest_monotonic_ns(void) { return 0; }
static int m_unproject_tgid = -1, m_unproject_ret = 1;
int lkl_proc_test_unproject(int linux_tgid) { m_unproject_tgid = linux_tgid; return m_unproject_ret; }
static unsigned m_pf_step, m_pf_count;
int lkl_proc_test_procfail(lkl_u32 step, lkl_u32 count, lkl_u32 *left, lkl_u64 *hits, lkl_u32 nhits)
{
    (void)nhits; *left = m_pf_count; m_pf_step = step; m_pf_count = count; hits[1] = 7; return 0;
}
void lkl_cpu_put(void) { }
static int mock_thread_join(lkl_thread_t t) { (void)t; return 0; }
static int m_dev_init_dead;     /* the dev init step declares the core DEAD (as HALT-from-BOOTING / the watchdog do under a stuck BOOT) */
static int m_ram_reserve_err;                           /* lkl_host_ram_reserve result (0: reserved) */
static int m_host_init_err, m_dev_init_err, m_add_err, m_lkl_init_ret, m_start_ret, m_halt_ret;
static int m_fini_err, m_entry_dead, m_is_dead;
static unsigned m_dead_reason, m_nkthread, m_nparked, m_nirq;
static unsigned long m_ram_wired;
static char m_cmdline[1100];
static struct lkl_boot_disk m_disks[8];
static unsigned m_ndisks_added;
static unsigned m_stack_hw;

static unsigned m_host_cfg_flags;                       /* flags of the last lkl_host_init() */
static unsigned m_host_cfg_one_cpu_plus1;               /* cfg->one_cpu_plus1 of the last lkl_host_init() */
int lkl_host_init(const struct lkl_kimports *ki, const struct lkl_kabi *kb, const struct lkl_host_cfg *cfg)
{
    (void)ki; (void)kb;
    m_host_cfg_flags = cfg != NULL ? cfg->flags : 0;
    m_host_cfg_one_cpu_plus1 = cfg != NULL ? cfg->one_cpu_plus1 : 0;
    T("hinit");
    if (!m_host_init_err) { m_nkthread = 1; }
    return m_host_init_err;
}
static unsigned m_ntask_stack;                           /* task stacks handed out and not freed (core/host host_stack.c) */
static int m_stack_abandoned;                            /* lkl_host_stack_abandon() ran: the count no longer blocks lkl_host_fini */
int lkl_host_fini(void)
{
    T("hfini");
    if (m_ntask_stack != 0 && !m_stack_abandoned)        /* core/host/host.c: a stack still handed out refuses at once (no wait) */
        return LKL_EBUSY;
    if (!m_fini_err) { m_nkthread = 0; m_is_dead = 0; }
    return m_fini_err;
}
static unsigned m_spares, m_spare_stops;                 /* parked spare kthreads (and their refill thread): they leave only on DEAD or lkl_host_spare_stop */
void lkl_host_spare_stop(void) { m_spare_stops++; m_nkthread -= m_spares; m_spares = 0; }
int lkl_host_mem_release(void) { T("mrel"); m_ram_wired = 0; return 0; }
lkl_u32 lkl_host_stack_abandon(void) { T("abandon"); m_stack_abandoned = 1; return m_ntask_stack; }
int lkl_host_ram_reserve(lkl_u64 bytes) { (void)bytes; return m_ram_reserve_err; }
void lkl_host_stats(struct lkl_host_stats *o)
{
    memset(o, 0, sizeof(*o));
    o->nkthread = m_nkthread; o->nparked = m_nparked; o->ram_wired_bytes = m_ram_wired;
    o->ntask_stack = m_stack_abandoned ? 0 : m_ntask_stack;
}
static unsigned m_pinned_threads;                        /* a failed lkl_host_init() left an unstarted thread pinning the layer (host_up stays 0) */
void k1_set_pinned_threads(unsigned n) { m_pinned_threads = n; }
lkl_u32 lkl_host_pinned_threads(void) { return m_pinned_threads; }
int lkl_host_is_dead(void) { return m_is_dead; }
int (*lkl_host_pri_hook)(void *td, int role);
lkl_u64 lkl_host_gpu_guest_bytes;                   /* core/host/host.c: the GPU server's record of guest pages (boot.c's HALT refuses while nonzero) */
lkl_u32 lkl_host_dead_reason(void) { return m_is_dead ? m_dead_reason : 0; }
/* Model of HALT against a running Linux worker (test_halt_quiesces_linux).  The Linux hrtimer tree holds the node of an endpoint thread that sleeps
 * in an hrtimer: that node lives on the endpoint's own host stack.  Declaring the core dead lets the endpoint threads unwind and exit, which frees
 * those stacks; a Linux kworker that is still inside Linux (it owns the CPU lease) then walks the tree in enqueue_hrtimer and reads freed memory. */
struct hm_node { struct hm_node *next; long long expires; };
static struct {
    pthread_mutex_t lease;              /* the Linux CPU lease: held while the worker is inside Linux */
    int model, shut, stuck;             /* stuck: the worker stays inside Linux (never leaves the lease) until the test clears it */
    int stack_freed, uaf, iterations;   /* atomics */
} hm = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0, 0, 0, 0 };
static struct hm_node hm_ep_node;       /* the endpoint's on-stack hrtimer node */
static struct hm_node *hm_tree;         /* the hrtimer base's queue */
void lkl_host_dead_nounwind(lkl_u32 r)
{
    T("dnu");
    if (!m_is_dead) { m_is_dead = 1; m_dead_reason = r; }
    if (hm.model) {
        __atomic_store_n(&hm.stack_freed, 1, __ATOMIC_SEQ_CST);     /* the endpoint threads exit: their stacks go */
        usleep(20000);                                              /* long enough for a still-running worker to walk the queue */
    }
}
/* The contract under test (kernel/arch/lkl/kernel/cpu_irq.inc): non-blocking, idempotent.  0 only when no thread is inside Linux, and from then on no
 * thread can enter it (the gate is closed); -EBUSY while one still holds the lease.  lkl_core_halt must get 0 before it lets the endpoints unwind. */
int lkl_cpu_quiesce_try(void)
{
    if (!hm.model) { T("quiesce"); return 0; }
    if (pthread_mutex_trylock(&hm.lease) != 0)
        return -16;                                                 /* -EBUSY: the worker is inside Linux */
    if (!hm.shut) T("quiesce");
    hm.shut = 1;
    pthread_mutex_unlock(&hm.lease);
    return 0;
}
int lkl_cpu_quiesce_confirm(void) { return lkl_cpu_quiesce_try(); }      /* the same answer, taken under cpu.lock in the kernel (needs an entry frame) */
/* core/host host_dead.c: the event-driven wait (the kernel wakes the waiter when the lease is freed); the mock polls the model every ms, which keeps the
 * same contract: 0 once the model CPU is quiet and the strict confirm agrees, -16 after timeout_ms. */
int lkl_host_wait_linux_quiet(lkl_u32 timeout_ms, int (*confirm)(void *), void *carg, int *last)
{
    lkl_u32 waited = 0;
    int r;

    for (;;) {
        r = lkl_cpu_quiesce_try();
        if (r == 0 && confirm != NULL)
            r = confirm(carg);
        if (r == 0 || waited >= timeout_ms)
            break;
        usleep(1000);
        waited++;
    }
    if (last != NULL)
        *last = r;
    return r == 0 ? 0 : -16;
}
static void *hm_worker(void *unused)
{
    (void)unused;
    for (;;) {
        struct hm_node *n;

        pthread_mutex_lock(&hm.lease);
        if (hm.shut) { pthread_mutex_unlock(&hm.lease); return NULL; }
        for (n = hm_tree; n != NULL; n = n->next)                   /* enqueue_hrtimer: read every queued node */
            if (n == &hm_ep_node && __atomic_load_n(&hm.stack_freed, __ATOMIC_SEQ_CST))
                __atomic_add_fetch(&hm.uaf, 1, __ATOMIC_SEQ_CST);
        __atomic_add_fetch(&hm.iterations, 1, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&hm.stuck, __ATOMIC_SEQ_CST))        /* wedged inside Linux with the lease held */
            usleep(1000);
        pthread_mutex_unlock(&hm.lease);
        usleep(200);                                                /* the courtesy sleep: the lease is free */
    }
}
void *lkl_host_curthread(void) { return NULL; }
struct host_rec;
void host_rec_for_each(void (*fn)(struct host_rec *, void *), void *arg) { (void)fn; (void)arg; }
void host_wake_all(const void *chan) { (void)chan; }
void lkl_host_dead(lkl_u32 r) { (void)r; __builtin_trap(); }   /* only reachable from the fault pad */
void lkl_host_stack_set(unsigned long b, unsigned long s) { (void)b; (void)s; }
void *lkl_host_anchor_td(void) { return (void *)0xA11C0; }
extern int g_mp_ncpus;                                                  /* the kimport mp_ncpus variable (core_entry_host.c): the CPUs the guest is told about */
unsigned long lkl_host_stack_high_water(unsigned long *sb) { *sb = 131072; return m_stack_hw; }
void lkl_host_stack_paint(void *lo, unsigned long size) { (void)lo; (void)size; }
unsigned long lkl_host_stack_untouched(const void *lo, unsigned long size) { (void)lo; return size - 9000; }
/* LKL ext_user entry points referenced by core/vec (never called by these tests) */
long lkl_ext_user_syscall(void *t, void *r) { (void)t; (void)r; return 0; }
long lkl_ext_user_resume(void *t, void *r) { (void)t; (void)r; return 0; }
unsigned long lkl_ext_user_vdso32_entry(void *t, unsigned int *cs32) { (void)t; (void)cs32; return 0; }
long lkl_ext_user_fault(void *t, int a, int b, unsigned long long c, unsigned d, void *e) { (void)t; (void)a; (void)b; (void)c; (void)d; (void)e; return 0; }
long lkl_ext_user_page_fault(void *t, unsigned long long a, unsigned b, void *r) { (void)t; (void)a; (void)b; (void)r; return 0; }
long lkl_ext_user_segemu(void *t, const void *q, void *r) { (void)t; (void)q; (void)r; return 100; }   /* LKL_EXT_USER_SEGEMU_DECLINED */
int lkl_ext_user_umip_ldt(void *t) { (void)t; return 0; }
int lkl_ext_user_vfork_wait(void *t) { (void)t; return 0; }
int lkl_mm_selftest(void *td, void *a) { (void)td; (void)a; return LKL_ENOSYS; }      /* core/mm test op (HostOps): not exercised here */
int lkl_external_task_sclat_get(void *t, unsigned long long *o) { (void)t; (void)o; return 0; }
int lkl_external_task_acct_stamps(void *t, void *o) { (void)t; memset(o, 0, 24); return 0; }
static unsigned long long m_noted_ns;
static int m_noted_calls;
static unsigned int m_noted_cpu;
void lkl_external_task_note_user_ns(void *t, lkl_u64 ns, unsigned int cpu)
{
    (void)t;
    __atomic_fetch_add(&m_noted_ns, ns, __ATOMIC_RELAXED);
    __atomic_fetch_add(&m_noted_calls, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&m_noted_cpu, cpu, __ATOMIC_RELAXED);
}
int lkl_external_task_queue_signal(void *t, const void *i) { (void)t; (void)i; return 0; }
unsigned int lkl_external_task_vcpu(void *t) { (void)t; return 0; }
int lkl_dev_errno_bsd_to_linux(int e) { return e; }
int lkl_host_selftest(struct lkl_ctl_test_hostops_args *a) { a->checks = 77; return 0; }

int lkl_host_entry_run(struct lkl_host_entry *e, void (*fn)(void *), void *arg)
{
    (void)e;
    if (m_entry_dead == 1) {                 /* unwound before fn finished */
        if (!m_is_dead) { m_is_dead = 1; m_dead_reason = LKL_HOST_DEAD_BUG; }
        return LKL_HOST_ENTRY_DEAD;
    }
    fn(arg);
    if (m_entry_dead == 2) {                 /* fn ran, then LKL declared DEAD */
        if (!m_is_dead) { m_is_dead = 1; m_dead_reason = LKL_HOST_DEAD_FAULT; }
        return LKL_HOST_ENTRY_DEAD;
    }
    return LKL_HOST_ENTRY_NORMAL;
}

static char m_logw[256];
static int m_warned;
static char m_ringcat[16384];
void lkl_host_log_write(const char *s, int n) { size_t l = strlen(m_ringcat); snprintf(m_logw, sizeof(m_logw), "%.*s", n, s); if (strstr(m_logw, "WARNING")) m_warned = 1; if (l + (size_t)n < sizeof(m_ringcat)) { memcpy(m_ringcat + l, s, (size_t)n); m_ringcat[l + (size_t)n] = 0; } }

/* log ring: 5 entries of 130 bytes */
static unsigned log_entries_left;
lkl_u32 lkl_host_log_read(lkl_u64 *cursor, void *buf, lkl_u32 len, lkl_u32 *lost)
{
    lkl_u32 n = 0;
    *lost = *cursor == 0 ? 7 : 0;
    while (log_entries_left && n + 130 <= len) {
        memset((char *)buf + n, 'A' + (int)(5 - log_entries_left), 130);
        n += 130; log_entries_left--; (*cursor)++;
    }
    return n;
}

int lkl_dev_init(const struct lkl_kimports *ki, const struct lkl_kabi *kb, struct lkl_host_operations *ops)
{
    (void)ki; (void)kb; (void)ops;
    T("dinit");
    if (m_dev_init_dead)
        lkl_core_set_dead(LKL_HOST_DEAD_INTERNAL);
    return m_dev_init_err;
}
void lkl_dev_fini(void) { T("dfini"); }
void lkl_dev_stats(struct lkl_dev_stats *o) { memset(o, 0, sizeof(*o)); o->nirq_src = m_nirq; }
unsigned long lkl_ram_nframes;
int lkl_dev_blk_add_file(void *btd, const struct lkl_boot_disk *d, lkl_u32 nqueues, int *id)
{
    (void)btd; (void)nqueues;
    T("dadd");
    if (m_add_err) return m_add_err;
    m_disks[m_ndisks_added] = *d;
    *id = (int)m_ndisks_added++;
    return 0;
}

static int m_mm_reg_err;
static unsigned m_mm_live;
int lkl_mm_register(void) { T("mm"); return m_mm_reg_err; }
void lkl_mm_stats(struct lkl_mm_stats *o) { memset(o, 0, sizeof(*o)); o->vmproj_live = m_mm_live; }
static int m_net_init_err, m_net_fini_busy;
static unsigned m_net_live;
static int m_dnet_err;
int lkl_dev_net_add(void) { T("dnet"); return m_dnet_err; }
int lkl_dev_gpu_add(const struct lkl_gpu_cfg *cfg, int *id) { (void)cfg; (void)id; T("dgpu"); return 0; }
/* core/bridge window: BOOT raises its wired-byte budget to an explicit gpu region after lkl_dev_gpu_add (not a traced event; no K1 scenario sets a region) */
int (*lkl_win_phys_hook)(lkl_u64 addr, lkl_u32 prot, lkl_u64 *pa);
int lkl_win_is_phys(lkl_u64 addr) { (void)addr; return 0; }
struct lkl_ram_frame *lkl_ram_frame; unsigned long lkl_ram_nframes; lkl_u64 lkl_ram_linear_pa;
unsigned long lkl_host_ram_base(void) { return 0x100000; }   /* ctl.c test op RAM_PA */
static lkl_u64 m_win_budget;
void lkl_win_budget_raise(lkl_u64 bytes) { if (bytes > m_win_budget) m_win_budget = bytes; }
int lkl_dev_snd_add(const struct lkl_snd_cfg *cfg, int *id) { (void)cfg; (void)id; T("dsnd"); return 0; }
int lkl_dev_input_add(lkl_u32 kind, int *id) { (void)kind; (void)id; T("dinput"); return 0; }
int lkl_dev_rawhid_add(void) { return 0; }     /* not a traced event: no K1 scenario depends on it */
static lkl_u32 m_in_kind, m_in_n, m_in_calls; static struct lkl_input_event m_in_ev[LKL_INPUT_BATCH_MAX + 1];
int lkl_dev_input_post(lkl_u32 kind, const struct lkl_input_event *ev, lkl_u32 n)
{
    lkl_u32 i;

    m_in_calls++; m_in_kind = kind; m_in_n = n;
    for (i = 0; i < n && i < LKL_INPUT_BATCH_MAX + 1; i++)
        m_in_ev[i] = ev[i];
    return 0;
}
static lkl_u32 m_pad_kind, m_pad_calls;
static int m_pad_present;
static char m_pad_name[LKL_INPUT_PAD_NAME_MAX];
int lkl_dev_pad_present(lkl_u32 kind, int present, const char *name)
{
    m_pad_calls++; m_pad_kind = kind; m_pad_present = present;
    memcpy(m_pad_name, name, sizeof(m_pad_name));
    return 0;
}
int lkl_dev_pad_rumble(struct lkl_input_rumble out[LKL_INPUT_GAMEPADS])
{
    memset(out, 0, LKL_INPUT_GAMEPADS * sizeof(*out));
    out[3] = (struct lkl_input_rumble){ 0xabc0, 0x1230 };
    return 0;
}
int lkl_dev_gpu_display(int connected, lkl_u32 w, lkl_u32 h) { (void)connected; (void)w; (void)h; return 0; }
static char m_gpu_hold_log[32];         /* one letter per change: F finish, S still, G go; behind each the disks (0 thawed, 1 frozen, - neither) */
static int m_gpu_open;                  /* so many looks until the GPU's requests are answered */
static int m_storage_freeze;
int lkl_dev_gpu_hold(lkl_u32 how)
{
    const size_t n = strlen(m_gpu_hold_log);

    if ((n < 2 || m_gpu_hold_log[n - 2] != "GFS"[how]) && n + 3 < sizeof(m_gpu_hold_log)) {
        m_gpu_hold_log[n] = "GFS"[how];
        m_gpu_hold_log[n + 1] = m_storage_freeze < 0 ? '-' : (char)('0' + m_storage_freeze);
    }
    return how == LKL_GPU_FINISH && m_gpu_open-- > 0;
}
lkl_u64 lkl_dev_gpu_handshake_refused(void) { return 0; }
void lkl_dev_snd_stats(struct lkl_snd_stats *out) { unsigned char *p = (unsigned char *)out; unsigned i; for (i = 0; i < sizeof(*out); i++) p[i] = 0; }
void lkl_dev_gpu_wl_cursor_counts(lkl_u64 out[9]) { unsigned i; for (i = 0; i < 9; i++) out[i] = 0; }
void lkl_dev_gpu_stats(struct lkl_gpu_stats *out) { unsigned char *p = (unsigned char *)out; unsigned i; for (i = 0; i < sizeof(*out); i++) p[i] = 0; }
static unsigned char m_net_ipv4[4];
static int m_net_merge;
int lkl_net_init(const lkl_u8 ip[4], int merge) { T("netinit"); memcpy(m_net_ipv4, ip, 4); m_net_merge = merge; return m_net_init_err; }
int lkl_net_fini(void) { if (m_net_fini_busy > 0) { m_net_fini_busy--; return LKL_EBUSY; } T("nfini"); return 0; }
int lkl_net_halt_prepare(void) { return lkl_net_fini(); }
int lkl_net_port(int udp, unsigned port, int open) { (void)udp; (void)port; (void)open; return 0; }
static struct lkl_net_stats m_net_stats;
void lkl_net_stats(struct lkl_net_stats *o) { *o = m_net_stats; o->sockets_live = m_net_live; }
static int m_pinit_err, m_pfini_busy, m_pstart_err, m_pstart_dead;
static pthread_mutex_t fini_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fini_changed = PTHREAD_COND_INITIALIZER;
static int fini_hold, fini_entered, fini_release, fini_calls;
static struct lkl_proc_cfg m_pcfg;
static char m_pstart_path[300], m_pstart_args[200];
static unsigned m_task_total = 3;
int lkl_proc_init(const struct lkl_proc_cfg *c) { T("pinit"); m_pcfg = *c; return m_pinit_err; }
int lkl_proc_fini(void)
{
    pthread_mutex_lock(&fini_lock);
    fini_calls++;
    if (fini_hold) {
        fini_entered = 1;
        pthread_cond_broadcast(&fini_changed);
        while (!fini_release)
            pthread_cond_wait(&fini_changed, &fini_lock);
    }
    pthread_mutex_unlock(&fini_lock);
    if (m_pfini_busy > 0) { m_pfini_busy--; return LKL_EBUSY; }
    T("pfini");
    return 0;
}
void lkl_proc_wake_waiters(void) { T("pwake"); }
int lkl_proc_start_init(const char *path, const char *const argv[], const char *const envp[], int *le)
{
    int i; size_t n = 0;
    T("pstart");
    snprintf(m_pstart_path, sizeof(m_pstart_path), "%s", path);
    for (i = 0; argv[i]; i++) n += (size_t)snprintf(m_pstart_args + n, sizeof(m_pstart_args) - n, "A%s;", argv[i]);
    for (i = 0; envp[i]; i++) n += (size_t)snprintf(m_pstart_args + n, sizeof(m_pstart_args) - n, "E%s;", envp[i]);
    *le = m_pstart_err ? 2 : 0;
    if (m_pstart_dead) { m_is_dead = 1; m_dead_reason = LKL_HOST_DEAD_BUG; }
    return m_pstart_err;
}
int lkl_proc_spawn(lkl_u32 cf, struct lkl_ctl_spawn_args *a) { (void)cf; T("spawn"); a->out_pid = 42; a->out_linux_errno = a->argc; return 0; }
int lkl_proc_wait(lkl_u32 cf, struct lkl_ctl_wait_args *a) { (void)cf; T("wait"); a->out_pid = a->pid; a->out_status = 7 << 8; return a->options == 99 ? LKL_EINTR : 0; }
void lkl_proc_snapshot_core(struct lkl_snap_core *o) { T("snapc"); o->proc_live = 3; o->vec_syscalls = 1234; }
lkl_u32 lkl_proc_snapshot_tasks(struct lkl_snap_task *o, lkl_u32 max)
{
    lkl_u32 i;
    T("snapt");
    for (i = 0; i < max && i < m_task_total; i++) { memset(&o[i], 0, sizeof(o[i])); o[i].linux_pid = (int)(100 + i); o[i].utime_ns = 1000000ull * (i + 1); o[i].stime_ns = 500ull * (i + 1); }
    return m_task_total;
}
/* console / frame / launcher_run (core/console, core/frame, core/proc) */
static int m_console_up, m_console_init_err, m_frame_up, m_frame_init_err, m_frame_read_err;
static unsigned m_console_ops; static lkl_u32 m_console_last_flags;
static lkl_u32 m_prep_flags; static void *m_prep_child;
static struct lkl_frame_cfg m_frame_cfg;
int lkl_console_init(void) { T("cinit"); if (m_console_init_err) return m_console_init_err; m_console_up = 1; return 0; }
static int m_tty_attach;
int lkl_console_attach_tty(void) { m_tty_attach++; return 0; }
int lkl_console_fini(void) { if (m_console_up) { T("cfini"); m_console_up = 0; } return 0; }
int lkl_console_spawn_prepare(void *child, lkl_u32 flags) { T("cprep"); m_prep_child = child; m_prep_flags = flags; return 0; }
int lkl_console_op(lkl_u32 cf, struct lkl_ctl_console_args *a)
{
    (void)cf; if (!m_console_up) return LKL_ENXIO;
    T("cop"); m_console_ops++; m_console_last_flags = a->flags; a->out_len = a->buf_len / 2;
    return a->flags & LKL_CONSOLE_HUP_IN && !(a->flags & ~LKL_CONSOLE_HUP_IN) ? 0 : (a->buf_len == 77 ? LKL_EINTR : 0);
}
/* core/bridge: idle in every K1 scenario (no endpoint is ever added) */
int lkl_bridge_register(void) { return 0; }
int lkl_bridge_fini(void) { return 0; }
void lkl_bridge_stats_get(struct lkl_bridge_stats *o) { memset(o, 0, sizeof(*o)); }
int lkl_bridge_ctl(void *td, struct lkl_ctl_bridge_args *a) { (void)td; (void)a; return LKL_ENOSYS; }
int lkl_frame_init(const struct lkl_frame_cfg *cfg) { T("frinit"); m_frame_cfg = *cfg; if (m_frame_init_err) return m_frame_init_err; m_frame_up = 1; return 0; }
int lkl_frame_fini(void) { if (m_frame_up) { T("frfini"); m_frame_up = 0; } return 0; }
int lkl_frame_read(lkl_u32 cf, struct lkl_ctl_frame_read_args *a)
{
    (void)cf; T("frread"); a->out_width = 640; a->out_height = 480; a->out_len = 7;
    return m_frame_read_err;
}
static unsigned m_proc_live;
void lkl_proc_stats_get(struct lkl_proc_stats *o) { memset(o, 0, sizeof(*o)); o->live = m_proc_live; }
static int m_in_launcher;      /* a Linux task is bound to this thread */
int lkl_proc_launcher_run(int (*fn)(void *), void *arg)
{
    int r;

    T("lrun");
    m_in_launcher = 1; r = fn(arg); m_in_launcher = 0;
    return r;
}
int lkl_init(struct lkl_host_operations *ops) { (void)ops; T("linit"); return m_lkl_init_ret; }
int lkl_start_kernel(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m_cmdline, sizeof(m_cmdline), fmt, ap);
    va_end(ap);
#ifdef LKL_SMP
    CHECK_EQ(m_smp_host_registrations, 1);
#endif
    T("start");
    if (m_start_ret == 0) m_ram_wired = 1 << 20;
    return m_start_ret;
}
int lkl_select_ostree_boot(const char *bootlink)
{
    (void)bootlink;
    return 0;       /* the host fixture has no OSTree BLS entries */
}
int lkl_set_initrd(const void *data, unsigned long size)
{
    (void)data;
    (void)size;
    return 0;
}
int lkl_module_meta_install(void *unused)
{
    (void)unused;
    return 0;
}
/* with PID 1 up, a controller thread without a bound Linux task gets -EPERM from every Linux call (external mode) */
static long no_task_eperm(void) { return m_pcfg.host_ops != NULL && !m_in_launcher; }
long lkl_sys_halt(void) { T("halt"); if (no_task_eperm()) return -1; return m_halt_ret; }
void lkl_cleanup(void) { T("clean"); }
static int m_stale_armed;
void lkl_irq_lease_check_enable(_Bool on) { (void)on; }          /* kernel irq.c lease-owner check (test blobs) */
void lkl_sched_stale_check_enable(_Bool on) { m_stale_armed = on; }   /* kernel sched/core.c TASK_NEW check (test blobs) */
/* raw time fast path kernel entry points (vec_fast.c): never reached while the fast table is not enabled */
int lkl_external_task_fast_bind(void *t, struct lkl_fast_bind *o) { (void)t; (void)o; return -11; }
int lkl_external_task_fast_recheck(void *t) { (void)t; return -11; }
int lkl_external_task_fast_ident(void *t, unsigned int nr, unsigned long long *r) { (void)t; (void)nr; (void)r; return 1; }   /* identity table: never reached while it is not enabled */
void lkl_external_ident_enable(int on) { (void)on; }
int lkl_external_task_fast_futex_wake(void *t, unsigned long a, unsigned long long *r) { (void)t; (void)a; (void)r; return 1; }
int lkl_external_task_fast_futex_wait(void *t, unsigned long a) { (void)t; (void)a; return 1; }
int lkl_external_task_fast_yield(void *t) { (void)t; return 1; }
static int m_futex_enabled, m_futex_unavailable;
void lkl_external_futex_fast_enable(int on) { m_futex_enabled = on; }
int lkl_external_futex_fast_supported(void) { return !m_futex_unavailable; }
static unsigned m_entries_open, m_thread_dumps;
lkl_u32 lkl_host_entries_open(void) { return m_entries_open; }
void lkl_host_threads_dump(unsigned long base) { (void)base; m_thread_dumps++; }
void lkl_host_ram_stats(struct lkl_host_ram_stats *o) { o->alloc_ns = 1; o->max_ns = 2; o->calls = 3; o->slow = 4; }   /* snapshot core reports it without proc */
void lkl_bug(const char *fmt, ...) { (void)fmt; T("bug"); m_is_dead = 1; m_dead_reason = LKL_HOST_DEAD_BUG; }

/* tiny fake Linux: just enough of the syscalls test_k1.c issues */
static unsigned char fsfile[4096]; static long fslen; static long fspos;
static int sc_calls, sc_umount_root_busy, sc_umount_hard_fail, sc_eperm_all, sc_root_mounted;
static char sc_log[4096]; static int sc_mount_err = 0, sc_move_err = 0, sc_chroot_err = 0, sc_mkdir_err = 0; static const char *sc_mkdir_err_path = "";
static unsigned sc_swap_fail;
static unsigned char sc_swap_header[4096], sc_ext4_super[1024];
static lkl_u64 sc_device_bytes, sc_resize_target;
static int sc_resize_err;
static void sclog(const char *fmt, const char *a, const char *b)
{
    size_t n = strlen(sc_log);
    snprintf(sc_log + n, sizeof(sc_log) - n, fmt, a ? a : "", b ? b : "");
}
/* kernel/arch/lkl/kernel/storage.c: a ticket is answered after m_storage_polls looks */
static int m_storage_freeze = -1;
static int m_storage_polls, m_storage_err;
static char m_storage_log[64];          /* the unmounts seen when the last request came */
static lkl_u32 m_storage_want, m_storage_ticket, m_storage_kicked;
lkl_u32 lkl_storage_want(int freeze) { m_storage_want = (lkl_u32)freeze; return ++m_storage_ticket; }
long lkl_storage_kick(void)
{
    if (no_task_eperm()) return -1;
    m_storage_freeze = (int)m_storage_want;
    m_storage_kicked = m_storage_ticket;
    snprintf(m_storage_log, sizeof(m_storage_log), "%s", strstr(sc_log, "umount:/:") ? "after-root" : "");
    return 0;
}
int lkl_storage_answer(lkl_u32 ticket)
{
    if ((lkl_s32)(m_storage_kicked - ticket) < 0) return 1;
    return m_storage_polls-- > 0 ? 1 : m_storage_err;
}
long lkl_syscall(long no, long *p)
{
    if (no == 39 || no == 81 || sc_eperm_all) { if (no_task_eperm()) return -1; }
    sc_calls++;
    if (no == 33) sclog("mknod:%s;", (const char *)p[1], NULL);
    if (no == 40 && strcmp((const char *)p[1], "/root") == 0) sc_root_mounted = 1;
    if (no == 40 && sc_mount_err && strcmp((const char *)p[1], "/cfs") == 0)
        return sc_mount_err;
    if (no == 40) { sclog("mount:%s>%s", (const char *)p[0], (const char *)p[1]); sclog("%s%s", (const char *)p[2], p[3] & 1 ? ":ro" : ":rw"); if (p[3] & 2) sclog("S", NULL, NULL); if (p[3] & 4) sclog("D", NULL, NULL); if (p[3] & 8) sclog("X", NULL, NULL); if (p[3] & 8192) sclog("M", NULL, NULL); if (p[3] & 4096) sclog("B", NULL, NULL); if (p[3] & 16384) sclog("R", NULL, NULL); if (p[3] & 32) sclog("m", NULL, NULL); if (p[3] & (1 << 18)) sclog("P", NULL, NULL); if (p[4] && *(const char *)p[4]) sclog("{%s}", (const char *)p[4], NULL); sclog(";", NULL, NULL); if ((p[3] & 8192) && sc_move_err) return sc_move_err; if (sc_mount_err && strstr((const char *)p[1], "/root/mnt")) return sc_mount_err; }
    if (no == 49) sclog("chdir:%s;", (const char *)p[0], NULL);
    if (no == 51) { sclog("chroot:%s;", (const char *)p[0], NULL); if (sc_chroot_err) return sc_chroot_err; }
    switch (no) {
    case 34: sclog("mkdir:%s;", (const char *)p[1], NULL); if (sc_mkdir_err && strstr((const char *)p[1], sc_mkdir_err_path)) return sc_mkdir_err; return 0;   /* mkdirat */
    case 49: case 51: return 0;                /* chdir / chroot */
    case 39: {                                 /* umount2 */
        const char *path = (const char *)p[0];
        char tmp[96];
        snprintf(tmp, sizeof(tmp), "umount:%s:%ld;", path, p[1]);
        sclog("%s", tmp, NULL);
        if (strcmp(path, "/") == 0 && sc_umount_root_busy && p[1] == 0) return -16;
        if (strcmp(path, "/mnt") == 0 && sc_umount_hard_fail) return -5;
        return 0;
    }
    case 33:
        return sc_swap_fail == 1 && strcmp((const char *)p[1], "/dev/vdb") == 0 ? -5 : 0;
    case 40: return 0;                         /* mount */
    case 56: {                                 /* openat */
        const char *path = (const char *)p[1];
        if (strcmp(path, "/dev/vdb") == 0 && p[2] == 2) {
            sclog("swap-open:%s;", path, NULL);
            return sc_swap_fail == 2 ? -5 : 6;
        }
        if (sc_device_bytes && strcmp(path, "/dev/vda2") == 0 && p[2] == 0) return 7;
        if (sc_device_bytes && strcmp(path, "/root") == 0 && p[2] == 0 && strstr(sc_log, ">/rootext4:rw;")) return 8;
        if (strstr(path, "/dev")) { memcpy(fsfile, "254:0\n", 6); fslen = 6; fspos = 0; return 3; }
        if (strcmp(path, "/root/etc/os-release") == 0 && !sc_root_mounted) return -2;
        if (strcmp(path, "/root/etc/os-release") == 0) { fslen = (long)snprintf((char *)fsfile, sizeof(fsfile), "NAME=Ubuntu\n"); fspos = 0; return 4; }
        if (strncmp(path, "/scratch/", 9) == 0) { return 5; }
        return -2;
    }
    case 57:
        if (p[0] == 6) sclog("swap-close;", NULL, NULL);
        return 0;
    case 63: {
        long n = p[2];
        if (n > fslen - fspos)
            n = fslen - fspos;
        memcpy((void *)p[1], fsfile + fspos, (size_t)n);
        fspos += n;
        return n;
    }
    case 64: memcpy(fsfile, (void *)p[1], (size_t)p[2]); fslen = p[2]; return p[2];
    case 67:
        CHECK_EQ(p[0], 7); CHECK_EQ(p[2], 1024); CHECK_EQ(p[3], 1024);
        memcpy((void *)p[1], sc_ext4_super, sizeof(sc_ext4_super));
        return sizeof(sc_ext4_super);
    case 68:
        CHECK_EQ(p[0], 6); CHECK_EQ(p[2], 4096); CHECK_EQ(p[3], 0);
        sclog("swap-write;", NULL, NULL);
        memcpy(sc_swap_header, (const void *)p[1], sizeof(sc_swap_header));
        return sc_swap_fail == 3 ? 512 : sizeof(sc_swap_header);
    case 29:
        if (p[1] == 0x80081272UL) {
            CHECK_EQ(p[0], 7);
            *(lkl_u64 *)p[2] = sc_device_bytes;
            return 0;
        }
        CHECK_EQ(p[0], 8);
        CHECK_EQ(p[1], 0x40086610UL);
        sc_resize_target = *(lkl_u64 *)p[2];
        sclog("resize;", NULL, NULL);
        return sc_resize_err;
    case 82:
        if (p[0] == 6) {
            sclog("swap-fsync;", NULL, NULL);
            return sc_swap_fail == 4 ? -5 : 0;
        }
        return 0;
    case 224:
        CHECK_EQ(p[1], 0);
        sclog("swapon:%s;", (const char *)p[0], NULL);
        return sc_swap_fail == 5 ? -5 : 0;
    case 81: return 0;
    case 62: fspos = p[1]; return 0;
    case 80: { memset((void *)p[1], 0, 160); *(unsigned *)((char *)p[1] + 24) = 0100644; *(unsigned long long *)((char *)p[1] + 48) = (unsigned long long)fslen; return 0; }
    }
    return -38;
}

/* ---- helpers ----------------------------------------------------------------- */
static int ctlk(unsigned op, void *arg) { return lkl_blob_ctl(k1_td(), op, arg, LKL_CALL_KERNEL); }
static int g_mem_live;
static void *mock_mem_alloc(unsigned long n) { g_mem_live++; return calloc(1, n); }
static void mock_mem_free(void *p) { if (p) { g_mem_live--; free(p); } }
static void mocks_reset(void)
{
    trace[0] = 0;
    lkl_core_host_ops.thread_create = mock_thread_create; lkl_core_host_ops.thread_join = mock_thread_join;
    lkl_core_host_ops.thread_detach = mock_thread_detach; lkl_core_host_ops.time = mock_time;
    lkl_core_host_ops.mem_alloc = mock_mem_alloc; lkl_core_host_ops.mem_free = mock_mem_free;
    m_thread_ran = m_thread_creates = m_tty_attach = 0;
    m_halt_worker_defer = 0;
    m_ram_reserve_err = 0;
    m_dev_init_dead = 0; m_host_init_err = m_dev_init_err = m_add_err = m_lkl_init_ret = m_start_ret = m_halt_ret = 0;
    m_fini_err = m_entry_dead = m_is_dead = 0;
    m_pinit_err = m_pfini_busy = m_pstart_err = m_pstart_dead = 0; m_pstart_path[0] = m_pstart_args[0] = 0; m_task_total = 3; memset(&m_pcfg, 0, sizeof(m_pcfg));
    m_console_up = m_console_init_err = m_frame_up = m_frame_init_err = m_frame_read_err = 0; m_console_ops = 0; m_prep_flags = 0; m_prep_child = NULL; memset(&m_frame_cfg, 0, sizeof(m_frame_cfg));
    sc_log[0] = 0; sc_mount_err = sc_move_err = sc_chroot_err = sc_mkdir_err = 0; sc_mkdir_err_path = ""; sc_umount_root_busy = sc_umount_hard_fail = sc_eperm_all = 0; m_ringcat[0] = 0;
    sc_swap_fail = 0;
    memset(sc_swap_header, 0xff, sizeof(sc_swap_header));
    memset(sc_ext4_super, 0, sizeof(sc_ext4_super));
    sc_device_bytes = sc_resize_target = 0;
    sc_resize_err = 0;
    m_mm_reg_err = 0; m_mm_live = 0; m_net_init_err = 0; m_net_fini_busy = 0; m_net_live = 0; memset(&m_net_stats, 0, sizeof(m_net_stats));
    m_dead_reason = m_nkthread = m_nparked = m_nirq = 0; m_ram_wired = 0; m_ntask_stack = 0; m_stack_abandoned = 0; m_spares = m_spare_stops = 0;
    m_cmdline[0] = 0; m_ndisks_added = 0; m_stack_hw = 0; log_entries_left = 0;
    fslen = fspos = 0; sc_calls = 0;
    memset(m_disks, 0, sizeof(m_disks));
    m_ncpus = 1; m_cpu1_age = 0;
#ifdef LKL_SMP
    m_smp_host_registrations = 0;
#endif
}
void k1_mocks_init(void) { mocks_reset(); }
static struct lkl_ctl_boot_args good_boot(void)
{
    struct lkl_ctl_boot_args b;
    memset(&b, 0, sizeof(b));
    b.size = sizeof(b);
    b.ram_bytes = 256ull << 20;
    b.cmdline = "root=/dev/vda loglevel=7";
    b.ndisks = 2;
    b.disks[0].fd = 11; b.disks[0].flags = LKL_BOOT_F_DISK_RO; b.disks[0].size = 1 << 30;
    b.disks[1].fd = 12; b.disks[1].size = 64 << 20;
    return b;
}
static unsigned state_now(void)
{
    struct lkl_ctl_state_args s = { .size = sizeof(s) };
    return ctlk(LKL_CTL_STATE, &s) ? 99 : s.state;
}
static int has(const char *needle) { return strstr(trace, needle) != NULL; }

/* ---- tests ---------------------------------------------------------------------- */
static void test_boot_validation(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_halt_args h = { sizeof(h) };
    (void)h;

#define BAD_BOOT(stmt, err) do { k1_fresh(); mocks_reset(); b = good_boot(); stmt; \
        CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), err); CHECK_EQ(state_now(), LKL_STATE_BOOTING); \
        CHECK_EQ(lkl_keep.booted, 0); CHECK_EQ(lkl_keep.host_up, 0); CHECK_EQ(trace[0], 0); } while (0)
    BAD_BOOT(b.ram_bytes = (256ull << 20) + 4096, LKL_EINVAL);
    BAD_BOOT(b.ram_bytes = 0, LKL_EINVAL);
    BAD_BOOT(b.ram_bytes = 8ull << 20, LKL_EINVAL);
    BAD_BOOT(b.flags = 0x80000000u, LKL_EINVAL);
    BAD_BOOT(b.flags = LKL_BOOT_F_MOUNT_ROOT; b.root_disk = 2, LKL_EINVAL);                  /* no such disk */
    BAD_BOOT(b.flags = LKL_BOOT_F_MOUNT_ROOT; b.nmounts = 5, LKL_EINVAL);
    BAD_BOOT(b.flags = LKL_BOOT_F_MOUNT_ROOT; b.nmounts = 1; b.mounts = NULL, LKL_EINVAL);
    BAD_BOOT(b.flags = LKL_BOOT_F_EARLY_MOUNTS, LKL_EINVAL);                                 /* API mounts need MOUNT_ROOT */
    BAD_BOOT(b.nmounts = 1, LKL_EINVAL);                                                   /* mounts need MOUNT_ROOT */
    BAD_BOOT(b.ndisks = 9, LKL_EINVAL);
    BAD_BOOT(b.disks[1].flags = 0x80000000u, LKL_EINVAL); /* unknown per-disk flag */
    BAD_BOOT(b.netdev = 1; b.reserved_net_count = 1, LKL_EINVAL); /* stale port remap requests must not boot */
    BAD_BOOT(b.netdev = LKL_BOOT_NETDEV_MERGE_LOOPBACK, LKL_EINVAL);        /* a loopback to merge with, and no card */
    BAD_BOOT(b.netdev = 4 | LKL_BOOT_NETDEV_ON, LKL_EINVAL);
    BAD_BOOT(b.size = 8, LKL_EINVAL);
    BAD_BOOT(b.ncpus = LKL_BOOT_MAX_CPUS + 1, LKL_EINVAL);
#ifndef LKL_SMP
    BAD_BOOT(b.ncpus = 2, LKL_ENOTSUP);
#endif
#undef BAD_BOOT
    /* before INIT: ENXIO */
    mocks_reset();
    memset(&lkl_keep, 0, offsetof(struct lkl_keep, ctl_mem));
    b = good_boot();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_ENXIO);
    CHECK_EQ(lkl_keep.booted, 0);
}

static void test_boot_success(void)
{
    struct lkl_ctl_boot_args b = good_boot();
    struct lkl_ctl_state_args s = { .size = sizeof(s) };
    struct lkl_ctl_lifecycle_args lc;

    _Static_assert(sizeof(s) == 40 && offsetof(struct lkl_ctl_state_args, booted) == 24,
                   "STATE must retain its wire layout");
    k1_fresh(); mocks_reset();
    s.booted = 2;
    CHECK_EQ(ctlk(LKL_CTL_STATE, &s), 0);
    CHECK_EQ(s.booted, 0);
    b.size = offsetof(struct lkl_ctl_boot_args, ncpus);    /* a v1 BOOT payload without the optional CPU count */
    b.ncpus = 2;                                         /* beyond the caller's size and must not be read */
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(strcmp(trace, "hinit,cinit,dinit,dadd,dadd,linit,mm,start,") == 0);
    CHECK(strcmp(m_cmdline, "mem=262144K lkl_vcpus=2 console=ttyLKL0 root=/dev/vda loglevel=7") == 0);
    CHECK_EQ(m_ndisks_added, 2);
    CHECK_EQ(m_disks[0].fd, 11);
    CHECK_EQ(m_disks[0].flags, LKL_BOOT_F_DISK_RO);
    CHECK_EQ(m_disks[1].fd, 12);
    CHECK(!has("BADTD"));
    CHECK_EQ(ctlk(LKL_CTL_STATE, &s), 0);
    CHECK_EQ(s.state, LKL_STATE_RUNNING);
    CHECK_EQ(s.boot_generation, 1);
    CHECK_EQ(s.booted, 1);
    CHECK_EQ(m_stale_armed, 1);                                   /* the TASK_NEW stale-entity counter is armed by BOOT (test blobs) */
    CHECK_EQ(lkl_keep.host_up, 1);
    CHECK_EQ(lkl_keep.dev_up, 1);
    CHECK_EQ(lkl_keep.inflight, 0);
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_EBUSY);                 /* second BOOT */
    CHECK_EQ(state_now(), LKL_STATE_RUNNING);

    /* LIFECYCLE reports host counters; RUNNING is not unloadable */
    m_nkthread = 3; m_ram_wired = 4096; m_nirq = 2;
    memset(&lc, 0, sizeof(lc)); lc.size = sizeof(lc);
    CHECK_EQ(ctlk(LKL_CTL_LIFECYCLE, &lc), 0);
    CHECK_EQ(lc.nkthread, 3);
    CHECK_EQ(lc.nupcall, 2);
    CHECK_EQ(lc.mem_wired_bytes, 4096);
    CHECK_EQ(lc.unload_ok, 0);
    m_mm_live = 2;                                               /* endpoint vmspaces still projected */
    memset(&lc, 0, sizeof(lc)); lc.size = sizeof(lc);
    CHECK_EQ(ctlk(LKL_CTL_LIFECYCLE, &lc), 0);
    CHECK_EQ(lc.nproc_vec, 2);
}

extern int lkl_test_boot_needs_prepare;
/* LKL_CTL_PREPARE: the host layer in the caller's context, BOOT adopts it (the PS5 rule: the BOOT caller never creates the kproc); HALT of a prepared, unbooted core finalises it */
static void test_prepare(void)
{
    struct lkl_ctl_prepare_args pa = { .size = sizeof(pa) };
    struct lkl_ctl_boot_args b = good_boot();
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_state_args s = { .size = sizeof(s) };
    struct lkl_ctl_snapshot_args sn = { .size = sizeof(sn), .kind = LKL_SNAP_LEASE,
        .reserved = { LKL_SNAPF_LEASE_CPUS, 0 } };
    lkl_u32 hdr[2] = { 0, 0 };
#ifdef LKL_SMP
    struct lkl_snap_lease_with_bind full;
    struct lkl_snap_lease *lease = &full.lease;
#else
    struct lkl_snap_lease storage;
    struct lkl_snap_lease *lease = &storage;
#endif
    struct lkl_snap_census census;

    k1_fresh(); mocks_reset();
    CHECK_EQ(ctlk(LKL_CTL_PREPARE, &pa), 0);
    CHECK(strcmp(trace, "hinit,") == 0);
    CHECK_EQ(lkl_keep.host_up, 1);
    CHECK_EQ(lkl_keep.prepared, 1);
    CHECK_EQ(lkl_keep.booted, 0);                                 /* the claim is BOOT's */
    CHECK_EQ(state_now(), LKL_STATE_BOOTING);
    /* The frontend probes v3 using only two words after PREPARE. Neither the
     * lease nor the census may enter Linux before BOOT installs lkl_ops. */
    sn.buf = hdr; sn.buf_len = sizeof(hdr);
    m_peek_calls = 0; m_census_calls = 0; m_ctl_budget_seen = ~0u;
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(hdr[1], LKL_SNAP_LEASE_VERSION);
#ifdef LKL_SMP
    CHECK_EQ(hdr[0], offsetof(struct lkl_snap_lease_with_bind, cpus_ext));
#else
    CHECK_EQ(hdr[0], offsetof(struct lkl_snap_lease, cpu_acct));
#endif
    CHECK_EQ(sn.out_len, hdr[0]);
#ifdef LKL_SMP
    CHECK(sn.out_len > offsetof(struct lkl_snap_lease, cpu_acct));
#else
    CHECK_EQ(sn.out_len, offsetof(struct lkl_snap_lease, cpu_acct));
#endif
    CHECK_EQ(m_peek_calls, 0); CHECK_EQ(m_ctl_budget_seen, ~0u);
#ifdef LKL_SMP
    memset(&full, 0xaa, sizeof(full)); sn.buf_len = sizeof(full);
#else
    memset(&storage, 0xaa, sizeof(storage)); sn.buf_len = sizeof(storage);
#endif
    sn.buf = lease;
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(lease->state, LKL_STATE_BOOTING); CHECK_EQ(lease->owner, 0);
    CHECK_EQ(lease->holds_total, 0); CHECK_EQ(lease->ncpus, 0);
#ifdef LKL_SMP
    CHECK_EQ(full.bind.binds, 0); CHECK_EQ(full.lease.cpu_acct[0].holds, 0);
#endif
    CHECK_EQ(m_peek_calls, 0); CHECK_EQ(m_ctl_budget_seen, ~0u);
    sn.kind = LKL_SNAP_CENSUS; sn.buf = &census; sn.buf_len = sizeof(census);
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(census.state, LKL_STATE_BOOTING); CHECK_EQ(census.count, 0);
    CHECK_EQ(census.valid, 0); CHECK_EQ(m_census_calls, 0);
    CHECK_EQ(ctlk(LKL_CTL_PREPARE, &pa), LKL_EBUSY);              /* once */
    trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);                          /* adopts: no second host init */
    CHECK(strstr(trace, "hinit") == NULL);
    CHECK(strncmp(trace, "cinit,dinit,", 12) == 0);
    CHECK_EQ(state_now(), LKL_STATE_RUNNING);
    CHECK_EQ(ctlk(LKL_CTL_PREPARE, &pa), LKL_EBUSY);              /* not after BOOT */

    /* argument checks */
    k1_fresh(); mocks_reset();
    pa.size = 8;
    CHECK_EQ(ctlk(LKL_CTL_PREPARE, &pa), LKL_EINVAL);
    pa.size = sizeof(pa); pa.flags = 0x80;
    CHECK_EQ(ctlk(LKL_CTL_PREPARE, &pa), LKL_EINVAL);
    pa.flags = 0; pa.reserved = 1;
    CHECK_EQ(ctlk(LKL_CTL_PREPARE, &pa), LKL_EINVAL);
    CHECK_EQ(lkl_keep.host_up, 0);
    CHECK_EQ(lkl_keep.booted, 0);
    pa.reserved = 0;
    memset(&lkl_keep, 0, offsetof(struct lkl_keep, ctl_mem));     /* before INIT */
    CHECK_EQ(ctlk(LKL_CTL_PREPARE, &pa), LKL_ENXIO);

    /* a host init that fails leaves nothing prepared and the claim free */
    k1_fresh(); mocks_reset();
    m_host_init_err = LKL_ENOMEM;
    CHECK_EQ(ctlk(LKL_CTL_PREPARE, &pa), LKL_ENOMEM);
    CHECK_EQ(lkl_keep.prepared, 0);
    CHECK_EQ(lkl_keep.host_up, 0);
    CHECK_EQ(lkl_keep.booted, 0);
    m_host_init_err = 0;
    CHECK_EQ(ctlk(LKL_CTL_PREPARE, &pa), 0);

    /* FINI's HALT of the prepared, unbooted core: the host layer is finalised, HALTED */
    m_nkthread = 0;
    h.flags = LKL_HALT_F_FINALISE;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(state_now(), LKL_STATE_HALTED);
    CHECK_EQ(lkl_keep.host_up, 0);
    sn.kind = LKL_SNAP_LEASE; sn.buf = hdr; sn.buf_len = sizeof(hdr);
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(hdr[1], LKL_SNAP_LEASE_VERSION); CHECK_EQ(sn.out_len, hdr[0]);
    CHECK_EQ(m_peek_calls, 0);
    CHECK_EQ(lkl_keep.prepared, 0);
    CHECK_EQ(ctlk(LKL_CTL_STATE, &s), 0);

    /* the PS5 policy: BOOT without PREPARE is ENXIO and creates nothing; with it BOOT works */
    k1_fresh(); mocks_reset();
    lkl_test_boot_needs_prepare = 1;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_ENXIO);
    CHECK_EQ(lkl_keep.booted, 0);
    CHECK_EQ(lkl_keep.host_up, 0);
    CHECK(strstr(trace, "hinit") == NULL);
    CHECK_EQ(ctlk(LKL_CTL_PREPARE, &pa), 0);
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK_EQ(state_now(), LKL_STATE_RUNNING);
    lkl_test_boot_needs_prepare = -1;
}

static int t_boot_blocked;                                      /* the target's BOOT veto (PS5: a half-finalized core after a FINI that removed its routes and did not seal) */
int lkl_target_boot_blocked(void) { return t_boot_blocked; }
/* A controller that never booted (donation / attach failed) halts the core on its way out; the core stays prepared and bootable (FINI finalises it: test_prepare). */
static void test_halt_unbooted_ready(void)
{
    struct lkl_ctl_prepare_args pa = { .size = sizeof(pa) };
    struct lkl_ctl_boot_args b = good_boot();
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };

    k1_fresh(); mocks_reset();
    lkl_test_boot_needs_prepare = 1;
    CHECK_EQ(ctlk(LKL_CTL_PREPARE, &pa), 0);
    trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(state_now(), LKL_STATE_BOOTING);                    /* unchanged */
    CHECK_EQ(lkl_keep.host_up, 1);
    CHECK_EQ(lkl_keep.prepared, 1);
    CHECK_EQ(lkl_keep.booted, 0);
    CHECK(strstr(trace, "hfini") == NULL);                       /* the host layer was not finalised */
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);                         /* idempotent */
    CHECK_EQ(state_now(), LKL_STATE_BOOTING);
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);                         /* the next controller boots without a re-prepare */
    CHECK_EQ(state_now(), LKL_STATE_RUNNING);
    __atomic_store_n(&lkl_host_gpu_guest_bytes, 16384, __ATOMIC_SEQ_CST);   /* the GPU server may still map a guest page: HALT keeps the guest's RAM, every HALT asks again */
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), LKL_EBUSY);
    CHECK(state_now() != LKL_STATE_HALTED);
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), LKL_EBUSY);
    __atomic_store_n(&lkl_host_gpu_guest_bytes, 0, __ATOMIC_SEQ_CST);       /* the server's proof came: the next HALT goes through */
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);                         /* (the refused HALT already declared the core dead: it stays DEAD until RESET) */
    CHECK_EQ(state_now(), LKL_STATE_DEAD);

    /* FINI (LKL_HALT_F_FINALISE) finalises a prepared, never-booted core: the host layer goes, HALTED */
    k1_fresh(); mocks_reset();
    lkl_test_boot_needs_prepare = 1;
    CHECK_EQ(ctlk(LKL_CTL_PREPARE, &pa), 0);
    {
        struct lkl_ctl_halt_args hf = { sizeof(hf), LKL_HALT_F_FINALISE, 50, 0 };

        m_nkthread = 0;
        CHECK_EQ(ctlk(LKL_CTL_HALT, &hf), 0);
        CHECK_EQ(state_now(), LKL_STATE_HALTED);
        CHECK_EQ(lkl_keep.host_up, 0);
        CHECK_EQ(lkl_keep.prepared, 0);
    }
    /* ... with the host layer's parked spare kthreads still there (the anchor + the refill thread + 12 spares): the teardown stops the pool before its kthread
     * wait, so the FINI of a never-booted core does not refuse after the whole bound (collector pf95b: `teardown refused kthreads a=14`, FINI EBUSY after 3.07 s) */
    k1_fresh(); mocks_reset();
    lkl_test_boot_needs_prepare = 1;
    CHECK_EQ(ctlk(LKL_CTL_PREPARE, &pa), 0);
    {
        struct lkl_ctl_halt_args hf = { sizeof(hf), LKL_HALT_F_FINALISE, 50, 0 };

        m_spares = 13;
        m_nkthread = 1 + m_spares;
        CHECK_EQ(ctlk(LKL_CTL_HALT, &hf), 0);
        CHECK_EQ(state_now(), LKL_STATE_HALTED);
        CHECK_EQ(lkl_keep.host_up, 0);
        CHECK_EQ(m_spare_stops, 1);
    }

    /* BOOT refuses a half-finalized core (the target veto) instead of running: ENXIO, the claim is released, nothing created; once the veto is gone BOOT works */
    k1_fresh(); mocks_reset();
    lkl_test_boot_needs_prepare = 1;
    CHECK_EQ(ctlk(LKL_CTL_PREPARE, &pa), 0);
    t_boot_blocked = 1;
    trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_ENXIO);
    CHECK_EQ(lkl_keep.booted, 0);
    CHECK_EQ(state_now(), LKL_STATE_BOOTING);
    CHECK(strstr(trace, "cinit") == NULL && strstr(trace, "dinit") == NULL);
    t_boot_blocked = 0;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK_EQ(state_now(), LKL_STATE_RUNNING);

    /* an INIT-only core (never prepared) behaves the same */
    k1_fresh(); mocks_reset();
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(state_now(), LKL_STATE_BOOTING);
    lkl_test_boot_needs_prepare = -1;
}

static void test_cmdline_console_warning(void)
{
    struct lkl_ctl_boot_args b = good_boot();

    k1_fresh(); mocks_reset();
    b.cmdline = "loglevel=7 console=ttyLKL0 quiet";
    m_warned = 0;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(strcmp(m_cmdline, "mem=262144K lkl_vcpus=2 loglevel=7 console=ttyLKL0 quiet") == 0);
    CHECK(!m_warned);
    k1_fresh(); mocks_reset(); b = good_boot(); b.cmdline = "foo=console=x"; m_warned = 0;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(!m_warned);
    CHECK(strcmp(m_cmdline, "mem=262144K lkl_vcpus=2 console=ttyLKL0 foo=console=x") == 0);
    /* Existing console=lkl_console callers still select the ring; the kernel only sees ttyLKL0. */
    k1_fresh(); mocks_reset(); b = good_boot(); b.cmdline = "console=tty0 console=lkl_console quiet"; m_warned = 0;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(!m_warned);
    CHECK(strcmp(m_cmdline, "mem=262144K lkl_vcpus=2 console=tty0 console=ttyLKL0 quiet") == 0);
    k1_fresh(); mocks_reset(); b = good_boot(); b.cmdline = "console=lkl_console,115200"; m_warned = 0;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(!m_warned);
    CHECK(strcmp(m_cmdline, "mem=262144K lkl_vcpus=2 console=ttyLKL0,115200") == 0);
    k1_fresh(); mocks_reset(); b = good_boot(); b.cmdline = "console=lkl_consolex console=tty0"; m_warned = 0;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(m_warned);
}

static void test_k6_shutdown_events(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    static const struct lkl_boot_mount mounts[2] = {
        { 1, 0, "ext4", "/mnt", NULL }, { 1, LKL_BOOT_MOUNT_F_NOSUID, "vfat", "/var/lib/seed", NULL } };
    const char *a, *c, *d;

    /* HALT releases what BOOT mounted: sync, extras in reverse order, then the root; events in the ring */
    k1_fresh(); mocks_reset(); b = good_boot();
    b.flags = LKL_BOOT_F_MOUNT_ROOT; b.mounts = mounts; b.nmounts = 2; b.init_path = "/sbin/init"; b.netdev = 1;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_nkthread = 1; m_net_stats.created = 5; m_net_stats.accepted = 2; m_net_stats.closed = 5;
    m_net_stats.sent_bytes = 1000; m_net_stats.received_bytes = 2000; m_net_live = 0;
    sc_log[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    a = strstr(sc_log, "umount:/var/lib/seed:0;");
    c = strstr(sc_log, "umount:/mnt:0;");
    d = strstr(sc_log, "umount:/:");
    CHECK(a && c && d && a < c && c < d);
    CHECK(strstr(sc_log, "umount:/proc") == NULL && strstr(sc_log, "umount:/dev") == NULL);   /* only the core's own mounts */
    CHECK(strstr(m_ringcat, "{\"event\":\"core_sync\",\"result\":0}") != NULL);
    CHECK(strstr(m_ringcat, "{\"event\":\"core_mount_cleanup\",\"target\":\"/mnt\",\"initial_result\":0,\"flags\":0,\"result\":0}") != NULL);
    CHECK(strstr(m_ringcat, "\"event\":\"core_net_stats\",\"created\":5,\"accepted\":2,\"closed\":5,\"sent_bytes\":1000,\"received_bytes\":2000,\"sockets_live_at_halt\":0}") != NULL);
    CHECK(strstr(m_ringcat, "{\"event\":\"core_halt\",\"result\":0,\"teardown\":0,\"linux_halted\":0}") != NULL);   /* processes alive: Linux drained, not halted */
    CHECK(strstr(trace, "halt,") == NULL || strstr(trace, "pwake,lrun,dnu") != NULL);
    CHECK(strstr(m_ringcat, "ubuntu_") == NULL);                       /* no legacy runtime event names */
    CHECK(strstr(m_ringcat, "core_sync") < strstr(m_ringcat, "core_net_stats"));
    CHECK(strstr(m_ringcat, "core_net_stats") < strstr(m_ringcat, "core_halt"));
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* busy root: lazy detach recorded with both statuses; a hard failure is reported but the halt completes */
    k1_fresh(); mocks_reset(); b = good_boot();
    b.flags = LKL_BOOT_F_MOUNT_ROOT; b.mounts = mounts; b.nmounts = 1; b.init_path = "/sbin/init";
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_nkthread = 1; sc_umount_root_busy = 1; sc_umount_hard_fail = 1;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK(strstr(sc_log, "umount:/:0;umount:/:2;") != NULL);
    CHECK(strstr(m_ringcat, "\"target\":\"/\",\"initial_result\":-16,\"flags\":2,\"result\":0}") != NULL);
    CHECK(strstr(m_ringcat, "\"target\":\"/mnt\",\"initial_result\":-5,\"flags\":0,\"result\":-5}") != NULL);
    CHECK(strstr(m_ringcat, "core_net_stats") == NULL);                /* no network card */
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* no root mounted by BOOT (bare K1 boot): no unmount calls, still the closing event */
    k1_fresh(); mocks_reset(); b = good_boot();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_nkthread = 1; sc_log[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK(strstr(sc_log, "umount") == NULL);
    CHECK(strstr(m_ringcat, "core_mount_cleanup") == NULL);
    CHECK(strstr(m_ringcat, "{\"event\":\"core_halt\",\"result\":0,\"teardown\":0,\"linux_halted\":1}") != NULL);   /* bare boot: Linux halted normally */
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
}

/* HALT with processes alive does not run the Linux halt, it declares the core dead so the endpoint threads unwind.  A Linux worker that is
 * still running while that happens walks the hrtimer queue through the endpoints' freed stacks (K7 k7rc1 K5 network-package-11: vm_fault in
 * enqueue_hrtimer during `lklctl halt`).  The real lkl_core_halt runs against a worker that is inside Linux. */
static void hm_start(pthread_t *w)
{
    int spins;

    hm_ep_node.next = NULL; hm_ep_node.expires = 1; hm_tree = &hm_ep_node;
    hm.shut = 0; hm.stuck = 0; hm.uaf = 0; hm.iterations = 0; hm.stack_freed = 0; hm.model = 1;
    CHECK_EQ(pthread_create(w, NULL, hm_worker, NULL), 0);
    for (spins = 0; spins < 2000 && __atomic_load_n(&hm.iterations, __ATOMIC_SEQ_CST) < 5; spins++)
        usleep(500);                                                /* the worker is running Linux before HALT starts */
    CHECK(__atomic_load_n(&hm.iterations, __ATOMIC_SEQ_CST) >= 5);
}
static void hm_stop(pthread_t w)
{
    __atomic_store_n(&hm.stuck, 0, __ATOMIC_SEQ_CST);
    pthread_mutex_lock(&hm.lease); hm.shut = 1; pthread_mutex_unlock(&hm.lease);
    pthread_join(w, NULL);
    hm.model = 0; hm_tree = NULL;
}
static void test_storage(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    struct lkl_ctl_storage_args s = { sizeof(s), LKL_STORAGE_SYNC, 1000, 0 };
    unsigned long long started;
    int creates;

    k1_fresh(); mocks_reset();
    CHECK_EQ(ctlk(LKL_CTL_STORAGE, &s), LKL_ENXIO);                     /* no guest */
    b = good_boot();
    b.flags = LKL_BOOT_F_MOUNT_ROOT; b.init_path = "/sbin/init";
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);

    m_storage_polls = 3;
    CHECK_EQ(ctlk(LKL_CTL_STORAGE, &s), 0);
    CHECK_EQ(m_storage_freeze, 0);
    CHECK(m_storage_polls < 0);                                         /* waited for the answer */
    s.cmd = LKL_STORAGE_FREEZE; m_gpu_open = 3; memset(m_gpu_hold_log, 0, sizeof(m_gpu_hold_log));
    CHECK_EQ(ctlk(LKL_CTL_STORAGE, &s), 0);
    CHECK_EQ(m_storage_freeze, 1);
    CHECK(strcmp(m_gpu_hold_log, "F1S1") == 0 && m_gpu_open < 0);       /* the drawing ends after the disks, and its work is waited for */
    s.cmd = LKL_STORAGE_SYNC;
    CHECK_EQ(ctlk(LKL_CTL_STORAGE, &s), 0);
    CHECK(strcmp(m_gpu_hold_log, "F1S1G1") == 0);                       /* it goes on before the disks do */
    s.cmd = LKL_STORAGE_FREEZE; memset(m_gpu_hold_log, 0, sizeof(m_gpu_hold_log));
    s.timeout_ms = 0; m_storage_polls = 1000;                           /* only started */
    CHECK_EQ(ctlk(LKL_CTL_STORAGE, &s), LKL_EBUSY);
    CHECK(m_gpu_hold_log[0] == 0);                                      /* the disks still need the guest: nothing is held */
    s.timeout_ms = 60; m_storage_polls = 0; m_storage_err = -5; m_gpu_open = 1 << 30;
    CHECK_EQ(ctlk(LKL_CTL_STORAGE, &s), LKL_EIO);
    CHECK(strcmp(m_gpu_hold_log, "F1S1") == 0 && m_gpu_open > 0);  /* work that does not end keeps nobody longer than the caller's time */
    m_gpu_open = 0; s.timeout_ms = 1000;
    m_storage_err = 0; s.cmd = 3;
    CHECK_EQ(ctlk(LKL_CTL_STORAGE, &s), LKL_EINVAL);

    /* a sync that cannot reach Linux yet: the caller gets away in time, a freeze that follows does not pile up a second thread and is carried along
     * by the first, teardown keeps the core for that thread */
    s.cmd = LKL_STORAGE_SYNC; s.timeout_ms = 60; m_storage_freeze = -1;
    m_halt_worker_defer = 1; m_def_fn = NULL;
    started = mock_time();
    CHECK_EQ(ctlk(LKL_CTL_STORAGE, &s), LKL_EBUSY);
    creates = m_thread_creates;
    s.cmd = LKL_STORAGE_FREEZE;
    CHECK_EQ(ctlk(LKL_CTL_STORAGE, &s), LKL_EBUSY);
    CHECK_EQ(m_thread_creates, creates);
    CHECK(mock_time() - started < 1000000000ull);
    CHECK_EQ(m_storage_freeze, -1);
    m_halt_worker_defer = 0;
    CHECK(m_def_fn != NULL);
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), LKL_EBUSY);
    m_def_fn(m_def_arg);
    CHECK_EQ(m_storage_freeze, 1);
    CHECK_EQ(m_storage_kicked, m_storage_ticket);
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(ctlk(LKL_CTL_STORAGE, &s), LKL_ENXIO);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* HALT of a guest that still runs freezes what is left after the unmounts */
    k1_fresh(); mocks_reset(); b = good_boot();
    b.flags = LKL_BOOT_F_MOUNT_ROOT; b.init_path = "/sbin/init";
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_nkthread = 1; m_storage_freeze = -1;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(m_storage_freeze, 1);
    CHECK(strcmp(m_storage_log, "after-root") == 0);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
}

static void test_halt_bounded(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    struct lkl_ctl_state_args st;
    int creates;

    /* A healthy HALT finishes even while an unrelated sampler is deferred. */
    k1_fresh(); mocks_reset(); b = good_boot();
    b.flags = LKL_BOOT_F_MOUNT_ROOT; b.init_path = "/sbin/init";
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_defer_thread = 1; m_def_fn = NULL; creates = m_thread_creates;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(m_thread_creates, creates + 2);                  /* HALT body and device finalizer */
    CHECK(m_def_fn == NULL);
    CHECK(strstr(m_ringcat, "core_halt_timeout") == NULL);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    m_defer_thread = 0;

    /* A stuck body times out without returning its resources; RESET waits for the worker to leave. */
    k1_fresh(); mocks_reset(); b = good_boot();
    b.flags = LKL_BOOT_F_MOUNT_ROOT; b.init_path = "/sbin/init";
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_defer_thread = 1; m_halt_worker_defer = 1; m_def_fn = NULL;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), LKL_EOWNERDEAD);
    CHECK(m_def_fn != NULL);
    CHECK(strstr(m_ringcat, "{\"event\":\"core_halt_timeout\",\"timeout_ms\":60000}") != NULL);
    memset(&st, 0, sizeof(st)); st.size = sizeof(st);
    CHECK_EQ(ctlk(LKL_CTL_STATE, &st), 0);
    CHECK_EQ(st.state, LKL_STATE_DEAD);
    CHECK_EQ(st.dead_reason, LKL_HOST_DEAD_INTERNAL);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), LKL_EBUSY);
    m_halt_worker_defer = 0; m_defer_thread = 0;
    m_def_fn(m_def_arg);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
}

static void test_halt_quiesces_linux(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    struct lkl_ctl_state_args st;
    pthread_t w;
    const char *q, *d;

    /* (a) a worker is inside Linux when HALT starts: the endpoints unwind only after it left, and it touches no freed endpoint memory */
    k1_fresh(); mocks_reset(); b = good_boot();
    b.flags = LKL_BOOT_F_MOUNT_ROOT; b.init_path = "/sbin/init";
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_nkthread = 1;
    hm_start(&w);
    trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    q = strstr(trace, "quiesce,");
    d = strstr(trace, "dnu,");
    CHECK(q != NULL && d != NULL && q < d);                         /* Linux is stopped before the endpoints may unwind */
    CHECK_EQ(__atomic_load_n(&hm.uaf, __ATOMIC_SEQ_CST), 0);        /* and the worker never read a freed endpoint stack */
    CHECK(strstr(m_ringcat, "{\"event\":\"core_quiesce\",\"result\":0,\"waited_ms\":") != NULL);
    hm_stop(w);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* (b) the worker never leaves Linux: HALT does not unwind under it silently; the core ends DEAD with the quiesce failure in the ring */
    k1_fresh(); mocks_reset(); b = good_boot();
    b.flags = LKL_BOOT_F_MOUNT_ROOT; b.init_path = "/sbin/init";
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_nkthread = 1;
    hm_start(&w);
    __atomic_store_n(&hm.stuck, 1, __ATOMIC_SEQ_CST);
    usleep(5000);                                                   /* the worker is now wedged holding the lease */
    trace[0] = 0;
    CHECK(ctlk(LKL_CTL_HALT, &h) != 0);
    CHECK(strstr(m_ringcat, "{\"event\":\"core_quiesce\",\"result\":-16,\"waited_ms\":") != NULL);
    CHECK_EQ(__atomic_load_n(&hm.uaf, __ATOMIC_SEQ_CST), 0);        /* nothing freed under a thread that is still inside Linux */
    memset(&st, 0, sizeof(st)); st.size = sizeof(st);
    CHECK_EQ(ctlk(LKL_CTL_STATE, &st), 0);
    CHECK_EQ(st.state, LKL_STATE_DEAD);
    CHECK_EQ(st.dead_reason, LKL_HOST_DEAD_INTERNAL);
    hm_stop(w);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* (c) no worker: quiesce is immediate and still precedes the unwind */
    k1_fresh(); mocks_reset(); b = good_boot();
    b.flags = LKL_BOOT_F_MOUNT_ROOT; b.init_path = "/sbin/init";
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_nkthread = 1;
    trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    q = strstr(trace, "quiesce,");
    d = strstr(trace, "dnu,");
    CHECK(q != NULL && d != NULL && q < d);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
}

#include "vec_internal.h"
struct k6_race_ctx { unsigned char *td; struct lkl_ktask *kt; volatile int stop; };
static void *k6_sampler_thread(void *arg)
{
    struct k6_race_ctx *c = arg;

    while (!c->stop)
        vec_note_user_time(c->td, c->kt);
    return NULL;
}
static void test_k6_user_time(void)
{
    struct lkl_kabi saved = lkl_core_kabi;
    struct lkl_ktask kt;
    unsigned char td[64];
    unsigned *uticks = (unsigned *)(td + 16);

    memset(&kt, 0, sizeof(kt)); memset(td, 0, sizeof(td));
    /* feature off: ABSENT offset, or no tick length, never notes anything */
    lkl_core_kabi.thread_td_uticks = LKL_KABI_ABSENT; lkl_core_kabi.k_UTICK_NS = 7874016;
    CHECK_EQ(vec_user_time_due(td, &kt), 0);
    *uticks = 5; m_noted_ns = 0; m_noted_calls = 0;
    vec_note_user_time(td, &kt); *uticks = 9; vec_note_user_time(td, &kt);
    CHECK_EQ(m_noted_calls, 0); CHECK_EQ(kt.reserved[0], 0);
    lkl_core_kabi.thread_td_uticks = 16; lkl_core_kabi.k_UTICK_NS = 0;
    CHECK_EQ(vec_user_time_due(td, &kt), 0);
    vec_note_user_time(td, &kt); CHECK_EQ(m_noted_calls, 0);
    /* on: the first entry only takes the baseline; later entries note (delta * tick) */
    lkl_core_kabi.k_UTICK_NS = 7874016;
    lkl_core_kabi.thread_td_oncpu = 20;
    *(unsigned *)(td + 20) = 1;
    CHECK_EQ(vec_user_time_due(td, &kt), 1);                                    /* first fast syscall must let ordinary entry establish the baseline */
    *uticks = 100; vec_note_user_time(td, &kt); CHECK_EQ(m_noted_calls, 0);
    CHECK_EQ((unsigned)kt.reserved[0], 100u); CHECK_EQ(vec_user_time_due(td, &kt), 0);
    *uticks = 103; vec_note_user_time(td, &kt); CHECK_EQ(m_noted_calls, 1); CHECK_EQ(m_noted_ns, 3ull * 7874016);
    CHECK_EQ(m_noted_cpu, lkl_vec_host_vcpu(td));
    vec_note_user_time(td, &kt); CHECK_EQ(m_noted_ns, 3ull * 7874016);          /* no ticks since: noted 0 (adds nothing) */
    kt.reserved[0] = ((unsigned long long)1 << 32) | 0xfffffffeu;               /* u32 counter wrap is a plain forward delta */
    *uticks = 2; m_noted_ns = 0; vec_note_user_time(td, &kt); CHECK_EQ(m_noted_ns, 4ull * 7874016);
    *uticks = 1; m_noted_ns = 0; vec_note_user_time(td, &kt); CHECK_EQ(m_noted_ns, 0);       /* a reading older than the baseline (a racing sampler read earlier) notes nothing ... */
    CHECK_EQ((unsigned)kt.reserved[0], 2u);                                                  /* ... and never moves the baseline backwards */
    CHECK_EQ(vec_user_time_due(td, &kt), 0);
    *uticks = 3; CHECK_EQ(vec_user_time_due(td, &kt), 1);

    /* the kernel's cputime poll samples through the registered ktask of the owner thread, for its own handle only */
    {
        void *handle = (void *)0x1234, *other = (void *)0x5678;

        lkl_core_kabi.thread_td_emuldata = 32;
        lkl_core_kabi.thread_td_tid = 40;
        lkl_core_kabi.proc_p_pid = 44;
        *(unsigned *)(td + 40) = 12;
        kt.handle = handle;
        *(void **)(td + 32) = &kt;
        CHECK_EQ(lkl_vec_ktask_register(&kt), 0);
        lkl_vec_ktask_set_native(&kt, td, td);
        m_noted_ns = 0; *uticks = 6;
        lkl_vec_sample_user_time((unsigned long)td, other); CHECK_EQ(m_noted_ns, 0);          /* another task's handle: refused */
        lkl_vec_sample_user_time((unsigned long)td, handle); CHECK_EQ(m_noted_ns, 4ull * 7874016);   /* 2 -> 6 */
        vec_note_user_time(td, &kt); CHECK_EQ(m_noted_ns, 4ull * 7874016);                    /* the entry that follows notes nothing more: counted once */
        lkl_vec_sample_user_time(0, handle); lkl_vec_sample_user_time((unsigned long)td + 8, handle);  /* garbage owners are never dereferenced as ktasks */
        lkl_vec_ktask_unregister(&kt);
        *(void **)(td + 32) = 0;
        *uticks = 9; lkl_vec_sample_user_time((unsigned long)td, handle); CHECK_EQ(m_noted_ns, 4ull * 7874016);   /* unregistered: refused */
    }

    /* an entry (this thread) and the poll (another thread) racing on one baseline: every tick exactly once */
    {
        struct k6_race_ctx rc = { td, &kt, 0 };
        pthread_t t;
        unsigned total_ticks = 200000, i;

        *uticks = 0; kt.reserved[0] = 0; vec_note_user_time(td, &kt);   /* baseline 0 */
        m_noted_ns = 0;
        pthread_create(&t, NULL, k6_sampler_thread, &rc);
        for (i = 1; i <= total_ticks; i++) {
            __atomic_store_n(uticks, i, __ATOMIC_RELEASE);
            vec_note_user_time(td, &kt);
        }
        rc.stop = 1;
        pthread_join(t, NULL);
        vec_note_user_time(td, &kt);
        CHECK_EQ(m_noted_ns, (unsigned long long)total_ticks * 7874016);
    }
    lkl_core_kabi = saved;
}

static void test_k6_perf(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    struct lkl_ctl_snapshot_args sn;
    struct lkl_snap_perf sp;

#define PERF_SNAP() do { memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_PERF; sn.buf = &sp; sn.buf_len = sizeof(sp); memset(&sp, 0xaa, sizeof(sp)); } while (0)
    /* default off: BOOT leaves the stamps off, SNAPSHOT is zeros in any state */
    k1_fresh(); mocks_reset(); b = good_boot();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(!lkl_vec_perf_on());
    CHECK_EQ(m_cpu_prof_flags & 9u, 0);
    PERF_SNAP(); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(sp.size, sizeof(sp)); CHECK_EQ(sp.version, LKL_SNAP_PERF_VERSION); CHECK_EQ(sp.state, LKL_STATE_RUNNING);
    CHECK_EQ(sp.flags, 0); CHECK_EQ(sp.entries[0], 0);
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    /* BOOT with the flag turns the stamps on; HALT/teardown turns them off but keeps the counters readable */
    k1_fresh(); mocks_reset(); b = good_boot(); b.flags |= LKL_BOOT_F_PERF;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(lkl_vec_perf_on());
    CHECK_EQ(m_cpu_prof_flags & 9u, 9u);
    PERF_SNAP(); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0); CHECK_EQ(sp.flags, LKL_PERF_F_ON);
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK(!lkl_vec_perf_on());
    PERF_SNAP(); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0); CHECK_EQ(sp.state, LKL_STATE_HALTED); CHECK_EQ(sp.flags, 0);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
#undef PERF_SNAP
    /* readback: the flags of an accepted BOOT, and the fast table state, show in SNAPSHOT core */
    k1_fresh(); mocks_reset(); b = good_boot(); b.flags |= LKL_BOOT_F_FASTCALL | LKL_BOOT_F_PERF;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    {
        struct lkl_snap_core rc;
        struct lkl_ctl_snapshot_args rs;

        memset(&rs, 0, sizeof(rs)); rs.size = sizeof(rs); rs.kind = LKL_SNAP_CORE; rs.buf = &rc; rs.buf_len = sizeof(rc);
        CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &rs), 0);
        CHECK_EQ(rc.boot_flags & (LKL_BOOT_F_FASTCALL | LKL_BOOT_F_PERF), LKL_BOOT_F_FASTCALL | LKL_BOOT_F_PERF);
        CHECK_EQ(rc.fast_enabled, 1);
    }
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    k1_fresh(); mocks_reset(); b = good_boot();                  /* default: fast table off */
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    {
        struct lkl_snap_core rc;
        struct lkl_ctl_snapshot_args rs;

        memset(&rs, 0, sizeof(rs)); rs.size = sizeof(rs); rs.kind = LKL_SNAP_CORE; rs.buf = &rc; rs.buf_len = sizeof(rc);
        CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &rs), 0);
        CHECK_EQ(rc.fast_enabled, 0);
    }
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    /* LKL_BOOT_F_ALLOC_AUDIT: accepted, and it reaches the host layer (test blobs audit regardless of the flag) */
    k1_fresh(); mocks_reset(); b = good_boot(); b.flags |= LKL_BOOT_F_ALLOC_AUDIT;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(m_host_cfg_flags & LKL_HOST_CFG_ALLOC_AUDIT);
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
}

static void test_fastfutex_boot(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };

    k1_fresh(); mocks_reset(); b = good_boot(); b.flags = LKL_BOOT_F_FASTFUTEX;
    m_futex_unavailable = 1;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_ENOTSUP);
    CHECK(!lkl_vec_fastfutex_enabled() && !m_futex_enabled);
    b.flags = 0;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(!lkl_vec_fastfutex_enabled() && !m_futex_enabled);
    m_nkthread = 1;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    k1_fresh(); mocks_reset(); b = good_boot();
    b.flags = LKL_BOOT_F_FASTFUTEX | LKL_BOOT_F_NO_FASTFUTEX;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_EINVAL);
    b.flags = LKL_BOOT_F_FASTFUTEX;
    m_futex_unavailable = 0;
#ifdef LKL_SMP
    b.flags |= LKL_BOOT_F_FASTIDENT;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_ENOTSUP);
    b.flags &= ~LKL_BOOT_F_FASTIDENT;
#endif
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(lkl_vec_fastfutex_enabled() && m_futex_enabled && !lkl_vec_fastident_enabled());
    m_nkthread = 1;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK(!lkl_vec_fastfutex_enabled() && !m_futex_enabled);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    k1_fresh(); mocks_reset(); b = good_boot();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
#if LKL_SMP
    CHECK(lkl_vec_fastfutex_enabled() && m_futex_enabled);
#else
    CHECK(!lkl_vec_fastfutex_enabled() && !m_futex_enabled);
#endif
    m_nkthread = 1;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    k1_fresh(); mocks_reset(); b = good_boot(); b.flags = LKL_BOOT_F_NO_FASTFUTEX;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(!lkl_vec_fastfutex_enabled() && !m_futex_enabled);
    m_nkthread = 1;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
}

static void test_k7_trace(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    struct lkl_ctl_snapshot_args sn;
    static struct { struct lkl_snap_trace h; struct lkl_trace_event ev[8]; } buf;
    struct lkl_ktask kt;

    memset(&kt, 0, sizeof(kt)); kt.linux_tgid = 50; kt.linux_tid = 51;
#define TRACE_SNAP(cur, nev) do { memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_TRACE; sn.buf = &buf; \
        sn.buf_len = (unsigned)(sizeof(buf.h) + (nev) * sizeof(buf.ev[0])); sn.reserved[0] = (cur); memset(&buf, 0xaa, sizeof(buf)); } while (0)
    /* default off: BOOT starts no ring, the snapshot is an empty disabled header */
    k1_fresh(); mocks_reset(); b = good_boot();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(!vec_trace_on());
    vec_trace_syscall(&kt, 1, 1, 1, 0);                                                    /* ignored: no ring */
    TRACE_SNAP(0, 8); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(buf.h.size, sizeof(buf.h)); CHECK_EQ(buf.h.version, LKL_SNAP_TRACE_VERSION); CHECK_EQ(buf.h.flags, 0); CHECK_EQ(buf.h.count, 0);
    CHECK_EQ(buf.h.event_size, sizeof(struct lkl_trace_event)); CHECK_EQ(sn.out_len, sizeof(buf.h)); CHECK_EQ(buf.h.written, 0);
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    /* with the flag: events are readable with a cursor, in order, and lost/next are reported; teardown frees the ring */
    k1_fresh(); mocks_reset(); b = good_boot(); b.flags |= LKL_BOOT_F_TRACE;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(vec_trace_on());
    for (int i = 0; i < 5; i++) vec_trace_syscall(&kt, 200 + (unsigned)i, 10, i - 2, 0);
    TRACE_SNAP(0, 3); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(buf.h.flags, LKL_TRACE_F_ON); CHECK_EQ(buf.h.count, 3); CHECK_EQ(buf.h.written, 5); CHECK_EQ(buf.h.ring_events, LKL_TRACE_RING_EVENTS);
    CHECK_EQ(sn.out_len, sizeof(buf.h) + 3 * sizeof(buf.ev[0])); CHECK_EQ(sn.reserved[0], 4); CHECK_EQ(sn.reserved[1], 0);
    CHECK_EQ(buf.ev[0].seq, 1); CHECK_EQ(buf.ev[0].nr, 200); CHECK_EQ(buf.ev[0].value, -2); CHECK_EQ(buf.ev[0].pid, 50); CHECK_EQ(buf.ev[2].seq, 3);
    TRACE_SNAP(4, 8); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);                                 /* resume at the returned cursor */
    CHECK_EQ(buf.h.count, 2); CHECK_EQ(buf.ev[0].seq, 4); CHECK_EQ(buf.ev[1].seq, 5); CHECK_EQ(sn.reserved[0], 6);
    TRACE_SNAP(0, 0); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0); CHECK_EQ(buf.h.count, 0); CHECK_EQ(sn.out_len, sizeof(buf.h));   /* header only */
    memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_TRACE; sn.buf = &buf; sn.buf_len = 16;
    CHECK(ctlk(LKL_CTL_SNAPSHOT, &sn) != 0);                                                       /* too small for the header: refused */
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK(!vec_trace_on());
    CHECK_EQ(g_mem_live, 0);                                                                         /* HALT's teardown freed the ring */
    TRACE_SNAP(0, 8); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0); CHECK_EQ(buf.h.flags, 0); CHECK_EQ(buf.h.count, 0);   /* the ring is gone with HALT */
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
#undef TRACE_SNAP
}

/* LKL_BOOT_F_ONE_HOST_CPU: default off = the host layer is asked for no confinement; with the flag it gets the CPU (one_host_cpu + 1), the core snapshot reads it back, and a host
 * layer that cannot (no cpuset_setthread import: the PS5, an older loader) fails the BOOT with its error and leaves nothing behind. */
static void test_one_host_cpu_boot(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    struct lkl_ctl_snapshot_args sn;
    struct lkl_snap_core core;

#define CORE_SNAP() do { memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_CORE; sn.buf = &core; sn.buf_len = sizeof(core); memset(&core, 0, sizeof(core)); } while (0)
    k1_fresh(); mocks_reset(); b = good_boot();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK_EQ(m_host_cfg_one_cpu_plus1, 0);                                          /* default off */
    CHECK(strstr(m_cmdline, " lkl_vcpus=2 ") != NULL);                              /* the guest reports the host's CPU count (mp_ncpus) */
    g_mp_ncpus = 100; m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    k1_fresh(); mocks_reset(); b = good_boot(); CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(strstr(m_cmdline, " lkl_vcpus=64 ") != NULL);                             /* clamped to the kernel's LKL_VCPU_MAX */
    g_mp_ncpus = 2;
    CORE_SNAP(); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0); CHECK_EQ(core.host_one_cpu_plus1, 0); CHECK_EQ(core.boot_flags & LKL_BOOT_F_ONE_HOST_CPU, 0);
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    k1_fresh(); mocks_reset(); b = good_boot(); b.flags |= LKL_BOOT_F_ONE_HOST_CPU; b.one_host_cpu = 3;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK_EQ(m_host_cfg_one_cpu_plus1, 4);                                          /* the host layer is asked to confine every kthread to CPU 3 */
    CHECK(strstr(m_cmdline, " lkl_vcpus=1 ") != NULL);                              /* every native thread shares that CPU: the guest reports ONE */
    CORE_SNAP(); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(core.host_one_cpu_plus1, 4); CHECK(core.boot_flags & LKL_BOOT_F_ONE_HOST_CPU);
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    k1_fresh(); mocks_reset(); b = good_boot(); b.flags |= LKL_BOOT_F_ONE_HOST_CPU; b.one_host_cpu = 0; m_host_init_err = LKL_ENOTSUP;
    CHECK(ctlk(LKL_CTL_BOOT, &b) != 0);                                              /* the host layer refused: BOOT fails, the core is not RUNNING */
    CHECK_EQ(g_mem_live, 0);
    CORE_SNAP(); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0); CHECK(core.state != LKL_STATE_RUNNING);
#undef CORE_SNAP
}

static void test_k6_lease_watchdog(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    struct lkl_ctl_snapshot_args sn;
#ifdef LKL_SMP
    struct lkl_snap_lease_with_bind sl_full;
#endif
    struct lkl_snap_lease sl;
    static const unsigned long long trip[] = { 10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110, 120 };     /* a holder ON A CPU for 110 ms of this hold: over the 100 ms threshold */
    static const unsigned long long contended[] = { 10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 160, 170, 180, 190, 200, 210, 220, 230, 240, 250 };
    static const unsigned long long stuck[] = { 10, 20000, 31000 };                                      /* the hold outlives the 30 s wall bound while its holder is never running */
    static const unsigned long long calm[] = { 50, 0, 60, 40 };
    static const unsigned long long spike[] = { 200, 90, 0, 300 };
    unsigned i;

#define LEASE_SNAP() do { memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_LEASE; sn.buf = &sl; sn.buf_len = sizeof(sl); sn.reserved[0] = LKL_SNAPF_LEASE_CPUS; memset(&sl, 0xaa, sizeof(sl)); } while (0)
    /* knob off (default): no sampler thread at all; the snapshot still reports the kernel's histogram and the live holder */
    k1_fresh(); mocks_reset(); b = good_boot(); m_defer_thread = 1;
    m_peek_n = 1; m_peek_seq[0] = 77; m_peek_i = 0;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK_EQ(m_thread_creates, 0);
#ifdef LKL_SMP
    LEASE_SNAP();
    sn.buf = &sl_full; sn.buf_len = sizeof(sl_full);
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(sl_full.bind.binds, 7); CHECK_EQ(sl_full.bind.first, 3);
    CHECK_EQ(sl_full.bind.sleep, 2); CHECK_EQ(sl_full.bind.exit, 2);
    CHECK_EQ(sl_full.bind.native_time_flushes, 11);
    m_ncpus = LKL_BOOT_MAX_CPUS;
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(sl_full.lease.ncpus, LKL_SNAP_LEASE_BASE_CPUS);
    sn.reserved[0] |= LKL_SNAPF_LEASE_EXT_CPUS;
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(sl_full.lease.ncpus, LKL_BOOT_MAX_CPUS);
    CHECK_EQ(sl_full.cpu_acct_ext[7].holds, 20);
    CHECK_EQ(sl_full.cpus_ext[7].cur_pid, 115);
    CHECK_EQ(sn.out_len, sizeof(sl_full));
    CHECK_EQ(sl_full.refusal_sites[2][0].site, 0x4567);
    CHECK_EQ(sl_full.refusal_sites[2][0].count, 42);
    CHECK_EQ(sl_full.refusal_sites[2][0].pid, 123);
    CHECK_EQ(sl_full.refusal_sites[2][0].state, 1);
    CHECK_EQ(sl_full.refusal_sites[2][1].site, 0);
    m_ncpus = 1;
    m_peek_i = 0;
#endif
    LEASE_SNAP(); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
#ifdef LKL_SMP
    CHECK_EQ(sl.size, offsetof(struct lkl_snap_lease_with_bind, cpus_ext));
    CHECK_EQ(sl.borrowed_schedule_refusals, 3);
    CHECK_EQ(sl.cpu_acct[0].holds, 5);
#else
    CHECK_EQ(sl.size, offsetof(struct lkl_snap_lease, cpu_acct));
#endif
    CHECK_EQ(sl.version, LKL_SNAP_LEASE_VERSION); CHECK_EQ(sl.state, LKL_STATE_RUNNING);
    CHECK_EQ(sl.flags, LKL_LEASE_F_HELD); CHECK_EQ(sl.threshold_ms, 0); CHECK_EQ(sl.samples, 0);
    CHECK_EQ(sl.holds_total, 6); CHECK_EQ(sl.held_tsc_total, 903060);
    CHECK_EQ(sl.kind_holds[0], 4); CHECK_EQ(sl.kind_holds[4], 2); CHECK_EQ(sl.kind_tsc[0], 903000);
    CHECK_EQ(sl.hist_count[10], 3); CHECK_EQ(sl.hist_count[20], 1); CHECK_EQ(sl.hist_count[5], 2); CHECK_EQ(sl.hist_tsc[20], 900000);
    CHECK_EQ(sl.max_tsc, 900000); CHECK_EQ(sl.max_key, 7); CHECK_EQ(sl.max_switches, 2);
    CHECK_EQ(sl.owner, 0x55); CHECK_EQ(sl.held_ms, 77); CHECK_EQ(sl.cur_pid, 42); CHECK(strcmp(sl.cur_comm, "systemd") == 0);
    CHECK_EQ(sl.ncpus, 1); CHECK_EQ(sl.cpus[0].owner, sl.owner);
    CHECK_EQ(sl.cpus[0].held_ms, sl.held_ms); CHECK_EQ(sl.cpus[0].cur_pid, sl.cur_pid);
    CHECK(strcmp(sl.cpus[0].cur_comm, sl.cur_comm) == 0);
    CHECK_EQ(sl.irq_flags, 0); CHECK_EQ(sl.host_irq_pending, 0);              /* stall diagnostics: nothing pending */
    /* An old reader that supplies a large scratch buffer still gets exact v2. */
    LEASE_SNAP(); sn.reserved[0] = 0; m_peek_i = 0;
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(sl.version, 2); CHECK_EQ(sl.size, offsetof(struct lkl_snap_lease, ncpus));
    CHECK_EQ(sn.out_len, sl.size); CHECK_EQ(sl.ncpus, 0xaaaaaaaau);
    m_peek_irq = 3; m_host_irq_pending = 0x5; m_peek_i = 0;
    LEASE_SNAP(); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(sl.irq_flags, 3); CHECK_EQ(sl.host_irq_pending, 5);              /* irqs_pending, irq_pump_armed, host irq slots 0 and 2 */
    m_peek_irq = 3 | (0xc8u << 8); m_host_irq_pending = 0; m_peek_i = 0;
    LEASE_SNAP(); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(sl.irq_flags, 3u | (0xc8u << 8));                                 /* the softirq mask (here NET_RX|TASKLET|SCHED) rides in bits 8..23 */
    m_peek_irq = 0; m_host_irq_pending = 0; m_peek_i = 0;
    /* BOOTING with the host up (a boot that never ends): the holder's peek is served; without the host it is not */
    lkl_st32(&lkl_keep.state, LKL_STATE_BOOTING); m_peek_i = 0;
    LEASE_SNAP(); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(sl.state, LKL_STATE_BOOTING); CHECK_EQ(sl.owner, 0x55); CHECK_EQ(sl.cur_pid, 42);
    lkl_st32(&lkl_keep.host_up, 0); m_peek_i = 0;
    LEASE_SNAP(); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(sl.state, LKL_STATE_BOOTING); CHECK_EQ(sl.owner, 0);
    lkl_st32(&lkl_keep.host_up, 1); lkl_st32(&lkl_keep.state, LKL_STATE_RUNNING);
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    LEASE_SNAP(); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);                 /* HALTED: zeros, nothing queried from Linux */
    CHECK_EQ(sl.state, LKL_STATE_HALTED); CHECK_EQ(sl.holds_total, 0); CHECK_EQ(sl.owner, 0);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* knob bounds */
    for (i = 0; i < 2; i++) {
        k1_fresh(); mocks_reset(); b = good_boot(); b.lease_watchdog_ms = i ? 4000000u : 10u;
        CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_EINVAL);
    }

    /* armed, a single long-looking hold that is stale: seen once (prev 0) and below threshold afterwards: no DEAD */
    k1_fresh(); mocks_reset(); b = good_boot(); b.lease_watchdog_ms = 100; m_defer_thread = 1;
    memcpy(m_peek_seq, calm, sizeof(calm)); m_peek_n = 4; m_peek_i = 0; m_wait_timeouts = 4; m_wait_calls = 0;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK_EQ(m_tty_attach, 1);                                                  /* the kernel tty relay is attached once, after lkl_start_kernel */
    CHECK_EQ(m_thread_creates, 1); CHECK(m_def_fn != NULL);
    m_def_fn(m_def_arg);                                                    /* the sampler runs its 4 samples then stops */
    LEASE_SNAP(); m_peek_n = 0; CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(sl.state, LKL_STATE_RUNNING); CHECK_EQ(sl.threshold_ms, 100); CHECK_EQ(sl.samples, 4); CHECK_EQ(sl.trips, 0);
    CHECK_EQ(sl.max_live_held_ms, 60); CHECK_EQ(sl.flags & LKL_LEASE_F_ARMED, LKL_LEASE_F_ARMED); CHECK_EQ(sl.flags & LKL_LEASE_F_TRIPPED, 0);
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* pending-IRQ watchdog: an IRQ queued >= 10 ms and not run is reported (once per CPU per second); a younger one is not */
    for (i = 0; i < 2; i++) {
        unsigned long long before;

        k1_fresh(); mocks_reset(); b = good_boot(); b.lease_watchdog_ms = 100; m_defer_thread = 1;
        memcpy(m_peek_seq, calm, sizeof(calm)); m_peek_n = 4; m_peek_i = 0; m_wait_timeouts = 4; m_wait_calls = 0;
        m_peek_irq_age = i ? 3 : 12;
        before = lease_irq_stuck_reports;
        CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
        m_def_fn(m_def_arg);
        CHECK_EQ(lease_irq_stuck_reports - before, i ? 0u : 1u);
        m_peek_irq_age = 0;
        m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    }

#ifdef LKL_SMP
    /* a device IRQ queued to a CPU for LEASE_IRQ_RESTEER_MS (20) or longer is re-delivered by the sampler, once per sample; a younger one stays with its CPU */
    for (i = 0; i < 3; i++) {
        unsigned long long rbefore = lease_irq_resteered;

        k1_fresh(); mocks_reset(); b = good_boot(); b.lease_watchdog_ms = 100; m_defer_thread = 1;
        memcpy(m_peek_seq, calm, sizeof(calm)); m_peek_n = 4; m_peek_i = 0; m_wait_timeouts = 4; m_wait_calls = 0;
        m_peek_irq_age = i == 0 ? 19 : i == 1 ? 20 : 891151;
        m_resteer_calls = 0; m_resteer_cpu_mask = 0;
        CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
        m_def_fn(m_def_arg);
        CHECK_EQ(m_resteer_calls, i == 0 ? 0u : 4u);          /* the sampler runs its 4 samples */
        CHECK_EQ(m_resteer_cpu_mask, i == 0 ? 0u : 1u);       /* only CPU 0 has a pending IRQ */
        CHECK_EQ(lease_irq_resteered - rbefore, i == 0 ? 0u : 4u);
        m_peek_irq_age = 0;
        m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    }
#endif

    /* an isolated spike does not trip (needs the same hold seen twice, growing); the owner going free resets it */
    k1_fresh(); mocks_reset(); b = good_boot(); b.lease_watchdog_ms = 100; m_defer_thread = 1;
    memcpy(m_peek_seq, spike, 3 * sizeof(spike[0])); m_peek_n = 3; m_peek_i = 0; m_wait_timeouts = 3; m_wait_calls = 0;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_def_fn(m_def_arg);
    CHECK_EQ(lkl_ld32(&lkl_keep.state), LKL_STATE_RUNNING);
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* the same hold seen twice and still growing past the threshold: DEAD (reason WATCHDOG), nothing killed */
    k1_fresh(); mocks_reset(); b = good_boot(); b.lease_watchdog_ms = 100; m_defer_thread = 1;
    memcpy(m_peek_seq, trip, sizeof(trip)); m_peek_n = 12; m_peek_i = 0; m_wait_timeouts = 12; m_wait_calls = 0;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_def_fn(m_def_arg);
    CHECK_EQ(lkl_ld32(&lkl_keep.state), LKL_STATE_DEAD); CHECK_EQ(lkl_ld32(&lkl_keep.dead_reason), LKL_HOST_DEAD_WATCHDOG);
    LEASE_SNAP(); m_peek_n = 0; CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(sl.state, LKL_STATE_DEAD); CHECK_EQ(sl.trips, 1); CHECK_EQ(sl.flags & LKL_LEASE_F_TRIPPED, LKL_LEASE_F_TRIPPED);
    CHECK_EQ(sl.max_live_held_ms, 120); CHECK_EQ(sl.samples, 12);              /* stopped sampling at the trip */
    CHECK_EQ(sl.wall_bound_ms, 30000);
    CHECK(strstr(m_ringcat, "\"event\":\"core_lease_trip\",\"threshold_ms\":100") != NULL);   /* the trip names the holder (owner/held_ms/pc/comm) in the ring before DEAD */
    CHECK(strstr(m_ringcat, "\"held_cpu_ms\":110,\"run_state\":4,\"reason\":1,\"wall_bound_ms\":30000") != NULL);   /* the rule's own measure: on-CPU time, the holder's run state, why */
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* the same growing hold, but its holder is RUNNABLE and not running (a contended host): 250 ms of wall time, no on-CPU time: no trip, the live numbers say why */
    k1_fresh(); mocks_reset(); b = good_boot(); b.lease_watchdog_ms = 100; m_defer_thread = 1; m_runstate = 3;
    memcpy(m_peek_seq, contended, sizeof(contended)); m_peek_n = 25; m_peek_i = 0; m_wait_timeouts = 25; m_wait_calls = 0;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_def_fn(m_def_arg);
    CHECK_EQ(lkl_ld32(&lkl_keep.state), LKL_STATE_RUNNING);
    LEASE_SNAP(); m_peek_n = 0; CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(sl.trips, 0); CHECK_EQ(sl.samples, 25); CHECK_EQ(sl.max_live_held_ms, 250); CHECK_EQ(sl.flags & LKL_LEASE_F_TRIPPED, 0);
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

#ifdef LKL_SMP
    /* A busy CPU 1 accumulates time across samples even as CPU 0 stays unowned. */
    k1_fresh(); mocks_reset(); b = good_boot(); b.lease_watchdog_ms = 100;
    b.ncpus = 2; m_ncpus = 2; m_defer_thread = 1;
    m_peek_n = 0; m_wait_timeouts = 2; m_wait_calls = 0; m_runstate = 4;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(strstr(m_cmdline, " lkl_ncpus=2 ") != NULL);
    m_def_fn(m_def_arg);
    LEASE_SNAP(); CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(sl.ncpus, 2); CHECK_EQ(sl.samples, 4); CHECK_EQ(sl.trips, 0);
    CHECK_EQ(sl.owner, 0); CHECK_EQ(sl.cpus[0].held_cpu_ms, 0);
    CHECK_EQ(sl.cpus[1].owner, 0x66); CHECK_EQ(sl.cpus[1].held_cpu_ms, 10);
    CHECK_EQ(sl.cpu_acct[1].holds, 6);
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
#endif

    /* asleep (or never scheduled) for longer than the wall bound: the deadlock catcher trips (reason 2) with no on-CPU time recorded */
    k1_fresh(); mocks_reset(); b = good_boot(); b.lease_watchdog_ms = 100; m_defer_thread = 1; m_runstate = 1;
    memcpy(m_peek_seq, stuck, sizeof(stuck)); m_peek_n = 3; m_peek_i = 0; m_wait_timeouts = 3; m_wait_calls = 0;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_def_fn(m_def_arg);
    CHECK_EQ(lkl_ld32(&lkl_keep.state), LKL_STATE_DEAD); CHECK_EQ(lkl_ld32(&lkl_keep.dead_reason), LKL_HOST_DEAD_WATCHDOG);
    CHECK(strstr(m_ringcat, "\"held_ms\":31000") != NULL); CHECK(strstr(m_ringcat, "\"held_cpu_ms\":0,\"run_state\":1,\"reason\":2") != NULL);
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    m_runstate = 4;
    m_defer_thread = 0; m_peek_n = 0; m_wait_timeouts = 0;
#undef LEASE_SNAP
}

static void test_k7_snapshots(void)
{
    struct lkl_ctl_boot_args b = good_boot();
    struct lkl_ctl_snapshot_args sn;
    struct lkl_snap_cpu_acct acct;
    static struct lkl_snap_irq_timer irqs;
    struct lkl_snap_ext_user ext;
    static unsigned char cbuf[sizeof(struct lkl_snap_census) + 16 * sizeof(struct lkl_snap_census_task)];
    struct lkl_snap_census *c = (void *)cbuf;
    unsigned i;

    k1_fresh(); mocks_reset();
    /* before BOOT: zeros, no kernel call */
    memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_CPU_ACCT; sn.buf = &acct; sn.buf_len = sizeof(acct);
    memset(&acct, 0xaa, sizeof(acct));
    m_acct_calls = 0;
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);                        /* before BOOT: zeros, nothing called */
    CHECK_EQ(acct.gets, 0); CHECK_EQ(acct.size, sizeof(acct)); CHECK_EQ(m_acct_calls, 0);
    memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_IRQ_TIMER; sn.buf = &irqs; sn.buf_len = sizeof(irqs);
    memset(&irqs, 0xaa, sizeof(irqs)); m_irq_calls = 0;
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(irqs.size, sizeof(irqs)); CHECK_EQ(irqs.version, LKL_SNAP_IRQ_TIMER_VERSION);
    CHECK_EQ(irqs.state, LKL_STATE_BOOTING); CHECK_EQ(irqs.sirq_count[1], 0);
    CHECK_EQ(irqs.timer_set, 0); CHECK_EQ(m_irq_calls, 0);
    sn.kind = LKL_SNAP_CPU_ACCT; sn.buf = &acct; sn.buf_len = sizeof(acct);
    k1_fresh(); mocks_reset();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_acct_calls = m_census_calls = 0;

    memset(&acct, 0xaa, sizeof(acct));
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(m_acct_calls, 1); CHECK_EQ(acct.size, sizeof(acct)); CHECK_EQ(acct.version, LKL_SNAP_CPU_ACCT_VERSION);
    CHECK_EQ(acct.state, LKL_STATE_RUNNING); CHECK_EQ(sn.out_len, sizeof(acct));
    CHECK_EQ(acct.gets, 1001); CHECK_EQ(acct.waits, 1002); CHECK_EQ(acct.wait_tsc, 1003); CHECK_EQ(acct.max_waiters, 1004);
    for (i = 0; i < LKL_SNAP_ACCT_HOLD_KINDS; i++) { CHECK_EQ(acct.holds[i], 1005 + i); CHECK_EQ(acct.held_tsc[i], 1011 + i); }
    for (i = 0; i < LKL_SNAP_ACCT_WAIT_BUCKETS; i++) CHECK_EQ(acct.waiters_hist[i], 1017 + i);
    CHECK_EQ(acct.exec_replace_count, 1025); CHECK_EQ(acct.mm_teardown_tsc, 1032);
    memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_IRQ_TIMER; sn.buf = &irqs; sn.buf_len = sizeof(irqs);
    memset(&irqs, 0xaa, sizeof(irqs)); m_irq_calls = 0;
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(irqs.size, sizeof(irqs)); CHECK_EQ(irqs.version, LKL_SNAP_IRQ_TIMER_VERSION);
    CHECK_EQ(irqs.state, LKL_STATE_RUNNING); CHECK_EQ(sn.out_len, sizeof(irqs)); CHECK_EQ(m_irq_calls, 1);
    CHECK_EQ(irqs.sirq_count[1], 31); CHECK_EQ(irqs.sirq_tsc[1], 32); CHECK_EQ(irqs.sirq_max[1], 33);
    CHECK_EQ(irqs.irq_count[63], 41); CHECK_EQ(irqs.irq_tsc[63], 42); CHECK_EQ(irqs.irq_max[63], 43);
    CHECK_EQ(irqs.irq_exit_count, 51); CHECK_EQ(irqs.defer_count, 61);
    CHECK_EQ(irqs.timer_set, 71); CHECK_EQ(irqs.timer_callout, 72); CHECK_EQ(irqs.timer_run, 73);

    memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_EXT_USER; sn.buf = &ext; sn.buf_len = sizeof(ext);
    memset(&ext, 0xaa, sizeof(ext));
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(ext.size, sizeof(ext)); CHECK_EQ(ext.version, LKL_SNAP_EXT_USER_VERSION); CHECK_EQ(ext.state, LKL_STATE_RUNNING);
    CHECK_EQ(ext.uaccess_bytes, 4096); CHECK_EQ(ext.uaccess_pages, 3); CHECK_EQ(ext.raw_pointer_rejections, 17);
    CHECK_EQ(ext.native_ready_hits, 11); CHECK_EQ(ext.native_ready_misses, 22);
    CHECK_EQ(ext.valid, 0x7ff); CHECK_EQ(ext.ldt_entries, 512); CHECK_EQ(ext.ldt_tls_capacity, 447); CHECK_EQ(ext.ldt_tls_exhausted, 7); CHECK_EQ(ext.ldt_tls_exhausted_tgid, 4242); CHECK_EQ(ext.ldt_tls_exhausted_live, 447); CHECK_EQ(ext.ldt_sync_errors, 2); CHECK_EQ(ext.entry_diag_count[0], 600); CHECK_EQ(ext.entry_diag_count[3], 603); CHECK_EQ(ext.entry_diag_last_syscall[2], 702); CHECK_EQ(ext.entry_diag_last_result[0], (unsigned long long)-5); CHECK_EQ(ext.entry_diag_drops, 41); CHECK_EQ(ext.entry_diag_suppressed, 42); CHECK_EQ(ext.fault_log_recorded, 8181); CHECK_EQ(ext.fault_log_drops, 3); CHECK_EQ(ext.fault_log_suppressed, 2); CHECK_EQ(ext.lockless_maps, 5151); CHECK_EQ(ext.mm_notifiers_live, 7171); CHECK_EQ(ext.mm_init_failures, 3); CHECK_EQ(ext.dead_unwinds, 6161); CHECK_EQ(ext.dead_unwind_blocked, 6262); CHECK_EQ(ext.lockless_switch_violations, 0);
    CHECK_EQ(ext.wine_patch_enabled, 1); CHECK_EQ(ext.wine_patch_fs, 31); CHECK_EQ(ext.wine_patch_cs, 2); CHECK_EQ(ext.wine_patch_declined, 9); CHECK_EQ(ext.wine_patch_failed, 0); CHECK_EQ(ext.wine_tls_reserved, 4);
    CHECK_EQ(ext.fault_calls, 2000); CHECK_EQ(ext.fault_max_lease_cycles, 2011);
    CHECK_EQ(ext.fault_class_calls[0], 2012); CHECK_EQ(ext.fault_class_blocks[7], 2027); CHECK_EQ(ext.fault_class_cycles[7], 2035);
    CHECK_EQ(ext.inval_count[0][0], 3000); CHECK_EQ(ext.inval_count[8][7], 3071); CHECK_EQ(ext.inval_count[1][2], 3010);
    sn.buf_len = 16;                                             /* truncated copy, full out_len */
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0); CHECK_EQ(sn.out_len, sizeof(ext));
    sn.buf_len = sizeof(ext); m_native_ready_rc = -95;           /* a group the kernel build lacks: zeros, valid bit clear, no error */
    memset(&ext, 0xaa, sizeof(ext));
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(ext.valid, 0x7fb); CHECK_EQ(ext.native_ready_hits, 0); CHECK_EQ(ext.fault_calls, 2000);
    m_native_ready_rc = -5;                                      /* any other failure is an error */
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), LKL_EINVAL);
    m_native_ready_rc = 0;

    /* census: records + header, truncation re-call contract, lease busy */
    memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_CENSUS; sn.buf = cbuf; sn.buf_len = sizeof(cbuf);
    memset(cbuf, 0, sizeof(cbuf));
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(c->size, sizeof(*c)); CHECK_EQ(c->version, LKL_SNAP_CENSUS_VERSION); CHECK_EQ(c->count, 3); CHECK_EQ(c->entry_size, 192);
    CHECK_EQ(c->scanned, 40); CHECK_EQ(c->overflow, 5); CHECK_EQ(c->sleep_base, 0xabc000);
    CHECK_EQ(c->entries[2].pid, 12); CHECK_EQ(c->entries[2].sleep_pc[1], 79); CHECK(strcmp(c->entries[1].comm, "task") == 0);
    /* the new census fields pass through the control path unchanged: 12 frames, blocked time, projection_lock owner/waiters/mm */
    CHECK_EQ(c->entries[2].sleep_pc[11], 502); CHECK_EQ(c->entries[1].blocked_since_ms, 9001); CHECK_EQ(c->entries[0].lock_owner_pid, 4242);
    CHECK_EQ(c->entries[2].lock_owner_state, 2); CHECK_EQ(c->entries[2].lock_waiters, 9); CHECK_EQ(c->entries[1].mm_id, 0x1001);
    CHECK_EQ(c->valid, LKL_SNAP_CENSUS_V_LOCKINFO);                                              /* knob off: only the lock info is claimed (blocked/12 frames read as absent) */
    CHECK_EQ(LKL_SNAP_CENSUS_VERSION, 2); CHECK(LKL_SNAP_CENSUS_MAX >= 1024);                    /* a Chrome (300+ threads) is not cut at 384 any more */
    CHECK_EQ(sn.out_len, sizeof(*c) + 3 * sizeof(struct lkl_snap_census_task));
    sn.buf_len = sizeof(*c) + 2 * sizeof(struct lkl_snap_census_task) + 5; memset(cbuf, 0, sizeof(cbuf));
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(c->count, 2); CHECK_EQ(sn.out_len, sizeof(*c) + 3 * sizeof(struct lkl_snap_census_task));   /* caller re-calls with out_len */
    sn.buf_len = 8;
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), LKL_EINVAL);
    sn.buf_len = sizeof(cbuf); m_census_rc = -11;
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), LKL_EBUSY);            /* lease busy: retry */
    m_census_rc = -5;
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), LKL_EINVAL);
    m_census_rc = 0; m_census_valid = LKL_SNAP_CENSUS_V_BLOCKED | LKL_SNAP_CENSUS_V_FRAMES12 | LKL_SNAP_CENSUS_V_LOCKINFO;     /* knob on: all three claimed */
    memset(cbuf, 0, sizeof(cbuf));
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0); CHECK_EQ(c->valid, 7u);
    m_census_valid = LKL_SNAP_CENSUS_V_LOCKINFO; m_census_n = 0;
    memset(cbuf, 0xaa, sizeof(cbuf));
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0); CHECK_EQ(c->count, 0); CHECK_EQ(sn.out_len, sizeof(*c));
    m_census_n = 3;

    /* BOOTING with the host up (a boot that never finishes: the attach deadlock at "Run /init"): the census is served; the kernel function refuses
     * (-ENXIO) before the lease / scheduler exist: an empty census with valid 0, no error; BOOTING without the host: no kernel call at all */
    lkl_st32(&lkl_keep.state, LKL_STATE_BOOTING); m_census_calls = 0; sn.buf_len = sizeof(cbuf); memset(cbuf, 0, sizeof(cbuf));
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0); CHECK_EQ(m_census_calls, 1);
    CHECK_EQ(c->count, 3); CHECK_EQ(c->state, LKL_STATE_BOOTING); CHECK_EQ(c->entries[0].lock_owner_pid, 4242); CHECK_EQ(c->valid, LKL_SNAP_CENSUS_V_LOCKINFO);
    m_census_rc = -6; memset(cbuf, 0xaa, sizeof(cbuf));
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0); CHECK_EQ(m_census_calls, 2);
    CHECK_EQ(c->count, 0); CHECK_EQ(c->valid, 0); CHECK_EQ(c->state, LKL_STATE_BOOTING); CHECK_EQ(sn.out_len, sizeof(*c));
    m_census_rc = -11; CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), LKL_EBUSY);   /* lease busy while booting: retry, as when RUNNING */
    m_census_rc = 0; lkl_st32(&lkl_keep.host_up, 0); m_census_calls = 0; memset(cbuf, 0xaa, sizeof(cbuf));
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0); CHECK_EQ(m_census_calls, 0); CHECK_EQ(c->count, 0);
    lkl_st32(&lkl_keep.host_up, 1); lkl_st32(&lkl_keep.state, LKL_STATE_RUNNING);

    /* not RUNNING (HALTED): zeros, no kernel call */
    { struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 }; m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); }
    m_acct_calls = m_census_calls = 0;
    memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_CPU_ACCT; sn.buf = &acct; sn.buf_len = sizeof(acct);
    memset(&acct, 0xaa, sizeof(acct));
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(acct.gets, 0); CHECK_EQ(acct.state, LKL_STATE_HALTED); CHECK_EQ(m_acct_calls, 0);
    m_irq_calls = 0; sn.kind = LKL_SNAP_IRQ_TIMER; sn.buf = &irqs; sn.buf_len = sizeof(irqs);
    memset(&irqs, 0xaa, sizeof(irqs));
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(irqs.state, LKL_STATE_HALTED); CHECK_EQ(irqs.irq_count[63], 0);
    CHECK_EQ(irqs.timer_run, 0); CHECK_EQ(m_irq_calls, 0);
    sn.kind = LKL_SNAP_CENSUS; sn.buf = cbuf; sn.buf_len = sizeof(cbuf); memset(cbuf, 0xaa, sizeof(cbuf));
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0); CHECK_EQ(c->count, 0); CHECK_EQ(c->state, LKL_STATE_HALTED); CHECK_EQ(m_census_calls, 0);
}

static void test_k6_orderly_stop(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    struct lkl_proc_pid1_exit ox = { 1, 0, 0, 0 };

    /* PID 1 exited orderly with no live processes, but endpoint/kthreads
     * remain: HALT must drain them without freeing their sched semaphores. */
    k1_fresh(); mocks_reset(); b = good_boot(); b.init_path = "/sbin/init";
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_pcfg.on_pid1_exit(&ox); m_proc_live = 0; m_nkthread = 1;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK(strstr(trace, "halt,") == NULL);
    CHECK(strstr(m_ringcat, "\"event\":\"core_halt\",\"result\":0,\"teardown\":0,\"linux_halted\":0}") != NULL);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    /* orderly PID 1 exit but a service survives: forced drain, Linux is not halted */
    k1_fresh(); mocks_reset(); b = good_boot(); b.init_path = "/sbin/init";
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_pcfg.on_pid1_exit(&ox); m_proc_live = 2; m_nkthread = 1;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK(strstr(trace, "halt,") == NULL);
    CHECK(strstr(m_ringcat, "\"linux_halted\":0}") != NULL);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    m_proc_live = 0;
}

static void test_boot_net(void)
{
    struct lkl_ctl_boot_args b = good_boot();
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    struct lkl_ctl_lifecycle_args lc;

    k1_fresh(); mocks_reset();
    b.netdev = 1;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(strcmp(trace, "hinit,cinit,dinit,dadd,dadd,dnet,netinit,linit,mm,start,") == 0);      /* the card, then the router behind it */
    CHECK_EQ(lkl_keep.net_up, 1);
    CHECK(m_net_ipv4[0] == 0 && m_net_ipv4[3] == 0);                 /* no address configured: BOOT passes 0.0.0.0 */
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    k1_fresh(); mocks_reset(); b = good_boot(); b.netdev = 1;
    b.netdev_ipv4[0] = 10; b.netdev_ipv4[1] = 0; b.netdev_ipv4[2] = 2; b.netdev_ipv4[3] = 15;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(m_net_ipv4[0] == 10 && m_net_ipv4[1] == 0 && m_net_ipv4[2] == 2 && m_net_ipv4[3] == 15);   /* BOOT hands the guest address to the net layer */
    k1_fresh(); mocks_reset(); b = good_boot(); b.netdev = 1;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK_EQ(lkl_keep.net_up, 1);
    m_nkthread = 1; m_net_live = 3;
    memset(&lc, 0, sizeof(lc)); lc.size = sizeof(lc);
    CHECK_EQ(ctlk(LKL_CTL_LIFECYCLE, &lc), 0);
    CHECK_EQ(lc.nupcall, 3);                                     /* live host sockets block unload */
    m_net_live = 0;
    m_net_fini_busy = 2;                                         /* requests in flight: retried while draining */
    trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK(strcmp(trace, "nfini,halt,clean,dnu,dfini,cfini,mrel,hfini,") == 0);
    CHECK_EQ(lkl_keep.net_up, 0);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* net init fails: everything torn down in order, still BOOTING */
    k1_fresh(); mocks_reset(); b = good_boot(); b.netdev = 1; m_net_init_err = LKL_ENOMEM;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_ENOMEM);
    CHECK(strcmp(trace, "hinit,cinit,dinit,dadd,dadd,dnet,netinit,dfini,cfini,mrel,hfini,") == 0);
    CHECK_EQ(state_now(), LKL_STATE_BOOTING); CHECK_EQ(lkl_keep.booted, 0); CHECK_EQ(lkl_keep.net_up, 0);

    /* the NIC cannot be registered: same ordered teardown, the socket bridge is never started */
    k1_fresh(); mocks_reset(); b = good_boot(); b.netdev = 1; m_dnet_err = LKL_ENOMEM;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_ENOMEM);
    CHECK(strcmp(trace, "hinit,cinit,dinit,dadd,dadd,dnet,dfini,cfini,mrel,hfini,") == 0);
    CHECK_EQ(state_now(), LKL_STATE_BOOTING); CHECK_EQ(lkl_keep.booted, 0); CHECK_EQ(lkl_keep.net_up, 0);
    m_dnet_err = 0;
    /* no --netdev: no NIC either */
    k1_fresh(); mocks_reset(); b = good_boot();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(strstr(trace, "dnet") == NULL);
}

/* A running native socket call must return before K1 Linux cleanup recycles
 * the guest iovec pages. m_net_fini_busy models two incomplete joins. */
static void test_k1_net_halt_drain(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };

    k1_fresh(); mocks_reset(); b = good_boot(); b.netdev = 1;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_nkthread = 1;
    m_net_fini_busy = 2;
    trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(m_net_fini_busy, 0);
    CHECK(trace_in_order("nfini,halt,clean,dnu,dfini,cfini,mrel"));
    CHECK_EQ(lkl_keep.net_up, 0);
    CHECK_EQ(m_ram_wired, 0);
}

/* A native recv stalled forever must not let Linux's halt release its pages:
 * this HALT times out, leaves RAM wired and is retried through DEAD cleanup. */
static void test_k1_net_halt_busy_bound(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 30, 0 };
    lkl_u64 started;

    k1_fresh(); mocks_reset(); b = good_boot(); b.netdev = 1;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_nkthread = 1;
    CHECK_EQ(m_net_merge, 0);
    k1_fresh(); mocks_reset(); b = good_boot(); b.netdev = LKL_BOOT_NETDEV_ON | LKL_BOOT_NETDEV_MERGE_LOOPBACK;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK_EQ(m_net_merge, 1);
    m_net_fini_busy = 1000000;
    trace[0] = 0;
    started = mock_time();
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), LKL_EBUSY);
    CHECK(mock_time() - started < 500000000ull);
    CHECK(!has("halt") && !has("clean") && !has("mrel"));
    CHECK_EQ(lkl_keep.net_up, 1);
    CHECK_EQ(m_ram_wired, 1 << 20);
    m_net_fini_busy = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(m_ram_wired, 0);
}

static void *concurrent_dead_halt(void *arg)
{
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 1000, 0 };
    int *result = arg;

    *result = ctlk(LKL_CTL_HALT, &h);
    return NULL;
}

static void test_concurrent_dead_halt(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 1000, 0 };
    pthread_t first;
    int result = -1;

    k1_fresh(); mocks_reset(); b = good_boot(); b.init_path = "/sbin/init";
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    lkl_core_set_dead(LKL_HOST_DEAD_CONTROLLER);
    m_nkthread = 1;
    pthread_mutex_lock(&fini_lock);
    fini_hold = 1; fini_entered = fini_release = fini_calls = 0;
    pthread_mutex_unlock(&fini_lock);
    CHECK_EQ(pthread_create(&first, NULL, concurrent_dead_halt, &result), 0);
    pthread_mutex_lock(&fini_lock);
    while (!fini_entered)
        pthread_cond_wait(&fini_changed, &fini_lock);
    pthread_mutex_unlock(&fini_lock);
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), LKL_EBUSY);
    CHECK_EQ(fini_calls, 1);                       /* second DEAD HALT never entered a finalizer */
    /* Loader FINI enters this same teardown boundary; it must not run a
     * second finalizer while the controller's DEAD HALT owns it. */
    CHECK_EQ(lkl_core_teardown(1000), LKL_EBUSY);
    CHECK_EQ(fini_calls, 1);
    pthread_mutex_lock(&fini_lock);
    fini_release = 1;
    pthread_cond_broadcast(&fini_changed);
    pthread_mutex_unlock(&fini_lock);
    CHECK_EQ(pthread_join(first, NULL), 0);
    CHECK_EQ(result, 0);
    CHECK_EQ(fini_calls, 1);
    fini_hold = 0;
}

/*
 * State x op matrix.  Every ctl op in every reachable state must return a plain errno (or 0) and touch nothing that only a successful BOOT creates:
 * the slot4 FreeBSD panic was `console read-out` / `snapshot` / `wait` in a loop after INIT and a BOOT that never started (cold core), which
 * dereferenced a host-layer structure (wait-bucket table, NULL host_kabi) that BOOT initialises.  The mocks record every proc/console/frame
 * entry (trace names pinit/cop/frread/snapc/snapt/spawn...), so "the op returned ENXIO early" is checked as "never reached the layer".
 */
static int sane_errno(int r) { return r == 0 || (r > 0 && r < 200); }

static void matrix_ops(const char *state_name, int cold, int attach_ok)
{
    static char big[1 << 16];
    struct lkl_ctl_state_args st = { .size = sizeof(st) };
    struct lkl_ctl_attach_args at = { .size = sizeof(at) };
    struct lkl_ctl_log_read_args lg;
    struct lkl_ctl_spawn_args sp;
    struct lkl_ctl_wait_args wa;
    struct lkl_ctl_snapshot_args sn;
    struct lkl_ctl_console_args co;
    struct lkl_ctl_frame_read_args fr;
    unsigned k, iter;
    int r;

    for (iter = 0; iter < 3; iter++) {          /* the panic needed a loop: the first op that tripped it was not the first call */
        r = ctlk(LKL_CTL_STATE, &st);
        if (!sane_errno(r)) { fprintf(stderr, "%s STATE -> %d\n", state_name, r); CHECK(sane_errno(r)); }
        if (attach_ok) {
            r = ctlk(LKL_CTL_ATTACH, &at);
            CHECK(sane_errno(r));
        }
        memset(&lg, 0, sizeof(lg)); lg.size = sizeof(lg); lg.buf = big; lg.buf_len = 4096;
        r = ctlk(LKL_CTL_LOG_READ, &lg); CHECK(sane_errno(r));
        memset(&sp, 0, sizeof(sp)); sp.size = sizeof(sp); sp.flags = LKL_SPAWN_F_CONSOLE; sp.path = "/bin/true";
        r = ctlk(LKL_CTL_SPAWN, &sp);
        CHECK(sane_errno(r)); if (cold) CHECK_EQ(r, LKL_ENXIO);
        memset(&wa, 0, sizeof(wa)); wa.size = sizeof(wa);                       /* pid 0: the "empty pid" of the loop */
        r = ctlk(LKL_CTL_WAIT, &wa);
        CHECK(sane_errno(r)); if (cold) CHECK_EQ(r, LKL_ENXIO);
        for (k = 1; k <= 10; k++) {
            memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = k; sn.buf = big; sn.buf_len = sizeof(big);
            r = ctlk(LKL_CTL_SNAPSHOT, &sn);
            if (!sane_errno(r)) { fprintf(stderr, "%s SNAPSHOT kind %u -> %d\n", state_name, k, r); CHECK(sane_errno(r)); }
        }
        memset(&co, 0, sizeof(co)); co.size = sizeof(co); co.flags = LKL_CONSOLE_READ_OUT; co.buf = big; co.buf_len = 256;
        r = ctlk(LKL_CTL_CONSOLE, &co); CHECK(sane_errno(r)); if (cold) CHECK_EQ(r, LKL_ENXIO);
        co.flags = LKL_CONSOLE_WINSIZE; co.ws_rows = 24; co.ws_cols = 80;
        r = ctlk(LKL_CTL_CONSOLE, &co); CHECK(sane_errno(r)); if (cold) CHECK_EQ(r, LKL_ENXIO);
        memset(&fr, 0, sizeof(fr)); fr.size = sizeof(fr); fr.buf = big; fr.buf_len = 1024;
        r = ctlk(LKL_CTL_FRAME_READ, &fr);
        CHECK(sane_errno(r)); if (cold) CHECK_EQ(r, LKL_ENXIO);
    }
    if (cold) {      /* nothing below the ctl layer was reached while the core was cold */
        CHECK(!has("pinit")); CHECK(!has("cop")); CHECK(!has("frread")); CHECK(!has("snapc")); CHECK(!has("snapt")); CHECK(!has("cprep"));
        CHECK_EQ(m_console_ops, 0);
    }
}

static void test_procfail_op(void)
{
    struct lkl_ctl_boot_args b = good_boot();
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args rs = { sizeof(rs) };
    struct lkl_ctl_test_procfail_args pf;

    k1_fresh(); mocks_reset();
    memset(&pf, 0, sizeof(pf)); pf.size = sizeof(pf); pf.step = LKL_TEST_PROCFAIL_THREAD_PUBLISH; pf.count = 3;
    CHECK_EQ(ctlk(LKL_CTL_TEST_PROCFAIL, &pf), LKL_ENXIO);                   /* cold: no proc layer to arm */
    b = good_boot(); CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK_EQ(ctlk(LKL_CTL_TEST_PROCFAIL, &pf), 0); CHECK_EQ(m_pf_step, LKL_TEST_PROCFAIL_THREAD_PUBLISH); CHECK_EQ(m_pf_count, 3); CHECK_EQ(pf.out_hits[1], 7);
    pf.step = LKL_TEST_PROCFAIL_STEPS; CHECK_EQ(ctlk(LKL_CTL_TEST_PROCFAIL, &pf), LKL_EINVAL);
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &rs), 0);
}

/* guard.c: the BOOT-time table shadow reports intact tables as `ok` and names a stray write (table, offset, old and new bytes) on DEAD. */
static void test_guard_report(void)
{
    lkl_u64 *ops = (lkl_u64 *)&lkl_core_host_ops, *imp = (lkl_u64 *)&lkl_core_imports, *kb = (lkl_u64 *)&lkl_core_kabi;
    lkl_u64 o0 = ops[32], i0 = imp[3], k0 = kb[2];

    m_ringcat[0] = 0;
    lkl_guard_arm();
    lkl_guard_report();
    CHECK(strstr(m_ringcat, "core: GUARD tables ok words=0x0\n") != NULL);
    m_ringcat[0] = 0;
    ops[32] = 0xc3008b4865015a62ull; imp[3] ^= 1; kb[2] ^= 0x10;
    lkl_guard_report();
    CHECK(strstr(m_ringcat, "core: GUARD host_ops off=0x100 was=0x") != NULL);
    CHECK(strstr(m_ringcat, " now=0xc3008b4865015a62\n") != NULL);
    CHECK(strstr(m_ringcat, "core: GUARD imports off=0x18 was=0x") != NULL);
    CHECK(strstr(m_ringcat, "core: GUARD kabi off=0x10 was=0x") != NULL);
    CHECK(strstr(m_ringcat, "core: GUARD tables CHANGED words=0x3\n") != NULL);
    ops[32] = o0; imp[3] = i0; kb[2] = k0;
    m_ringcat[0] = 0;
    lkl_guard_report();
    CHECK(strstr(m_ringcat, "core: GUARD tables ok words=0x0\n") != NULL);
}

static void test_ctl_state_op_matrix(void)
{
    struct lkl_ctl_boot_args b = good_boot();
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args rs = { sizeof(rs) };
    struct lkl_ctl_test_args dead = { .size = sizeof(dead), .value = LKL_HOST_DEAD_INTERNAL };
    int r;

    /* 1. cold: INIT done, BOOT never called (the slot4 sequence), then BOOT must still work */
    k1_fresh(); mocks_reset();
    CHECK_EQ(state_now(), LKL_STATE_BOOTING); CHECK_EQ(lkl_keep.host_up, 0);
    matrix_ops("cold", 1, 0);
    CHECK_EQ(state_now(), LKL_STATE_BOOTING); CHECK_EQ(lkl_keep.host_up, 0);
    b = good_boot(); CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0); CHECK_EQ(state_now(), LKL_STATE_RUNNING);
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &rs), 0);

    /* 2. a BOOT that failed validation (cold, host never up) */
    k1_fresh(); mocks_reset(); b = good_boot(); b.ram_bytes = 1;
    r = ctlk(LKL_CTL_BOOT, &b); CHECK(r != 0 && sane_errno(r));
    CHECK_EQ(lkl_keep.host_up, 0);
    matrix_ops("boot-invalid", 1, 0);
    b = good_boot(); CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);       /* the failed attempt left the core bootable */
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &rs), 0);

    /* 3. RUNNING (bare boot, no process layer) */
    k1_fresh(); mocks_reset(); b = good_boot(); CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    matrix_ops("running", 0, 0);
    /* 4. HALTED: host layer torn down again, console rings still readable */
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(state_now(), LKL_STATE_HALTED);
    matrix_ops("halted", 0, 0);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &rs), 0);
    /* 5. DEAD (host layer still up until the drain) */
    k1_fresh(); mocks_reset(); b = good_boot(); CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK_EQ(ctlk(LKL_CTL_TEST_DEAD, &dead), 0); CHECK_EQ(state_now(), LKL_STATE_DEAD);
    matrix_ops("dead", 0, 0);
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &rs), 0);
}

/* The compositor's input hook: LKL_CTL_BRIDGE / LKL_BRIDGE_A_INPUT must reach lkl_dev_input_post with the caller's kind and events, in order, followed by the batch's EV_SYN / SYN_REPORT, whatever the other
 * fields of the call hold; a malformed batch or a core that does not run is refused before anything is posted. */
static void test_bridge_input_op(void)
{
    struct lkl_ctl_boot_args b = good_boot();
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args rs = { sizeof(rs) };
    struct lkl_ctl_bridge_args a;
    lkl_u32 k;

    k1_fresh(); mocks_reset(); b = good_boot(); CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0); CHECK_EQ(state_now(), LKL_STATE_RUNNING);
    for (k = 0; k <= LKL_INPUT_GAMEPAD_4; k++) {
        lkl_u32 n;

        for (n = 1; n <= LKL_INPUT_BATCH_MAX; n += 7) {
            lkl_u32 i, calls0 = m_in_calls;

            memset(&a, 0, sizeof(a));
            a.size = sizeof(a); a.action = LKL_BRIDGE_A_INPUT; a.input_kind = k; a.input_n = n;
            for (i = 0; i < n; i++) { a.input[i].type = (lkl_u16)(3 + i); a.input[i].code = (lkl_u16)(0x10 + i); a.input[i].value = -(int)(100 * (k + 1) + i); }
            CHECK_EQ(ctlk(LKL_CTL_BRIDGE, &a), 0);
            CHECK_EQ(m_in_calls, calls0 + 1); CHECK_EQ(m_in_kind, k); CHECK_EQ(m_in_n, n + 1);
            for (i = 0; i < n; i++)
                CHECK(m_in_ev[i].type == 3 + i && m_in_ev[i].code == 0x10 + i && m_in_ev[i].value == -(int)(100 * (k + 1) + i));
            CHECK(m_in_ev[n].type == 0 && m_in_ev[n].code == 0 && m_in_ev[n].value == 0);   /* EV_SYN / SYN_REPORT closes the batch */
        }
    }
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.action = LKL_BRIDGE_A_INPUT; a.input_kind = LKL_INPUT_TABLET;
    { lkl_u32 calls0 = m_in_calls;
      a.input_n = 0; CHECK_EQ(ctlk(LKL_CTL_BRIDGE, &a), LKL_EINVAL);
      a.input_n = LKL_INPUT_BATCH_MAX + 1; CHECK_EQ(ctlk(LKL_CTL_BRIDGE, &a), LKL_EINVAL);
      CHECK_EQ(m_in_calls, calls0); }
    { lkl_u32 calls0 = m_pad_calls;
      a.action = LKL_BRIDGE_A_PAD_PRESENT; a.input_kind = LKL_INPUT_GAMEPAD_4;
      a.input_n = 2; CHECK_EQ(ctlk(LKL_CTL_BRIDGE, &a), LKL_EINVAL);
      CHECK_EQ(m_pad_calls, calls0);
      memcpy(a.pad_name, "DualSense Wireless Controller", sizeof("DualSense Wireless Controller"));
      a.input_n = 1; CHECK_EQ(ctlk(LKL_CTL_BRIDGE, &a), 0);
      CHECK_EQ(m_pad_calls, calls0 + 1); CHECK_EQ(m_pad_kind, LKL_INPUT_GAMEPAD_4); CHECK_EQ(m_pad_present, 1);
      CHECK_EQ(strcmp(m_pad_name, "DualSense Wireless Controller"), 0);
      a.input_n = 0; CHECK_EQ(ctlk(LKL_CTL_BRIDGE, &a), 0);
      CHECK_EQ(m_pad_calls, calls0 + 2); CHECK_EQ(m_pad_present, 0); }
    a.action = LKL_BRIDGE_A_PAD_RUMBLE;
    CHECK_EQ(ctlk(LKL_CTL_BRIDGE, &a), 0);
    CHECK_EQ(a.rumble[0].strong, 0);
    CHECK_EQ(a.rumble[3].strong, 0xabc0);
    CHECK_EQ(a.rumble[3].weak, 0x1230);
    a.action = LKL_BRIDGE_A_PAD_DS4_RUMBLE; a.input_kind = LKL_INPUT_TABLET;
    CHECK_EQ(ctlk(LKL_CTL_BRIDGE, &a), LKL_EINVAL);
    a.input_kind = LKL_INPUT_GAMEPAD_2; a.ds4.addr_lo = 0x5f3d; a.ds4.strong = 0xc0;
    CHECK_EQ(ctlk(LKL_CTL_BRIDGE, &a), LKL_ENXIO);     /* no Bluetooth poller in this build: the frontend keeps scePadSetVibration */
    a.action = LKL_BRIDGE_A_PAD_RUMBLE;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(ctlk(LKL_CTL_BRIDGE, &a), LKL_ENXIO);
    a.action = LKL_BRIDGE_A_INPUT;
    { lkl_u32 calls0 = m_in_calls;
      a.input_n = 1; CHECK(ctlk(LKL_CTL_BRIDGE, &a) != 0);                                   /* HALTED: nothing posted */
      CHECK_EQ(m_in_calls, calls0); }
    CHECK_EQ(ctlk(LKL_CTL_RESET, &rs), 0);
}

static void test_proc_and_snapshot(void)
{
    struct lkl_ctl_boot_args b = good_boot();
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    struct lkl_ctl_spawn_args sp;
    struct lkl_ctl_wait_args wa;
    struct lkl_ctl_snapshot_args sn;
    struct lkl_ctl_state_args st = { .size = sizeof(st) };
    struct lkl_proc_pid1_exit px = { 1, 0, 0, 0 };
    static char tasks[sizeof(struct lkl_snap_tasks) + 5 * sizeof(struct lkl_snap_task)];
    struct lkl_snap_core core;
    struct lkl_snap_tasks *th = (struct lkl_snap_tasks *)tasks;

    /* bare boot (K1 mode): no endpoints, SPAWN/WAIT refused */
    k1_fresh(); mocks_reset();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(!has("pinit")); CHECK_EQ(lkl_keep.proc_up, 0);
    memset(&sp, 0, sizeof(sp)); sp.size = sizeof(sp);
    CHECK_EQ(ctlk(LKL_CTL_SPAWN, &sp), LKL_ENXIO);
    memset(&wa, 0, sizeof(wa)); wa.size = sizeof(wa);
    CHECK_EQ(ctlk(LKL_CTL_WAIT, &wa), LKL_ENXIO);
    memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_CORE; sn.buf = &core; sn.buf_len = sizeof(core);
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);                    /* zeros but valid: nothing to query yet */
    CHECK_EQ(core.proc_live, 0); CHECK_EQ(core.state, LKL_STATE_RUNNING); CHECK_EQ(core.version, 1);
    CHECK(!has("snapc"));
    sn.kind = 99;
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), LKL_ENOSYS);
    m_nkthread = 1;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* boot with PID 1 */
    k1_fresh(); mocks_reset(); b = good_boot();
    b.init_path = "/sbin/init";
    { static const char av[] = "init\0--x\0", ev[] = "A=1\0B=2\0";
      b.argv_buf = av; b.argv_len = sizeof(av) - 1; b.argc = 2; b.envp_buf = ev; b.envp_len = sizeof(ev) - 1; b.envc = 2;
      CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0); }
    CHECK(strcmp(trace, "hinit,cinit,dinit,dadd,dadd,linit,mm,start,pinit,pstart,frinit,") == 0);
    CHECK(strcmp(m_pstart_path, "/sbin/init") == 0);
    CHECK(strcmp(m_pstart_args, "Ainit;A--x;EA=1;EB=2;") == 0);
    CHECK_EQ(lkl_keep.proc_up, 1);
    CHECK_EQ(m_pcfg.boot_td, k1_td());
    CHECK_EQ(m_pcfg.linux64_vec, (void *)(unsigned long)lkl_keep.linux64_vec);
    CHECK_EQ(m_pcfg.host_ops, &lkl_core_host_ops);
    /* test-vfs with PID 1 up: every Linux call from an unbound controller thread is -EPERM, so the op must run under the launcher */
    {
        struct lkl_ctl_test_vfs_args *tv = calloc(1, sizeof(*tv));
        tv->size = sizeof(*tv); tv->mode = LKL_TEST_VFS_STAT_READ; strcpy(tv->path, "/root/etc/os-release");
        sc_eperm_all = 1;
        CHECK_EQ(ctlk(LKL_CTL_TEST_VFS, tv), 0);
        CHECK_EQ(tv->out_step, 0); CHECK_EQ(tv->out_linux_errno, 0); CHECK_EQ(tv->out_bytes, 12);
        {   /* a missing file with processes up: its real ENOENT at the open step, and no fallback mount of the disk */
            int calls = sc_calls;
            strcpy(tv->path, "/mnt/nope.json");
            CHECK_EQ(ctlk(LKL_CTL_TEST_VFS, tv), 0);
            CHECK_EQ(tv->out_step, 2); CHECK_EQ(tv->out_linux_errno, 2);
            CHECK_EQ(sc_calls - calls, 1);
        }
        sc_eperm_all = 0;
        free(tv);
    }
    m_pcfg.proc_vec_inc(); m_pcfg.proc_vec_inc();                /* endpoints accounted as processes on a blob vector */
    memset(&sn, 0, sizeof(sn));
    {
        struct lkl_ctl_lifecycle_args lc = { .size = sizeof(lc) };
        CHECK_EQ(ctlk(LKL_CTL_LIFECYCLE, &lc), 0);
        CHECK_EQ(lc.nproc_vec, 2);
        m_pcfg.proc_vec_dec(); m_pcfg.proc_vec_dec();
        CHECK_EQ(ctlk(LKL_CTL_LIFECYCLE, &lc), 0);
        CHECK_EQ(lc.nproc_vec, 0);
    }
    CHECK_EQ(state_now(), LKL_STATE_RUNNING);

    /* SPAWN / WAIT pass through with the caller's struct (kernel and user pointers) */
    memset(&sp, 0, sizeof(sp)); sp.size = sizeof(sp); sp.argc = 5; sp.path = "/bin/true";
    trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_SPAWN, &sp), 0);
    CHECK_EQ(sp.out_pid, 42); CHECK_EQ(sp.out_linux_errno, 5); CHECK(strcmp(trace, "spawn,") == 0);
    sp.size = 8;
    CHECK_EQ(ctlk(LKL_CTL_SPAWN, &sp), LKL_EINVAL);
    memset(&wa, 0, sizeof(wa)); wa.size = sizeof(wa); wa.pid = 42;
    CHECK_EQ(ctlk(LKL_CTL_WAIT, &wa), 0);
    CHECK_EQ(wa.out_pid, 42); CHECK_EQ(wa.out_status, 7 << 8);
    wa.options = 99;
    CHECK_EQ(ctlk(LKL_CTL_WAIT, &wa), LKL_EINTR);                /* signal: EINTR, no copy-out needed */
    {
        struct lkl_sys_ctl_args u = { LKL_CTL_SPAWN, 0, &sp };
        sp.size = sizeof(sp);
        CHECK_EQ(lkl_ctl_entry(k1_td(), &u), 0);                 /* user-pointer path */
    }

    /* SNAPSHOT core / tasks */
    memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_CORE; sn.buf = &core; sn.buf_len = sizeof(core);
    trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK(has("snapc,")); CHECK_EQ(core.proc_live, 3); CHECK_EQ(core.vec_syscalls, 1234);
    CHECK_EQ(core.state, LKL_STATE_RUNNING); CHECK_EQ(sn.out_len, sizeof(core)); CHECK_EQ(core.size, sizeof(core));
    CHECK_EQ(core.boot_flags, 0); CHECK_EQ(core.fast_enabled, 0);   /* readback: the BOOT of this case had no flags */
    CHECK_EQ(core.ram_alloc_ns, 1); CHECK_EQ(core.ram_alloc_calls, 3);   /* host counters reported without the proc layer */
    CHECK_EQ(core.host_nkthread, m_nkthread); CHECK_EQ(core.host_nparked, 0);   /* host stats are reported while RUNNING too, without a thread dump */
    {                                                                  /* LKL_SNAPF_THREADS: the thread table is dumped to the ring even while RUNNING, only when asked */
        unsigned d1 = m_thread_dumps;

        CHECK_EQ(d1, m_thread_dumps);                                  /* (the plain RUNNING snapshot above dumped nothing) */
        memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_CORE; sn.buf = &core; sn.buf_len = sizeof(core);
        sn.reserved[0] = LKL_SNAPF_THREADS;
        CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
        CHECK_EQ(core.state, LKL_STATE_RUNNING);
        CHECK_EQ(m_thread_dumps, d1 + 1);
        sn.reserved[0] = 0;
        CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
        CHECK_EQ(m_thread_dumps, d1 + 1);
    }
    sn.buf_len = 16; memset(&core, 0, sizeof(core));
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);                    /* truncated copy, out_len = full size */
    CHECK_EQ(sn.out_len, sizeof(core)); CHECK_EQ(core.size, 0 + (unsigned)sizeof(core));
    memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_TASKS; sn.buf = tasks; sn.buf_len = sizeof(tasks);
    memset(tasks, 0, sizeof(tasks));
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(th->count, 3); CHECK_EQ(th->total, 3); CHECK_EQ(th->entry_size, sizeof(struct lkl_snap_task)); CHECK_EQ(th->version, 2); CHECK_EQ(sizeof(struct lkl_snap_task), 168);
    CHECK_EQ(sn.out_len, sizeof(*th) + 3 * sizeof(struct lkl_snap_task));
    CHECK_EQ(th->entries[2].linux_pid, 102); CHECK_EQ(th->entries[2].utime_ns, 3000000); CHECK_EQ(th->entries[1].stime_ns, 1000);
    m_task_total = 9;                                            /* more than the buffer holds: count capped, total honest */
    memset(tasks, 0, sizeof(tasks)); sn.buf_len = sizeof(tasks);
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
    CHECK_EQ(th->count, 5); CHECK_EQ(th->total, 9);
    sn.buf_len = 8;
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), LKL_EINVAL);           /* cannot hold the header */

    /* PID 1 exit hooks */
    st.flags = ~0u;
    CHECK_EQ(ctlk(LKL_CTL_STATE, &st), 0);
    CHECK_EQ(st.flags, 0);
    m_pcfg.on_pid1_exit(&px);
    CHECK_EQ(lkl_keep.pid1_orderly, 1);
    CHECK_EQ(ctlk(LKL_CTL_STATE, &st), 0);
    CHECK_EQ(st.state, LKL_STATE_RUNNING);
    CHECK_EQ(st.flags, LKL_STATE_F_PID1_ORDERLY);
    px.orderly = 0; px.exit_signal = 9;
    /* PID 1 ending while HALT drains a live guest (HALT refuses it the lease): not a crash, no DEAD (DEAD would unwind the lease owner and fail the quiesce) */
    CHECK(lkl_state_cas(LKL_STATE_RUNNING, LKL_STATE_HALTING));
    m_pcfg.on_pid1_exit(&px);
    CHECK_EQ(state_now(), LKL_STATE_HALTING); CHECK_EQ(lkl_keep.dead_reason, 0);
    CHECK(lkl_state_cas(LKL_STATE_HALTING, LKL_STATE_RUNNING));
    m_pcfg.on_pid1_exit(&px);
    CHECK_EQ(ctlk(LKL_CTL_STATE, &st), 0);
    CHECK_EQ(st.state, LKL_STATE_DEAD); CHECK_EQ(st.dead_reason, LKL_CORE_DEAD_PID1);
    /* DEAD: snapshots do not call into Linux */
    trace[0] = 0;
    memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_CORE; sn.buf = &core; sn.buf_len = sizeof(core);
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0); CHECK(!has("snapc")); CHECK_EQ(core.state, LKL_STATE_DEAD);
    /* drain: endpoints first, then the rest */
    m_nkthread = 1; m_pfini_busy = 2; trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    CHECK(strcmp(trace, "frfini,pwake,pwake,pwake,pfini,dfini,cfini,mrel,hfini,") == 0);
    CHECK_EQ(lkl_keep.proc_up, 0);
    CHECK_EQ(ctlk(LKL_CTL_STATE, &st), 0);
    CHECK_EQ(st.flags, 0);

    /* HALT of a running core with endpoints: waiters woken before LKL halts, then fini */
    k1_fresh(); mocks_reset(); b = good_boot(); b.init_path = "/sbin/init";
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_nkthread = 1; trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    /* the orderings that matter, not the incidental trace: waiters woken, the launcher unmounts, THEN the endpoints may unwind (dnu), and only after
     * that frame/proc/dev/console go before RAM is released and the host layer finishes */
    CHECK(trace_in_order("pwake,lrun,dnu,frfini,pfini,dfini,cfini,mrel,hfini"));
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* init failures: DEAD, drained by RESET */
    k1_fresh(); mocks_reset(); b = good_boot(); b.init_path = "/sbin/init"; m_pinit_err = LKL_ENOMEM;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_ENOMEM);
    CHECK_EQ(state_now(), LKL_STATE_DEAD); CHECK_EQ(lkl_keep.proc_up, 0);
    k1_fresh(); mocks_reset(); b = good_boot(); b.init_path = "/sbin/init"; m_pstart_err = LKL_EINVAL;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_EINVAL);                /* exec of PID 1 failed (Linux errno 2 reported by core/proc) */
    CHECK_EQ(state_now(), LKL_STATE_DEAD); CHECK_EQ(lkl_keep.proc_up, 1);
    m_nkthread = 1;
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    /* malformed init arguments are refused before anything starts */
    k1_fresh(); mocks_reset(); b = good_boot(); b.init_path = "/sbin/init";
    { static const char av[] = "a\0b"; b.argv_buf = av; b.argv_len = 3; b.argc = 2; }   /* last string unterminated */
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_EINVAL);
    CHECK(!has("pinit"));
    CHECK_EQ(state_now(), LKL_STATE_DEAD);                       /* BOOT passed LKL start already: drained by RESET */
}

static void test_swap_and_grow(void)
{
    struct lkl_ctl_boot_args b;
    unsigned char expected[4096] = { [1024] = 1, [1028] = 0x34, [1029] = 0x12 };
    static const char *steps[] = { "node", "open", "write", "fsync", "swapon" };
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };

    memcpy(expected + 4086, "SWAPSPACE2", 10);
    for (unsigned fail = 0; fail <= 5; fail++) {
        k1_fresh(); mocks_reset(); b = good_boot();
        b.flags = LKL_BOOT_F_MOUNT_ROOT; /* read-only root; no EARLY_MOUNTS */
        b.init_path = "/sbin/init";
        b.disks[1].flags = LKL_BOOT_F_DISK_SWAP;
        b.disks[1].size = 0x1235ULL * 4096;
        sc_swap_fail = fail;
        CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), fail ? LKL_BOOT_ERR_SWAP : 0);
        if (fail) {
            char line[96];
            snprintf(line, sizeof(line), "core: swap /dev/vdb failed step=%s errno=5\n", steps[fail - 1]);
            CHECK(strstr(m_ringcat, line) != NULL);
            CHECK_EQ(state_now(), LKL_STATE_DEAD);
            CHECK(!has("pinit") && !strstr(sc_log, "chroot:"));
            if (fail >= 3) CHECK(strstr(sc_log, "swap-close;") != NULL);
        } else {
            CHECK(memcmp(sc_swap_header, expected, sizeof(expected)) == 0);
            CHECK(strstr(sc_log, "mount:/dev/vda>/rootext4:ro;") != NULL);
            CHECK(strstr(sc_log, "swap-open:/dev/vdb;swap-write;swap-fsync;swap-close;swapon:/dev/vdb;chdir:/root;") != NULL);
            CHECK(has("pstart"));
            m_nkthread = 1;
            CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
        }
    }

    for (unsigned test = 0; test < 5; test++) {
        k1_fresh(); mocks_reset(); b = good_boot();
        b.flags = LKL_BOOT_F_MOUNT_ROOT;
        b.init_path = "/sbin/init";
        b.root_part = 2;
        b.disks[0].flags = test == 0 ? 0 : LKL_BOOT_F_DISK_GROW;
        sc_ext4_super[0x05] = 0x10; /* 4096 blocks (16 MiB), little-endian */
        sc_ext4_super[0x18] = 2;    /* 4 KiB block size */
        sc_ext4_super[0x38] = 0x53;
        sc_ext4_super[0x39] = 0xef;
        sc_device_bytes = test == 1 ? 16 << 20 : 32 << 20;
        if (test == 2) {
            sc_ext4_super[0x60] = 0x80;
            sc_ext4_super[0x150] = 1; /* nonzero high count: do not shrink */
        }
        sc_resize_err = test == 4 ? -5 : 0;
        CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), test == 4 ? LKL_EIO : 0);
        CHECK_EQ(sc_resize_target, test >= 3 ? 8192 : 0);
        if (test == 4)
            CHECK(strstr(m_ringcat, "core: rootfs grow resize ext4 /root failed errno=5\n") != NULL);
        if (test == 3)
            CHECK(strstr(sc_log, "mount:/dev/vda2>/rootext4:rw;resize;chdir:/root;") != NULL);
        if (test == 4)
            CHECK(!has("pinit") && !strstr(sc_log, "chroot:"));
    }
}

static void test_rootfs_console_frame(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_spawn_args sp;
    struct lkl_ctl_console_args ca;
    struct lkl_ctl_frame_read_args fr;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    static const struct lkl_boot_mount mounts[2] = {
        { 1, 0, "ext4", "/mnt" }, { 0, LKL_BOOT_F_DISK_RO, NULL, "/media" } };
    static char buf[16];

    /* BOOT with the root: mount sysfs, nodes, root ro (disk 0 is ro), extra rw (disk 1), switch root, THEN pid 1 */
    k1_fresh(); mocks_reset(); b = good_boot();
    b.flags = LKL_BOOT_F_MOUNT_ROOT; b.root_disk = 0; b.root_fstype = NULL; b.mounts = mounts; b.nmounts = 2;
    b.init_path = "/mnt/fixtures/init";
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK(strcmp(trace, "hinit,cinit,dinit,dadd,dadd,linit,mm,start,pinit,pstart,frinit,") == 0);
    CHECK(strstr(sc_log, "mkdir:/sysfs;") != NULL);
    CHECK(strstr(sc_log, "mount:none>/sysfs") != NULL);
    CHECK(strstr(sc_log, "mknod:/dev/vda;mkdir:/root;") != NULL);
    CHECK(strstr(sc_log, "mount:/dev/vda>/rootext4:ro;") != NULL);              /* root of a read-only disk is read-only */
    CHECK_EQ(m_thread_creates, 1); CHECK_EQ(m_thread_ran, 1);                  /* the root step runs on its own short-lived kthread (legacy binding must not stay on the controller) */
    CHECK(strstr(sc_log, "mount:/dev/vdb>/root/mntext4:rw;") != NULL);          /* extras sit below /root, before the pivot */
    CHECK(strstr(sc_log, "mount:/dev/vda>/root/mediaext4:ro;") != NULL);        /* NULL fstype = ext4; ro disk */
    CHECK(strstr(sc_log, "chdir:/root;mount:.>/:rwM;chroot:.;chdir:/;") != NULL);
    {
        const char *rootm = strstr(sc_log, "mount:/dev/vda>/rootext4"), *extra = strstr(sc_log, "/root/mntext4"),
                   *move = strstr(sc_log, "mount:.>/:rwM;"), *piv = strstr(sc_log, "chroot:");
        CHECK(rootm && extra && move && piv && rootm < extra && extra < move && move < piv);
    }
    /* console/frame wiring: spawn_prepare hook, launcher_run hook, console op, frame read */
    CHECK(m_pcfg.spawn_prepare == lkl_console_spawn_prepare);
    CHECK(m_frame_cfg.run_bound == lkl_proc_launcher_run);
    memset(&ca, 0, sizeof(ca)); ca.size = sizeof(ca); ca.flags = LKL_CONSOLE_READ_OUT; ca.buf = buf; ca.buf_len = sizeof(buf);
    CHECK_EQ(ctlk(LKL_CTL_CONSOLE, &ca), 0); CHECK_EQ(ca.out_len, 8); CHECK_EQ(m_console_last_flags, LKL_CONSOLE_READ_OUT);
    ca.buf_len = 77; CHECK_EQ(ctlk(LKL_CTL_CONSOLE, &ca), LKL_EINTR);
    ca.size = 8; CHECK_EQ(ctlk(LKL_CTL_CONSOLE, &ca), LKL_EINVAL);
    memset(&fr, 0, sizeof(fr)); fr.size = sizeof(fr);
    CHECK_EQ(ctlk(LKL_CTL_FRAME_READ, &fr), 0); CHECK_EQ(fr.out_width, 640); CHECK_EQ(fr.out_len, 7);
    m_frame_read_err = 28; CHECK_EQ(ctlk(LKL_CTL_FRAME_READ, &fr), 28); CHECK_EQ(fr.out_height, 480);   /* out fields survive errors */
    m_frame_read_err = 0;
    memset(&sp, 0, sizeof(sp)); sp.size = sizeof(sp); sp.path = "/bin/true"; sp.flags = LKL_SPAWN_F_CONSOLE;
    CHECK_EQ(ctlk(LKL_CTL_SPAWN, &sp), 0);
    m_nkthread = 1;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK(!m_frame_up && !m_console_up);                                         /* torn down with the rest */
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* the root mount fails: DEAD for RESET (LKL runs without the requested root), no PID 1 */
    k1_fresh(); mocks_reset(); b = good_boot();
    b.flags = LKL_BOOT_F_MOUNT_ROOT; b.mounts = mounts; b.nmounts = 1; b.init_path = "/sbin/init"; sc_mount_err = -2;
    CHECK(ctlk(LKL_CTL_BOOT, &b) != 0);
    CHECK_EQ(state_now(), LKL_STATE_DEAD); CHECK(!has("pinit"));
    k1_fresh(); mocks_reset(); b = good_boot();
    b.flags = LKL_BOOT_F_MOUNT_ROOT; b.init_path = "/sbin/init"; sc_chroot_err = -5;
    CHECK(ctlk(LKL_CTL_BOOT, &b) != 0); CHECK_EQ(state_now(), LKL_STATE_DEAD); CHECK(!has("pinit"));
    k1_fresh(); mocks_reset(); b = good_boot();
    b.flags = LKL_BOOT_F_MOUNT_ROOT; b.init_path = "/sbin/init"; sc_move_err = -5;
    CHECK(ctlk(LKL_CTL_BOOT, &b) != 0); CHECK_EQ(state_now(), LKL_STATE_DEAD); CHECK(!has("pinit"));
    CHECK(strstr(sc_log, "mount:.>/:rwM;") != NULL); CHECK(strstr(sc_log, "chroot:") == NULL);

    /* distribution roots (B12): a partition of the root disk, mount data for the root, partitions of extra mounts */
    {
        static const struct lkl_boot_mount ms[3] = {
            { 1, LKL_BOOT_MOUNT_PART(3), "vfat", "/boot/efi", "umask=0077" },
            { 1, LKL_BOOT_MOUNT_PART(255) | LKL_BOOT_MOUNT_F_RO, NULL, "/data", NULL },
            { 1, 0, NULL, "/whole", NULL } };
        k1_fresh(); mocks_reset(); b = good_boot();
        b.disks[0].flags = 0;
        b.flags = LKL_BOOT_F_MOUNT_ROOT; b.root_fstype = "btrfs"; b.root_part = 2; b.root_opts = "subvol=root,compress=zstd:1";
        b.mounts = ms; b.nmounts = 3; b.init_path = "/sbin/init";
        CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
        CHECK(strstr(sc_log, "mknod:/dev/vda2;mkdir:/root;") != NULL);                                    /* the partition's node, not the whole disk's */
        CHECK(strstr(sc_log, "mount:/dev/vda2>/rootbtrfs:rw{subvol=root,compress=zstd:1};") != NULL);     /* + the mount data */
        CHECK(strstr(sc_log, "mknod:/dev/vdb3;") != NULL); CHECK(strstr(sc_log, "mount:/dev/vdb3>/root/boot/efivfat:rw{umask=0077};") != NULL);
        CHECK(strstr(sc_log, "mknod:/dev/vdb255;") != NULL); CHECK(strstr(sc_log, "mount:/dev/vdb255>/root/dataext4:ro;") != NULL);   /* the partition bits never reach mount(2) flags: only RO does */
        CHECK(strstr(sc_log, "mount:/dev/vdb>/root/wholeext4:rw;") != NULL);                              /* part 0 = the whole disk as before */
        CHECK(strstr(sc_log, "/sysfs/devices/virtio-mmio-cmdline/virtio-mmio.0/virtio0/block/vda/vda2/dev") == NULL);   /* (the mock does not log opens: the node number proves the path was built) */
        /* validation: the root fields need MOUNT_ROOT, a partition is 1..255, reserved is zero, the data string is bounded; extra mounts: no partition on a tmpfs, no bits above 23 */
        {
            struct lkl_ctl_boot_args g;
            static char longopts[LKL_BOOT_ROOT_OPTS_MAX + 8];
            static const struct lkl_boot_mount tm[1] = { { 0, LKL_BOOT_MOUNT_F_TMPFS | LKL_BOOT_MOUNT_PART(1), NULL, "/tmp", NULL } };
            static const struct lkl_boot_mount hi[1] = { { 0, 0x01000000u, NULL, "/x", NULL } };
            k1_fresh(); mocks_reset(); g = good_boot(); g.root_part = 1;
            CHECK_EQ(ctlk(LKL_CTL_BOOT, &g), LKL_EINVAL);                                                 /* no MOUNT_ROOT */
            k1_fresh(); mocks_reset(); g = good_boot(); g.root_opts = "subvol=root";
            CHECK_EQ(ctlk(LKL_CTL_BOOT, &g), LKL_EINVAL);
            k1_fresh(); mocks_reset(); g = good_boot(); g.flags = LKL_BOOT_F_MOUNT_ROOT; g.init_path = "/sbin/init"; g.root_part = 256;
            CHECK_EQ(ctlk(LKL_CTL_BOOT, &g), LKL_EINVAL);
            k1_fresh(); mocks_reset(); g = good_boot(); g.flags = LKL_BOOT_F_MOUNT_ROOT; g.init_path = "/sbin/init"; g.root_reserved = 1;
            CHECK_EQ(ctlk(LKL_CTL_BOOT, &g), LKL_EINVAL);
            memset(longopts, 'x', sizeof(longopts) - 1);
            k1_fresh(); mocks_reset(); g = good_boot(); g.flags = LKL_BOOT_F_MOUNT_ROOT; g.init_path = "/sbin/init"; g.root_opts = longopts;
            CHECK(ctlk(LKL_CTL_BOOT, &g) != 0);                                                           /* data string longer than the buffer */
            k1_fresh(); mocks_reset(); g = good_boot(); g.flags = LKL_BOOT_F_MOUNT_ROOT; g.init_path = "/sbin/init"; g.mounts = tm; g.nmounts = 1;
            CHECK_EQ(ctlk(LKL_CTL_BOOT, &g), LKL_EINVAL);
            k1_fresh(); mocks_reset(); g = good_boot(); g.flags = LKL_BOOT_F_MOUNT_ROOT; g.init_path = "/sbin/init"; g.mounts = hi; g.nmounts = 1;
            CHECK_EQ(ctlk(LKL_CTL_BOOT, &g), LKL_EINVAL);
        }
    }

    /* root assembly by source-string mounts (B14: ostree deployment bind, SteamOS /etc overlay + offload binds): run in order after the extra mounts, then the switch moves `newroot` */
    {
        static const struct lkl_boot_xmount xs[6] = {
            { LKL_BOOT_XMOUNT_F_BIND | LKL_BOOT_XMOUNT_F_MKDIR, 0, "/root/ostree/deploy/os/deploy/c.0", NULL, "/newroot", NULL },
            { LKL_BOOT_XMOUNT_F_BIND | LKL_BOOT_XMOUNT_F_RO, 0, "/newroot/usr", NULL, "/newroot/usr", NULL },
            { LKL_BOOT_XMOUNT_F_BIND | LKL_BOOT_XMOUNT_F_REC | LKL_BOOT_XMOUNT_F_PRIVATE, 0, "/root", NULL, "/newroot/sysroot", NULL },
            { 0, 0, "overlay", "overlay", "/newroot/etc", "lowerdir=/root/etc,upperdir=/root/var/lib/overlays/etc/upper,workdir=/root/var/lib/overlays/etc/work" },
            { LKL_BOOT_XMOUNT_F_DISK | LKL_BOOT_XMOUNT_PART(7) | LKL_BOOT_XMOUNT_F_NOSUID, 1, NULL, "ext4", "/newroot/var", "data=ordered" },
            { LKL_BOOT_XMOUNT_F_MKDIR, 0, "erofs-image", "erofs", "/cfs", NULL } };
        struct lkl_ctl_boot_args g;
        k1_fresh(); mocks_reset(); g = good_boot();
        g.disks[0].flags = 0;
        g.flags = LKL_BOOT_F_MOUNT_ROOT; g.root_part = 3; g.init_path = "/sbin/init";
        g.xmounts = xs; g.nxmounts = 6; g.newroot = "/newroot";
        CHECK_EQ(ctlk(LKL_CTL_BOOT, &g), 0);
        CHECK(strstr(sc_log, "mount:/dev/vda3>/rootext4:rw;mkdir:/newroot;mount:/root/ostree/deploy/os/deploy/c.0>/newroot:rwB;") != NULL);
        CHECK(strstr(sc_log, "mount:/newroot/usr>/newroot/usr:rwB;mount:>/newroot/usr:roBm;") != NULL);                /* a read-only bind is remounted read-only */
        CHECK(strstr(sc_log, "mount:/root>/newroot/sysroot:rwBR;mount:>/newroot/sysroot:rwP;") != NULL);               /* --rbind, then MS_PRIVATE */
        CHECK(strstr(sc_log, "mount:overlay>/newroot/etcoverlay:rw{lowerdir=/root/etc,upperdir=/root/var/lib/overlays/etc/upper,workdir=/root/var/lib/overlays/etc/work};") != NULL);
        CHECK(strstr(sc_log, "mknod:/dev/vdb7;") != NULL); CHECK(strstr(sc_log, "mount:/dev/vdb7>/newroot/varext4:rwS{data=ordered};") != NULL);   /* a partition of a disk, nosuid */
        CHECK(strstr(sc_log, "mkdir:/cfs;mount:erofs-image>/cfserofs:rw;") != NULL);
        CHECK(strstr(sc_log, "chdir:/newroot;mount:.>/:rwM;chroot:.;") != NULL);                                        /* the switch moves newroot, not /root */
        CHECK(strstr(sc_log, "chdir:/root;") == NULL);
        /* validation */
        {
            static const struct lkl_boot_xmount badflag[1] = { { 0x40000u, 0, "x", "tmpfs", "/m", NULL } };
            static const struct lkl_boot_xmount nosrc[1] = { { LKL_BOOT_XMOUNT_F_BIND, 0, NULL, NULL, "/m", NULL } };
            static const struct lkl_boot_xmount relpath[1] = { { 0, 0, "x", "tmpfs", "m", NULL } };
            static const struct lkl_boot_xmount relsrc[1] = { { LKL_BOOT_XMOUNT_F_BIND, 0, "x", NULL, "/m", NULL } };
            static const struct lkl_boot_xmount baddisk[1] = { { LKL_BOOT_XMOUNT_F_DISK, 9, NULL, "ext4", "/m", NULL } };
            static const struct lkl_boot_xmount partnodisk[1] = { { LKL_BOOT_XMOUNT_PART(2), 0, "x", "ext4", "/m", NULL } };
            static const struct lkl_boot_xmount recnobind[1] = { { LKL_BOOT_XMOUNT_F_REC, 0, "x", "ext4", "/m", NULL } };
            static const struct lkl_boot_xmount diskbind[1] = { { LKL_BOOT_XMOUNT_F_DISK | LKL_BOOT_XMOUNT_F_BIND, 0, "/x", NULL, "/m", NULL } };
            static const struct lkl_boot_xmount *bad[] = { badflag, nosrc, relpath, relsrc, baddisk, partnodisk, recnobind, diskbind };
            unsigned k;

            for (k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
                k1_fresh(); mocks_reset(); g = good_boot(); g.flags = LKL_BOOT_F_MOUNT_ROOT; g.init_path = "/sbin/init"; g.xmounts = bad[k]; g.nxmounts = 1;
                CHECK_EQ(ctlk(LKL_CTL_BOOT, &g), LKL_EINVAL);
            }
            k1_fresh(); mocks_reset(); g = good_boot(); g.xmounts = xs; g.nxmounts = 1;
            CHECK_EQ(ctlk(LKL_CTL_BOOT, &g), LKL_EINVAL);                                                 /* no MOUNT_ROOT */
            k1_fresh(); mocks_reset(); g = good_boot(); g.newroot = "/newroot";
            CHECK_EQ(ctlk(LKL_CTL_BOOT, &g), LKL_EINVAL);
            k1_fresh(); mocks_reset(); g = good_boot(); g.flags = LKL_BOOT_F_MOUNT_ROOT; g.init_path = "/sbin/init"; g.newroot = "newroot";
            CHECK_EQ(ctlk(LKL_CTL_BOOT, &g), LKL_EINVAL);
            k1_fresh(); mocks_reset(); g = good_boot(); g.flags = LKL_BOOT_F_MOUNT_ROOT; g.init_path = "/sbin/init"; g.xmounts = xs; g.nxmounts = LKL_BOOT_MAX_XMOUNTS + 1;
            CHECK_EQ(ctlk(LKL_CTL_BOOT, &g), LKL_EINVAL);
            k1_fresh(); mocks_reset(); g = good_boot(); g.flags = LKL_BOOT_F_MOUNT_ROOT; g.init_path = "/sbin/init"; g.xmounts_pad = 1;
            CHECK_EQ(ctlk(LKL_CTL_BOOT, &g), LKL_EINVAL);
            sc_mount_err = 0;
        }
        /* a failing xmount reports its step and unwinds like a failing extra mount */
        k1_fresh(); mocks_reset(); g = good_boot(); g.disks[0].flags = 0;
        g.flags = LKL_BOOT_F_MOUNT_ROOT; g.init_path = "/sbin/init"; g.xmounts = &xs[5]; g.nxmounts = 1; g.newroot = "/newroot"; sc_mount_err = -12;
        CHECK_EQ(ctlk(LKL_CTL_BOOT, &g), LKL_ENOMEM);
        CHECK_EQ(state_now(), LKL_STATE_DEAD);
        CHECK(strstr(m_ringcat, "core: rootfs xmount /cfs type=erofs source=erofs-image failed errno=12\n") != NULL);
        CHECK(!has("pinit") && strstr(sc_log, "chdir:/newroot;") == NULL);

        k1_fresh(); mocks_reset(); g = good_boot(); g.disks[0].flags = 0;
        g.flags = LKL_BOOT_F_MOUNT_ROOT; g.init_path = "/sbin/init"; g.xmounts = xs; g.nxmounts = 1; g.newroot = "/newroot"; sc_move_err = -22;
        CHECK_EQ(ctlk(LKL_CTL_BOOT, &g), LKL_EINVAL);
        CHECK(strstr(m_ringcat, "core: rootfs move root mount /newroot failed errno=22\n") != NULL);
    }

    /* console init failure unwinds like any early BOOT failure */
    k1_fresh(); mocks_reset(); b = good_boot(); m_console_init_err = LKL_ENOMEM;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_ENOMEM);
    CHECK(strcmp(trace, "hinit,cinit,mrel,hfini,") == 0); CHECK_EQ(state_now(), LKL_STATE_BOOTING);

    /* mount flags/options/mkdir -p and the API mounts */
    {
        static const struct lkl_boot_mount ms[2] = {
            { 1, LKL_BOOT_MOUNT_F_NOSUID | LKL_BOOT_MOUNT_F_NODEV | LKL_BOOT_MOUNT_F_NOEXEC | LKL_BOOT_MOUNT_F_MKDIR, "vfat",
              "/var/lib/cloud/seed/nocloud", "umask=022" },
            { 1, 0, NULL, "/mnt", NULL } };
        k1_fresh(); mocks_reset(); b = good_boot();
        b.disks[0].flags = 0;                                                          /* writable root */
        b.flags = LKL_BOOT_F_MOUNT_ROOT | LKL_BOOT_F_EARLY_MOUNTS; b.mounts = ms; b.nmounts = 2; b.init_path = "/sbin/init";
        CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
        CHECK(strstr(m_pstart_args, "A/sbin/init;") != NULL);                                       /* no argv: argv[0] defaults to the init path */
        CHECK(strstr(sc_log, "mkdir:/root/var;mkdir:/root/var/lib;mkdir:/root/var/lib/cloud;mkdir:/root/var/lib/cloud/seed;"
                             "mkdir:/root/var/lib/cloud/seed/nocloud;") != NULL);          /* mkdir -p before the mount */
        CHECK(strstr(sc_log, "mount:/dev/vdb>/root/var/lib/cloud/seed/nocloudvfat:rwSDX{umask=022};") != NULL);
        CHECK(strstr(sc_log, "mount:/dev/vdb>/root/mntext4:rw;") != NULL);
        {
            const char *piv = strstr(sc_log, "chdir:/;"), *p1 = strstr(sc_log, "mount:proc>/procproc:rw;"),
                       *p2 = strstr(sc_log, "mount:sysfs>/syssysfs:rw;"), *p3 = strstr(sc_log, "mount:devtmpfs>/devdevtmpfs:rw;"),
                       *p4 = strstr(sc_log, "mount:devpts>/dev/ptsdevpts:rw{newinstance,ptmxmode=0666,mode=0620};"),
                       *p5 = strstr(sc_log, "mount:cgroup2>/sys/fs/cgroupcgroup2:rw;");
            CHECK(piv && p1 && p2 && p3 && p4 && p5 && piv < p1 && p1 < p2 && p2 < p3 && p3 < p4 && p4 < p5);   /* after the chroot, in order */
        }
        /* an unwritable mount point for an API fs is fine; a failing mkdir (EIO) is not */
        k1_fresh(); mocks_reset(); b = good_boot(); b.flags = LKL_BOOT_F_MOUNT_ROOT | LKL_BOOT_F_EARLY_MOUNTS;
        sc_mkdir_err = -30; sc_mkdir_err_path = "/sys/fs/cgroup";
        CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
        k1_fresh(); mocks_reset(); b = good_boot(); b.flags = LKL_BOOT_F_MOUNT_ROOT | LKL_BOOT_F_EARLY_MOUNTS; b.init_path = "/sbin/init";
        sc_mkdir_err = -5; sc_mkdir_err_path = "/dev/pts";
        CHECK(ctlk(LKL_CTL_BOOT, &b) != 0); CHECK_EQ(state_now(), LKL_STATE_DEAD); CHECK(!has("pinit"));
        k1_fresh(); mocks_reset(); b = good_boot(); b.flags = LKL_BOOT_F_MOUNT_ROOT; b.mounts = ms; b.nmounts = 1;
        sc_mkdir_err = -30; sc_mkdir_err_path = "/root/var";                               /* MKDIR on a read-only root fails the BOOT */
        CHECK(ctlk(LKL_CTL_BOOT, &b) != 0); CHECK_EQ(state_now(), LKL_STATE_DEAD);
    }
    /* TMPFS extra mount: no disk, source tmpfs, type forced to tmpfs, a writable parent for a nested mount point */
    {
        static const struct lkl_boot_mount ts[2] = {
            { 9, LKL_BOOT_MOUNT_F_TMPFS | LKL_BOOT_MOUNT_F_NOSUID, "ext4", "/mnt", "size=1m" },   /* disk 9 and "ext4" are ignored */
            { 1, LKL_BOOT_MOUNT_F_MKDIR, NULL, "/mnt/data", NULL } };
        k1_fresh(); mocks_reset(); b = good_boot();
        b.flags = LKL_BOOT_F_MOUNT_ROOT; b.mounts = ts; b.nmounts = 2;
        CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
        CHECK(strstr(sc_log, "mount:tmpfs>/root/mnttmpfs:roS{size=1m};") == NULL);              /* the root disk is ro but tmpfs is not */
        CHECK(strstr(sc_log, "mount:tmpfs>/root/mnttmpfs:rwS{size=1m};") != NULL);
        CHECK(strstr(sc_log, "mknod:/dev/vdj;") == NULL);                                        /* no device node for the tmpfs */
        CHECK(strstr(sc_log, "mkdir:/root/mnt/data;") != NULL && strstr(sc_log, "mount:/dev/vdb>/root/mnt/dataext4:rw;") != NULL);
        { const char *t = strstr(sc_log, "mount:tmpfs>"), *d = strstr(sc_log, "mount:/dev/vdb>/root/mnt/data"); CHECK(t && d && t < d); }
        m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
        k1_fresh(); mocks_reset(); b = good_boot();
        b.flags = LKL_BOOT_F_MOUNT_ROOT; b.mounts = ts; b.nmounts = 1;                          /* no such disk is fine for tmpfs only */
        CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
        m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    }
    /* SNAPSHOT net: counters only, zeros while the net layer is down, state filled */
    k1_fresh(); mocks_reset(); b = good_boot(); b.netdev = 1;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    {
        struct lkl_ctl_snapshot_args sn; struct lkl_snap_net net;
        memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_NET; sn.buf = &net; sn.buf_len = sizeof(net);
        m_net_live = 4;
        CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
        CHECK_EQ(net.size, sizeof(net)); CHECK_EQ(net.version, LKL_SNAP_NET_VERSION); CHECK_EQ(net.state, LKL_STATE_RUNNING); CHECK_EQ(net.sockets_live, 4);
        CHECK_EQ(sn.out_len, sizeof(net));
        sn.buf_len = 8; CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0); CHECK_EQ(sn.out_len, sizeof(net));          /* short buffer: truncated, full length reported */
    }
    /* SNAPSHOT build: the blob's own header identity, any state */
    {
        struct lkl_ctl_snapshot_args sn; struct lkl_snap_build sb;
        for (int i = 0; i < 4; i++) lkl_blob_header.build_id[i] = 0x1111111111111111ull * (unsigned)(i + 1);
        memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_BUILD; sn.buf = &sb; sn.buf_len = sizeof(sb);
        CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);
        CHECK_EQ(sn.out_len, sizeof(sb)); CHECK_EQ(sb.size, sizeof(sb)); CHECK_EQ(sb.version, LKL_SNAP_BUILD_VERSION);
        CHECK_EQ(sb.state, LKL_STATE_RUNNING);
        for (int i = 0; i < 4; i++) CHECK_EQ(sb.build_id[i], 0x1111111111111111ull * (unsigned)(i + 1));
        CHECK_EQ(sb.core_abi_version, LKL_CORE_ABI_VERSION); CHECK_EQ(sb.kimports_version, LKL_KIMPORTS_VERSION); CHECK_EQ(sb.kabi_version, LKL_KABI_VERSION);
        CHECK_EQ(sb.blob_flags, lkl_blob_header.flags);
        for (int i = 0; i < 4; i++) lkl_blob_header.build_id[i] = 0;
    }
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    k1_fresh(); mocks_reset(); b = good_boot();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    {
        struct lkl_ctl_snapshot_args sn; struct lkl_snap_net net;
        memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_NET; sn.buf = &net; sn.buf_len = sizeof(net); m_net_live = 9;
        CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0); CHECK_EQ(net.sockets_live, 0);                               /* net not up: zeros */
    }
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* bare K1 boot: no root step, no frame; CONSOLE is available (rings up), FRAME_READ needs processes */
    k1_fresh(); mocks_reset(); b = good_boot();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0); CHECK(sc_log[0] == 0); CHECK(!m_frame_up);
    memset(&fr, 0, sizeof(fr)); fr.size = sizeof(fr); CHECK_EQ(ctlk(LKL_CTL_FRAME_READ, &fr), LKL_ENXIO);
    memset(&ca, 0, sizeof(ca)); ca.size = sizeof(ca); ca.flags = LKL_CONSOLE_HUP_IN; CHECK_EQ(ctlk(LKL_CTL_CONSOLE, &ca), 0);
    m_nkthread = 1; CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
}

static void test_boot_user_cmdline_page_edge(void)
{
    /* the cmdline string sits at the very end of a mapped page; the next page is PROT_NONE */
    long ps = sysconf(_SC_PAGESIZE);
    char *m = mmap(NULL, 2 * (size_t)ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    const char *str = "quiet";
    char *at = m + ps - (long)strlen(str) - 1;
    struct lkl_ctl_boot_args b = good_boot();
    struct lkl_sys_ctl_args u;

    mprotect(m + ps, (size_t)ps, PROT_NONE);
    memcpy(at, str, strlen(str) + 1);
    b.cmdline = at;
    k1_fresh(); mocks_reset();
    u.op = LKL_CTL_BOOT; u.op_pad = 0; u.arg = &b;
    CHECK_EQ(lkl_ctl_entry(k1_td(), &u), 0);
    CHECK(strcmp(m_cmdline, "mem=262144K lkl_vcpus=2 console=ttyLKL0 quiet") == 0);
    munmap(m, 2 * (size_t)ps);

    /* too long user cmdline */
    {
        static char big[2000];
        memset(big, 'x', sizeof(big) - 1);
        b = good_boot(); b.cmdline = big;
        k1_fresh(); mocks_reset();
        CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_EINVAL);
        CHECK_EQ(lkl_keep.booted, 0);
        CHECK_EQ(trace[0], 0);
    }
}

static void test_boot_failures(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_reset_args r = { sizeof(r) };
    struct lkl_ctl_halt_args h = { sizeof(h) };

    /* host_init fails: clean, no teardown calls needed */
    k1_fresh(); mocks_reset(); b = good_boot(); m_host_init_err = LKL_ENOMEM;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_ENOMEM);
    CHECK(strcmp(trace, "hinit,") == 0);
    CHECK_EQ(state_now(), LKL_STATE_BOOTING); CHECK_EQ(lkl_keep.booted, 0); CHECK_EQ(lkl_keep.host_up, 0);
    CHECK(strcmp(m_logw, "core: BOOT err=12 stage=3 raw=0\n") == 0);       /* test build names the failing stage */

    /* RAM reservation fails (fragmented / short host memory): a CLEAN BOOT ENOMEM before the Linux kernel starts: no start, no BUG, back in BOOTING */
    k1_fresh(); mocks_reset(); b = good_boot(); m_ram_reserve_err = LKL_ENOMEM;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_ENOMEM);
    CHECK(strstr(trace, "start,") == NULL && strstr(trace, "linit,") == NULL && strstr(trace, "bug,") == NULL && strstr(trace, "dinit,") == NULL);
    CHECK(strstr(trace, "mrel,hfini,") != NULL);                                    /* host layer (and with it the RAM) torn down */
    CHECK_EQ(state_now(), LKL_STATE_BOOTING); CHECK_EQ(lkl_keep.booted, 0); CHECK_EQ(lkl_keep.host_up, 0);
    CHECK(strcmp(m_logw, "core: BOOT err=12 stage=12 raw=0\n") == 0);
    m_ram_reserve_err = 0;                                                          /* and the next BOOT (memory back) works */
    mocks_reset(); b = good_boot();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);

    /* dev_init fails: dev+host torn down */
    k1_fresh(); mocks_reset(); b = good_boot(); m_dev_init_err = LKL_EINVAL;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_EINVAL);
    CHECK(strcmp(trace, "hinit,cinit,dinit,dfini,cfini,mrel,hfini,") == 0);
    CHECK_EQ(state_now(), LKL_STATE_BOOTING); CHECK_EQ(lkl_keep.booted, 0);
    {
        struct lkl_ctl_state_args s = { .size = sizeof(s), .booted = 2 };
        CHECK_EQ(ctlk(LKL_CTL_STATE, &s), 0);
        CHECK_EQ(s.booted, 0);
    }
    CHECK_EQ(lkl_keep.host_up, 0); CHECK_EQ(lkl_keep.dev_up, 0);

    /* disk add fails on the second disk */
    k1_fresh(); mocks_reset(); b = good_boot();
    m_add_err = LKL_EBUSY;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_EBUSY);
    CHECK(strcmp(trace, "hinit,cinit,dinit,dadd,dfini,cfini,mrel,hfini,") == 0);
    CHECK_EQ(state_now(), LKL_STATE_BOOTING); CHECK_EQ(lkl_keep.booted, 0);

    /* lkl_init fails */
    k1_fresh(); mocks_reset(); b = good_boot(); m_lkl_init_ret = -1;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_EINVAL);
    CHECK_EQ(state_now(), LKL_STATE_BOOTING); CHECK_EQ(lkl_keep.booted, 0);
    CHECK(has("dfini,cfini,mrel,hfini,"));

    /* mm registration fails: torn down cleanly */
    k1_fresh(); mocks_reset(); b = good_boot(); m_mm_reg_err = LKL_ENOMEM;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_ENOMEM);
    CHECK(has("linit,mm,dfini,cfini,mrel,hfini,") && !has("start"));
    CHECK_EQ(state_now(), LKL_STATE_BOOTING); CHECK_EQ(lkl_keep.booted, 0);

    /* teardown itself cannot complete: DEAD, RESET drains later */
    k1_fresh(); mocks_reset(); b = good_boot(); m_lkl_init_ret = -1; m_fini_err = LKL_EBUSY;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_EINVAL);
    CHECK_EQ(state_now(), LKL_STATE_DEAD);

    /* lkl_start_kernel fails (EINVAL): core DEAD, caller gets the mapped errno */
    k1_fresh(); mocks_reset(); b = good_boot(); m_start_ret = -22;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_EINVAL);
    CHECK_EQ(state_now(), LKL_STATE_DEAD);
    CHECK(has("dnu,"));
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_EBUSY);                 /* claim kept until drained */
    {
        struct lkl_ctl_state_args s = { .size = sizeof(s) };
        CHECK_EQ(ctlk(LKL_CTL_STATE, &s), 0);
        CHECK_EQ(s.booted, 1);
    }
    /* RESET: drains (anchor only), then restores */
    m_nkthread = 1;
    trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    CHECK(strcmp(trace, "dfini,cfini,mrel,hfini,") == 0);
    CHECK_EQ(state_now(), LKL_STATE_BOOTING);
    CHECK_EQ(lkl_keep.booted, 0); CHECK_EQ(lkl_keep.host_up, 0); CHECK_EQ(lkl_keep.dev_up, 0);
    CHECK_EQ(m_is_dead, 0);

    /* start_kernel: Linux errno mapping (EAGAIN -> EIO; ENOENT stays) */
    k1_fresh(); mocks_reset(); b = good_boot(); m_start_ret = -11;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_EIO);
    k1_fresh(); mocks_reset(); b = good_boot(); m_start_ret = -2;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 2);

    /* HALT while a BOOT is in progress (a boot that never finishes): DEAD + the DEAD drain, then RESET: no machine restart needed */
    k1_fresh(); mocks_reset(); b = good_boot(); (void)b;
    lkl_st32(&lkl_keep.booted, 1); lkl_st32(&lkl_keep.host_up, 1);                /* BOOT claimed and past host_init; the boot thread itself is elsewhere */
    CHECK_EQ(state_now(), LKL_STATE_BOOTING);
    m_nkthread = 1; trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(state_now(), LKL_STATE_DEAD); CHECK(has("dnu,"));
    { struct lkl_ctl_state_args s = { .size = sizeof(s) }; CHECK_EQ(ctlk(LKL_CTL_STATE, &s), 0); CHECK_EQ(s.dead_reason, LKL_HOST_DEAD_INTERNAL); }
    CHECK(strstr(m_ringcat, "\"event\":\"core_halt\"") != NULL);
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_EBUSY);                                   /* the claim stays until RESET */
    trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    CHECK_EQ(state_now(), LKL_STATE_BOOTING); CHECK_EQ(lkl_keep.booted, 0); CHECK_EQ(lkl_keep.host_up, 0);
    /* before the host is up (arguments being copied / validated: nothing can block): EBUSY, state untouched */
    k1_fresh(); mocks_reset();
    lkl_st32(&lkl_keep.booted, 1);
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), LKL_EBUSY); CHECK_EQ(state_now(), LKL_STATE_BOOTING);
    lkl_st32(&lkl_keep.booted, 0);
    /* a host step of BOOT fails because HALT declared DEAD under it: the BOOT thread returns EOWNERDEAD and does NOT tear down (the drain is HALT's/RESET's) */
    k1_fresh(); mocks_reset(); b = good_boot(); m_dev_init_err = LKL_EINVAL; m_dev_init_dead = 1;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_EOWNERDEAD);
    CHECK_EQ(state_now(), LKL_STATE_DEAD); CHECK(!has("dfini") && !has("mrel"));
    CHECK_EQ(lkl_keep.booted, 1);
    m_dev_init_dead = 0; m_dev_init_err = 0; m_nkthread = 1; trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0); CHECK(has("dfini,cfini,mrel,hfini,"));
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0); CHECK_EQ(state_now(), LKL_STATE_BOOTING);

    /* DEAD during boot (bug/fault in the guarded call) */
    k1_fresh(); mocks_reset(); b = good_boot(); m_entry_dead = 1;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), LKL_EOWNERDEAD);
    CHECK_EQ(state_now(), LKL_STATE_DEAD);
    {
        struct lkl_ctl_state_args s = { .size = sizeof(s) };
        CHECK_EQ(ctlk(LKL_CTL_STATE, &s), 0);
        CHECK_EQ(s.dead_reason, LKL_HOST_DEAD_BUG);
    }
    /* HALT of a DEAD core drains without changing the state */
    m_entry_dead = 0; m_nkthread = 1; trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK(strcmp(trace, "dfini,cfini,mrel,hfini,") == 0);
    CHECK_EQ(state_now(), LKL_STATE_DEAD);
    CHECK_EQ(lkl_keep.host_up, 0);
    {
        struct lkl_ctl_lifecycle_args lc = { .size = sizeof(lc) };
        CHECK_EQ(ctlk(LKL_CTL_LIFECYCLE, &lc), 0);
        CHECK_EQ(lc.unload_ok, 1);                               /* DEAD-drained */
    }
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    CHECK_EQ(state_now(), LKL_STATE_BOOTING);
}

static void test_halt_reset(void)
{
    struct lkl_ctl_boot_args b = good_boot();
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    struct lkl_ctl_lifecycle_args lc;

    k1_fresh(); mocks_reset();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), LKL_EBUSY);                /* RUNNING */
    m_nkthread = 4;                                              /* LKL kthreads still finishing: halt times out */
    trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), LKL_EBUSY);
    CHECK(strncmp(trace, "halt,clean,", 11) == 0 && has("dfini") && !has("mrel"));   /* devices stopped, RAM kept while threads remain */
    CHECK_EQ(state_now(), LKL_STATE_DEAD);                        /* cannot drain: DEAD, not HALTED */
    m_nkthread = 1;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);                         /* retry drains */
    CHECK_EQ(lkl_keep.host_up, 0);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* clean cycle: boot, halt, reset, boot again ... */
    for (int i = 0; i < 3; i++) {
        struct lkl_ctl_state_args s = { .size = sizeof(s) };
        mocks_reset();
        b = good_boot();
        CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
        m_nkthread = 1;
        trace[0] = 0;
        CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
        CHECK(strcmp(trace, "halt,clean,dnu,dfini,cfini,mrel,hfini,") == 0);
        CHECK_EQ(state_now(), LKL_STATE_HALTED);
        CHECK_EQ(ctlk(LKL_CTL_STATE, &s), 0);
        CHECK_EQ(s.booted, 1);
        memset(&lc, 0, sizeof(lc)); lc.size = sizeof(lc);
        CHECK_EQ(ctlk(LKL_CTL_LIFECYCLE, &lc), 0);
        CHECK_EQ(lc.unload_ok, 1);                               /* HALTED and drained */
        CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);                     /* idempotent */
        CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
        CHECK_EQ(ctlk(LKL_CTL_STATE, &s), 0);
        CHECK_EQ(s.state, LKL_STATE_BOOTING);
        CHECK_EQ(s.boot_generation, 4 + 2 * i);                  /* every BOOT and RESET bumps it */
        CHECK_EQ(s.booted, 0);
        CHECK_EQ(lkl_keep.init_state, 2);
    }

    /* halt reported an error from LKL itself */
    k1_fresh(); mocks_reset(); b = good_boot();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_halt_ret = -5; m_nkthread = 1;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), LKL_EIO);                   /* LKL refused to halt: unknown state */
    CHECK_EQ(state_now(), LKL_STATE_DEAD);
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);                         /* drains */
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
}

static int test_op_dead(void)
{
    struct lkl_ctl_test_args a = { sizeof(a), 0, 9 };
    return ctlk(0x1003, &a);
}

static void test_parked_blocks_unload(void)
{
    struct lkl_ctl_boot_args b = good_boot();
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 30, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    struct lkl_ctl_lifecycle_args lc = { .size = sizeof(lc) };

    k1_fresh(); mocks_reset();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_nkthread = 1;
    CHECK_EQ(test_op_dead(), 0);
    m_nparked = 1;                                               /* a thread parked with no unwind target */
    {                                                            /* SNAPSHOT core names it in any state: host stats + the thread table in the ring */
        struct lkl_snap_core pc;
        struct lkl_ctl_snapshot_args ps;
        unsigned d0 = m_thread_dumps;

        memset(&ps, 0, sizeof(ps)); ps.size = sizeof(ps); ps.kind = LKL_SNAP_CORE; ps.buf = &pc; ps.buf_len = sizeof(pc);
        m_entries_open = 2;
        CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &ps), 0);
        CHECK_EQ(pc.state, LKL_STATE_DEAD);
        CHECK_EQ(pc.host_nkthread, 1); CHECK_EQ(pc.host_nparked, 1); CHECK_EQ(pc.host_entries_open, 2);
        CHECK(m_thread_dumps > d0);
        m_entries_open = 0;
    }
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), LKL_EBUSY);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), LKL_EBUSY);
    CHECK_EQ(ctlk(LKL_CTL_LIFECYCLE, &lc), 0);
    CHECK_EQ(lc.unload_ok, 0);
    CHECK_EQ(lc.nkthread, 2);                                    /* anchor + parked */
    m_nparked = 0;
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
}

static void *reentrant_log_buf;
static int reentrant_log_result = -1, reentrant_log_calls;

static int reentrant_log_copyout(const void *src, void *dst, unsigned long n)
{
    struct lkl_ctl_log_read_args inner = { .size = sizeof(inner) };

    (void)src; (void)n;
    if (dst == reentrant_log_buf) {
        test_copyout_hook = NULL;
        reentrant_log_calls++;
        reentrant_log_result = lkl_core_log_read(&inner, LKL_CALL_KERNEL);
    }
    return 0;
}

static int fault_log_copyout(const void *src, void *dst, unsigned long n)
{
    (void)src; (void)n;
    return dst == reentrant_log_buf ? LKL_EFAULT : 0;
}

static void test_sync_dead_and_log(void)
{
    struct lkl_ctl_boot_args b = good_boot();
    struct lkl_ctl_state_args s = { .size = sizeof(s) };
    unsigned char buf[2048];
    struct lkl_ctl_log_read_args a;

    k1_fresh(); mocks_reset();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_is_dead = 1; m_dead_reason = LKL_HOST_DEAD_PANIC;          /* a kthread declared DEAD */
    CHECK_EQ(ctlk(LKL_CTL_STATE, &s), 0);
    CHECK_EQ(s.state, LKL_STATE_DEAD);
    CHECK_EQ(s.dead_reason, LKL_HOST_DEAD_PANIC);

    /* LOG_READ works in DEAD (post-mortem) and before INIT is irrelevant (ENXIO) */
    log_entries_left = 5;
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.buf = buf; a.buf_len = 300;
    CHECK_EQ(ctlk(LKL_CTL_LOG_READ, &a), LKL_EINVAL);            /* < one chunk */
    a.buf_len = 1100;                       /* 512-byte chunks of whole 130-byte entries: 3 + 2, then < 512 left */
    a.flags = 2;
    CHECK_EQ(ctlk(LKL_CTL_LOG_READ, &a), LKL_EINVAL);
    a.flags = LKL_LOG_READ_PF;
    CHECK_EQ(ctlk(LKL_CTL_LOG_READ, &a), LKL_EINVAL);
    a.flags = 0;
    CHECK_EQ(ctlk(LKL_CTL_LOG_READ, &a), 0);
    CHECK_EQ(a.out_len, 650);
    CHECK_EQ(a.out_lost_bytes, 7);
    CHECK_EQ(a.cursor, 5);
    CHECK_EQ(buf[0], 'A'); CHECK_EQ(buf[130], 'B'); CHECK_EQ(buf[649], 'E');
    a.buf_len = 1100;
    CHECK_EQ(ctlk(LKL_CTL_LOG_READ, &a), 0);                     /* nothing new */
    CHECK_EQ(a.out_len, 0);
    CHECK_EQ(a.cursor, 5);
    log_entries_left = 9;                                        /* partial drain continues from the cursor */
    CHECK_EQ(ctlk(LKL_CTL_LOG_READ, &a), 0);
    CHECK_EQ(a.out_len, 780);
    CHECK_EQ(a.cursor, 11);
    CHECK_EQ(ctlk(LKL_CTL_LOG_READ, &a), 0);
    CHECK_EQ(a.out_len, 390);
    CHECK_EQ(a.cursor, 14);
    a.buf = NULL;
    CHECK_EQ(ctlk(LKL_CTL_LOG_READ, &a), LKL_EINVAL);
    {
        struct lkl_sys_ctl_args u = { LKL_CTL_LOG_READ, 0, &a };
        a.buf = buf; a.buf_len = 1100;
        CHECK_EQ(lkl_ctl_entry(k1_td(), &u), 0);                 /* user-pointer path through copyin/copyout */
    }
    /* A user copyout may fault and reenter the control path; LOG_READ must
     * not hold its scratch-buffer lock across that copy. */
    {
        struct lkl_sys_ctl_args u = { LKL_CTL_LOG_READ, 0, &a };

        a.buf = buf; a.buf_len = sizeof(buf);
        log_entries_left = 1;
        reentrant_log_buf = buf;
        reentrant_log_result = -1;
        reentrant_log_calls = 0;
        test_copyout_hook = reentrant_log_copyout;
        CHECK_EQ(lkl_ctl_entry(k1_td(), &u), 0);
        test_copyout_hook = NULL;
        CHECK_EQ(reentrant_log_calls, 1);
        CHECK_EQ(reentrant_log_result, 0);
    }
    /* A failed user copyout propagates EFAULT and cannot poison a later drain. */
    {
        struct lkl_sys_ctl_args u = { LKL_CTL_LOG_READ, 0, &a };

        log_entries_left = 1;
        test_copyout_hook = fault_log_copyout;
        CHECK_EQ(lkl_ctl_entry(k1_td(), &u), LKL_EFAULT);
        test_copyout_hook = NULL;
        log_entries_left = 1;
        CHECK_EQ(lkl_ctl_entry(k1_td(), &u), 0);
    }
    /* LOG_READ remains usable after HALT tears down PF's worker threads. */
    m_is_dead = 0;
    lkl_st32(&lkl_keep.state, LKL_STATE_HALTED);
    log_entries_left = 1;
    a.buf = buf;
    a.buf_len = sizeof(buf);
    CHECK_EQ(ctlk(LKL_CTL_LOG_READ, &a), 0);
    CHECK_EQ(a.out_len, 130);
    /* before INIT the log is not served */
    memset(&lkl_keep, 0, offsetof(struct lkl_keep, ctl_mem));
    CHECK_EQ(ctlk(LKL_CTL_LOG_READ, &a), LKL_ENXIO);
}

static void test_ops_k1(void)
{
    struct lkl_ctl_boot_args b = good_boot();
    struct lkl_ctl_test_vfs_args *v = calloc(1, sizeof(*v));
    struct lkl_ctl_test_fault_args f;
    struct lkl_ctl_test_stack_args st;
    struct lkl_ctl_test_hostops_args ho;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 50, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    int calls;

    k1_fresh(); mocks_reset(); sc_root_mounted = 0;
    /* not RUNNING: ENXIO */
    v->size = sizeof(*v); v->mode = LKL_TEST_VFS_STAT_READ; strcpy(v->path, "/root/etc/os-release");
    CHECK_EQ(ctlk(LKL_CTL_TEST_VFS, v), LKL_ENXIO);
    memset(&f, 0, sizeof(f)); f.size = sizeof(f); f.kind = LKL_TEST_FAULT_BUG;
    CHECK_EQ(ctlk(LKL_CTL_TEST_FAULT, &f), LKL_ENXIO);
    memset(&st, 0, sizeof(st)); st.size = sizeof(st);
    CHECK_EQ(ctlk(LKL_CTL_TEST_STACK, &st), LKL_ENXIO);
    {
        struct lkl_ctl_test_unproject_args up;

        memset(&up, 0, sizeof(up)); up.size = sizeof(up); up.linux_tgid = 43;
        CHECK_EQ(ctlk(LKL_CTL_TEST_UNPROJECT, &up), LKL_ENXIO);          /* not RUNNING */
        CHECK_EQ(m_unproject_tgid, -1);
    }

    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_nkthread = 1;

    /* VFS: mount root, stat, read */
    CHECK_EQ(ctlk(LKL_CTL_TEST_VFS, v), 0);
    CHECK_EQ(v->out_step, 0); CHECK_EQ(v->out_linux_errno, 0);
    CHECK_EQ(v->out_bytes, 12); CHECK_EQ(v->out_size, 12); CHECK_EQ(v->out_mode, 0100644);
    CHECK(memcmp(v->buffer, "NAME=Ubuntu\n", 12) == 0);
    calls = sc_calls;
    CHECK_EQ(ctlk(LKL_CTL_TEST_VFS, v), 0);                      /* already mounted: fewer syscalls */
    CHECK(sc_calls - calls < calls);
    strcpy(v->path, "/root/nope");
    CHECK_EQ(ctlk(LKL_CTL_TEST_VFS, v), 0);
    CHECK_EQ(v->out_step, 2); CHECK_EQ(v->out_linux_errno, 2);
    /* write + fsync + readback on the scratch fs */
    v->mode = LKL_TEST_VFS_SCRATCH_WRITE_FSYNC; strcpy(v->path, "/scratch/core-k1-proof");
    for (int i = 0; i < 100; i++) v->buffer[i] = (unsigned char)(i * 3);
    v->in_len = 100;
    CHECK_EQ(ctlk(LKL_CTL_TEST_VFS, v), 0);
    CHECK_EQ(v->out_step, 0); CHECK_EQ(v->out_bytes, 100);
    for (int i = 0; i < 100; i++) if (v->buffer[i] != (unsigned char)(i * 3)) { CHECK(0); break; }
    v->in_len = 5000; v->out_step = 0;
    CHECK_EQ(ctlk(LKL_CTL_TEST_VFS, v), 0);
    CHECK_EQ(v->out_step, 1); CHECK_EQ(v->out_linux_errno, 22);
    v->mode = 99;
    CHECK_EQ(ctlk(LKL_CTL_TEST_VFS, v), 0);
    CHECK_EQ(v->out_step, 1);
    v->size = 8;
    CHECK_EQ(ctlk(LKL_CTL_TEST_VFS, v), LKL_EINVAL);

    /* STACK */
    CHECK_EQ(ctlk(LKL_CTL_TEST_STACK, &st), LKL_ENOSYS);         /* host not painting: no measurement */
    m_stack_hw = 6000;
    CHECK_EQ(ctlk(LKL_CTL_TEST_STACK, &st), 0);
    CHECK_EQ(st.high_water_bytes, 6000); CHECK_EQ(st.stack_bytes, 131072);
    CHECK_EQ(st.entry_high_water_bytes, 9000); CHECK_EQ(st.entry_stack_bytes, 256 * 1024);

    /* UNPROJECT: the process's projection is detached under the lease; the count comes back */
    {
        struct lkl_ctl_test_unproject_args up;

        memset(&up, 0, sizeof(up)); up.size = sizeof(up); up.linux_tgid = 43; m_unproject_ret = 1;
        CHECK_EQ(ctlk(LKL_CTL_TEST_UNPROJECT, &up), 0);
        CHECK_EQ(m_unproject_tgid, 43); CHECK_EQ(up.out_detached, 1);
        m_unproject_ret = 0; up.linux_tgid = 99;
        CHECK_EQ(ctlk(LKL_CTL_TEST_UNPROJECT, &up), 0);
        CHECK_EQ(m_unproject_tgid, 99); CHECK_EQ(up.out_detached, 0);   /* no such process / nothing attached */
        up.size = 4;
        CHECK_EQ(ctlk(LKL_CTL_TEST_UNPROJECT, &up), LKL_EINVAL);
    }

    /* HOSTOPS passthrough */
    memset(&ho, 0, sizeof(ho)); ho.size = sizeof(ho);
    CHECK_EQ(ctlk(LKL_CTL_TEST_HOSTOPS, &ho), 0);
    CHECK_EQ(ho.checks, 77);

    /* FAULT: argument validation, containment, DEAD */
    f.kind = 0;
    CHECK_EQ(ctlk(LKL_CTL_TEST_FAULT, &f), LKL_EINVAL);
    f.kind = 4;
    CHECK_EQ(ctlk(LKL_CTL_TEST_FAULT, &f), LKL_EINVAL);
    f.kind = LKL_TEST_FAULT_NULL; f.flags = 1;
    CHECK_EQ(ctlk(LKL_CTL_TEST_FAULT, &f), LKL_EINVAL);
    f.flags = 0;
    m_entry_dead = 0;
    f.kind = LKL_TEST_FAULT_BUG;                                 /* fault did not kill LKL (mock bug returns normally) */
    CHECK_EQ(ctlk(LKL_CTL_TEST_FAULT, &f), LKL_EINVAL);
    m_is_dead = 0; m_entry_dead = 2;
    trace[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_TEST_FAULT, &f), 0);
    CHECK_EQ(f.out_dead_reason, LKL_HOST_DEAD_BUG);            /* lkl_bug() inside LKL */
    CHECK_EQ(state_now(), LKL_STATE_DEAD);
    CHECK_EQ(ctlk(LKL_CTL_TEST_VFS, v), LKL_ENXIO);              /* DEAD: no more LKL work */
    m_entry_dead = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
    CHECK_EQ(state_now(), LKL_STATE_BOOTING);
    /* a second boot after RESET works and the fake fs mounts again */
    mocks_reset();
    b = good_boot();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    v->size = sizeof(*v); v->mode = LKL_TEST_VFS_STAT_READ; strcpy(v->path, "/root/etc/os-release");
    CHECK_EQ(ctlk(LKL_CTL_TEST_VFS, v), 0);
    CHECK_EQ(v->out_bytes, 12);
    free(v);
}

/* v16.1: control-thread lease budget.  BOOT installs the kernel hooks, HALT removes them; a ctl op from a USER caller (lklctl) runs with the thread's
 * lease budget set (default 10 s: a contended kernel lease wait is then bounded and interruptible) and cleared afterwards; a kernel-internal caller
 * (LKL_CALL_KERNEL), BOOT and INIT are never marked. */
static void test_ctl_lease_budget(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 30, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    struct lkl_snap_lease lease;
    struct lkl_ctl_snapshot_args sn;

    k1_fresh(); mocks_reset(); b = good_boot();
    m_ctl_armed = 0;
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    CHECK_EQ(m_ctl_armed, 1);                                              /* the hooks are installed once RUNNING */
    memset(&sn, 0, sizeof(sn)); sn.size = sizeof(sn); sn.kind = LKL_SNAP_LEASE; sn.buf = &lease; sn.buf_len = sizeof(lease);
    m_ctl_budget_seen = 77;
    {
        struct lkl_sys_ctl_args u = { LKL_CTL_SNAPSHOT, 0, &sn };

        CHECK_EQ(lkl_ctl_entry(k1_td(), &u), 0);                           /* a USER caller: marked for the op */
    }
    CHECK_EQ(m_ctl_budget_seen, 10000);
    CHECK_EQ(m_ctl_budget, 0);                                             /* and unmarked afterwards */
    m_ctl_budget_seen = 77;
    CHECK_EQ(ctlk(LKL_CTL_SNAPSHOT, &sn), 0);                              /* a kernel-internal caller: not marked */
    CHECK_EQ(m_ctl_budget_seen, 0);
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(m_ctl_armed, 0);                                              /* removed before Linux is stopped */
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
}

/* Every refusal of the teardown is named in the ring (production blobs too: R39 and R43t refused HALT for ever and said nothing), a refusal that does not wait is not retried
 * for ever when the proc layer proved the cause is leaked accounting, and a repeated refusal stays quiet (one line per change, a short repeat line every 64). */
static void test_teardown_refusals(void)
{
    struct lkl_ctl_boot_args b;
    struct lkl_ctl_halt_args h = { sizeof(h), 0, 30, 0 };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    size_t len1;
    int i;

    /* a thread parked with no unwind target: HALT cannot succeed; the step and its numbers are in the ring once, repeats are counted, not logged */
    k1_fresh(); mocks_reset(); b = good_boot();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_nkthread = 1;
    CHECK_EQ(test_op_dead(), 0);
    m_nparked = 1; m_ringcat[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), LKL_EBUSY);
    CHECK(strstr(m_ringcat, "core: teardown refused parked a=1 b=1 refusals=") != NULL);
    CHECK(strstr(m_ringcat, "core: teardown detail nkthread=1 nparked=1 ntask_stack=0 ") != NULL);
    len1 = strlen(m_ringcat);
    for (i = 0; i < 10; i++)
        CHECK_EQ(ctlk(LKL_CTL_HALT, &h), LKL_EBUSY);
    CHECK_EQ(strlen(m_ringcat), len1);                           /* identical refusals: silent */
    for (i = 0; i < 54; i++)
        CHECK_EQ(ctlk(LKL_CTL_HALT, &h), LKL_EBUSY);
    CHECK(strstr(m_ringcat, " repeats=64\n") != NULL);           /* a stuck teardown stays visibly alive */
    m_nparked = 0; m_ringcat[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(strstr(m_ringcat, "teardown refused"), NULL);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* a refusal that changes its numbers is logged again */
    k1_fresh(); mocks_reset(); b = good_boot();
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_nkthread = 4; m_ringcat[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), LKL_EBUSY);
    CHECK(strstr(m_ringcat, "core: teardown refused kthreads a=4 b=0 refusals=") != NULL);
    m_nkthread = 3;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), LKL_EBUSY);
    CHECK(strstr(m_ringcat, "core: teardown refused kthreads a=3 b=0 refusals=") != NULL);
    m_nkthread = 1;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* the R39/R43t shape: the proc layer is stopped (nothing alive) but a task stack is still counted.  Without the fix lkl_host_fini refuses at once, AFTER the guest RAM was released,
     * on every retry for ever; with it the leaked accounting is forgotten before anything is released, logged, and HALT completes */
    k1_fresh(); mocks_reset(); b = good_boot(); b.init_path = "/sbin/init";
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_nkthread = 1; m_ntask_stack = 3; trace[0] = 0; m_ringcat[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);
    CHECK(strstr(m_ringcat, "core: teardown abandons leaked task stacks: n=3\n") != NULL);
    CHECK(strstr(m_ringcat, "core: teardown detail nkthread=1 nparked=0 ntask_stack=3 ") != NULL);
    CHECK(trace_in_order("pfini,dfini,cfini,abandon,mrel,hfini"));        /* decided BEFORE the RAM is released */
    CHECK_EQ(strstr(m_ringcat, "teardown refused"), NULL);
    CHECK_EQ(lkl_keep.host_up, 0);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);

    /* a live proc layer is NOT leaked accounting: the stack belongs to a live endpoint, nothing is abandoned and the refusal is the proc step's */
    k1_fresh(); mocks_reset(); b = good_boot(); b.init_path = "/sbin/init";
    CHECK_EQ(ctlk(LKL_CTL_BOOT, &b), 0);
    m_nkthread = 1; m_ntask_stack = 3; m_pfini_busy = 1000000; m_ringcat[0] = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), LKL_EBUSY);
    CHECK(strstr(m_ringcat, "core: teardown refused proc a=0 b=0 refusals=") != NULL);
    CHECK_EQ(strstr(m_ringcat, "abandons"), NULL);
    CHECK_EQ(m_stack_abandoned, 0);
    m_pfini_busy = 0;
    CHECK_EQ(ctlk(LKL_CTL_HALT, &h), 0);                         /* the proc layer stops: now the leak is provable and HALT completes */
    CHECK_EQ(m_stack_abandoned, 1);
    CHECK_EQ(ctlk(LKL_CTL_RESET, &r), 0);
}

void k1_net_halt_only(void)
{
    test_k1_net_halt_drain();
    test_k1_net_halt_busy_bound();
}

void k1_log_only(void)
{
    test_sync_dead_and_log();
}

void k1_run(void)
{
    test_boot_validation();
    test_boot_success();
    test_prepare();
    test_halt_unbooted_ready();
    test_cmdline_console_warning();
    test_k6_shutdown_events();
    test_halt_quiesces_linux();
    test_halt_bounded();
    test_storage();
    test_k6_orderly_stop();
    test_one_host_cpu_boot();
    test_k6_lease_watchdog();
    test_k7_snapshots();
    test_k6_perf();
    test_fastfutex_boot();
    test_k7_trace();
    test_ctl_lease_budget();
    test_k6_user_time();
    test_boot_net();
    test_k1_net_halt_drain();
    test_k1_net_halt_busy_bound();
    test_concurrent_dead_halt();
    test_ctl_state_op_matrix();
    test_ctl_state_op_matrix();
    test_bridge_input_op();
    test_guard_report();
    test_procfail_op();
    test_proc_and_snapshot();
    test_rootfs_console_frame();
    test_swap_and_grow();
    test_boot_user_cmdline_page_edge();
    test_boot_failures();
    test_halt_reset();
    test_parked_blocks_unload();
    test_sync_dead_and_log();
    test_ops_k1();
    test_teardown_refusals();
}
