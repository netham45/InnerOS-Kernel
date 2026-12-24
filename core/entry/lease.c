/*
 * lease.c - the CPU-lease watchdog (plan section 5, containment item 6).
 *
 * Counting is the LKL kernel's own always-on cpu_acct (every completed hold: kind, cycles histogram, longest hold, its
 * task key; plus a lock-free peek at the hold in progress: owner, age, call site, current task, host op in flight).
 * This file reports those through SNAPSHOT (LKL_SNAP_LEASE) and, when BOOT's lease_watchdog_ms is non-zero,
 * runs a sampler kthread that declares the core DEAD (LKL_HOST_DEAD_WATCHDOG) when a
 * single hold has kept its holder ON A CPU longer than the threshold, or has
 * exceeded wall bound max(20 x threshold, 30 s). Native state sampling uses
 * tdfind/PROC_LOCK to pin the holder before every read; an owner that exited
 * before lookup receives no CPU credit, never a stale native dereference.
 * PF-enabled PS5 SMP builds also sample with watchdog off: long holds emit
 * bounded diagnostics and cooperative holder stacks.
 * On the PS5 the thread always runs: each tick also wakes the host threads
 * that sleep for a domain-0 page while pages are free (ps5_hostbe.c).
 * Other builds with the knob off create no thread and do no sampling outside SNAPSHOT.
 */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_lease.h"
#include "lease_internal.h"
#include "lkl_mw.h"
#include "lkl_target.h"

#if defined(LKL_PF) && LKL_PF && LKL_SMP && LKL_TARGET_LEASE_STACKS
extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;
extern lkl_u64 lkl_cpu_carrier_passes(unsigned int cpu);
extern void lkl_cpu_sample_configure(unsigned long lo, unsigned long hi);
extern _Bool lkl_cpu_sample_request_cpu(unsigned int cpu, unsigned long owner);
extern void lkl_cpu_sample_missed_cpu(unsigned int cpu);
extern int lkl_cpu_samples_snapshot_cpu(unsigned int cpu, lkl_u64 seen,
                                         struct k_lease_stack_ring *out);
extern char __core_text_start[] LKL_HIDDEN, __core_code_end[] LKL_HIDDEN;
#endif

#define OPS (&lkl_core_host_ops)

extern int lkl_cpu_acct_holdhist_snapshot(struct k_holdhist *out);
#ifdef LKL_SMP
extern lkl_u64 lkl_thread_borrowed_schedule_refusals(void);
extern int lkl_thread_borrowed_schedule_site(unsigned int cpu, unsigned int recent,
                                              unsigned long *site, lkl_u64 *count,
                                              int *pid, unsigned long *state);
extern void lkl_cpu_acct_bind_snapshot(struct lkl_snap_lease_bind_acct *out);
#endif

#define SAMPLE_MS 10u
#define RUNSTATE_ON_CPU 4

__attribute__((weak)) void lkl_target_host_d0_wake(void) { }     /* ps5_hostbe.c; other hosts have nothing to wake */
#if defined(LKL_PF) && LKL_PF && LKL_SMP && LKL_TARGET_LEASE_STACKS
#define LEASE_DIAG_ENABLED 1
#else
#define LEASE_DIAG_ENABLED 0
#endif

static struct {
    lkl_u32 stop;                   /* word the sampler sleeps on */
    lkl_u32 threshold_ms;           /* 0 = watchdog off; PF PS5 may still sample */
    lkl_u32 flags;                  /* LKL_LEASE_F_ARMED | TRIPPED (atomic) */
    lkl_u64 tid;
    lkl_u64 samples, trips, max_live_held_ms;
#if LKL_SMP
    lkl_u64 cpu_ms[LKL_SNAP_LEASE_MAX_CPUS]; /* each current hold's sampled on-CPU time (published for SNAPSHOT) */
#else
    lkl_u64 cpu_ms;                 /* the current hold's sampled on-CPU time (published for SNAPSHOT) */
#endif
    lkl_u32 wall_bound_ms;          /* trip on wall age alone beyond this: max(20 x threshold, 30 s) */
} wd;

#define WALL_BOUND_MIN_MS 30000u

/* The two trip rules.  Both need the same hold seen twice and still growing: one stale read must not kill the core.
 * 1 = the holder was ON A CPU for more than the threshold of this hold; 2 = the hold outlived the wall bound whatever its holder did; 0 = neither. */
static int tripped_by(lkl_u64 held_ms, lkl_u64 prev_ms, lkl_u64 cpu_ms, lkl_u32 threshold_ms, lkl_u32 wall_bound_ms)
{
    if (prev_ms == 0 || held_ms < prev_ms)
        return 0;
    if (cpu_ms > threshold_ms)
        return 1;
    if (held_ms > wall_bound_ms)
        return 2;
    return 0;
}

#if LEASE_DIAG_ENABLED
/* Native state reads pin the owner through tdfind/PROC_LOCK. */
#define LEASE_DIAG_MS 250u
#define LEASE_DIAG_RATE_NS 1000000000ull
#define LEASE_DIAG_SAMPLE_NS (2ull * SAMPLE_MS * 1000000ull)
struct lease_diag_hold {
    lkl_u64 owner, last_ns, last_held_ms, cpu_ns, runnable_ns, blocked_ns;
    lkl_u64 pass_start, last_report_ns, stack_seen;
    lkl_u32 pid;
    _Bool stack_requested, stack_reported;
};
static struct lease_diag_hold lease_diag[LKL_SNAP_LEASE_MAX_CPUS];
static struct k_lease_stack_ring lease_diag_stack;

static void lease_diag_pcs(unsigned int cpu, lkl_u64 owner, int pid,
                           const lkl_u64 *pc, unsigned int n)
{
    lkl_u64 base = (lkl_u64)(unsigned long)__core_text_start;
    unsigned int i;

    if (!n) {
        lkl_printf("ps5: lease-long-stack cpu=%u owner=%llx pid=%d unavailable\n",
                   cpu, (unsigned long long)owner, pid);
        return;
    }
    for (i = 0; i < n; i += 5)
        lkl_printf("ps5: lease-long-stack cpu=%u owner=%llx pid=%d base=%llx pcs=%llx,%llx,%llx,%llx,%llx\n",
                   cpu, (unsigned long long)owner, pid, (unsigned long long)base,
                   (unsigned long long)(pc[i] ? pc[i] - base : 0),
                   (unsigned long long)(i + 1 < n && pc[i + 1] ? pc[i + 1] - base : 0),
                   (unsigned long long)(i + 2 < n && pc[i + 2] ? pc[i + 2] - base : 0),
                   (unsigned long long)(i + 3 < n && pc[i + 3] ? pc[i + 3] - base : 0),
                   (unsigned long long)(i + 4 < n && pc[i + 4] ? pc[i + 4] - base : 0));
}

static _Bool lease_diag_stack_take(unsigned int cpu, struct lease_diag_hold *d)
{
    const struct k_lease_stack_entry *s;

    if (!d->stack_requested ||
        lkl_cpu_samples_snapshot_cpu(cpu, d->stack_seen, &lease_diag_stack) != 0 ||
        lease_diag_stack.wr <= d->stack_seen)
        return 0;
    s = &lease_diag_stack.ring[(lease_diag_stack.wr - 1) % LEASE_STACK_RING];
    lease_diag_pcs(cpu, d->owner, d->pid, s->pc, s->n);
    d->stack_reported = 1;
    return 1;
}

/* A long hold's owner as the host scheduler sees it, and every registered thread that is on a host CPU right now (once per LEASE_DIAG_RUNNING_NS: the walk pins each thread).
 * Answers: is the owner queued behind a better thread (compare pri/cls with the running list), and is the running one on the CPU the owner last selected (sel)? */
#define LEASE_DIAG_RUNNING_NS (2000000000ull)
#define LEASE_DIAG_RUNNING_MAX 8u
static void lease_diag_sched(unsigned int cpu, lkl_u64 owner, lkl_u64 now)
{
    static lkl_u64 last_running_ns;
    static struct lkl_host_td_probe running[LEASE_DIAG_RUNNING_MAX];
    struct lkl_host_td_probe o;
    unsigned int i, n;

    if (lkl_host_thread_probe((void *)(unsigned long)owner, &o) != 0)
        lkl_printf("ps5: lease-long-sched cpu=%u owner=%llx gone\n", cpu, (unsigned long long)owner);
    else
        lkl_printf("ps5: lease-long-sched cpu=%u owner=%llx st=%d oncpu=%d sel=%d pri=%d base=%d cls=%d user=%d htid=%d %.15s\n", cpu, (unsigned long long)owner,
                   o.state, o.oncpu, (int)o.sel, (int)o.pri, (int)o.base, (int)o.cls, (int)o.user, o.tid, o.name);
    if (last_running_ns && now - last_running_ns < LEASE_DIAG_RUNNING_NS)
        return;
    last_running_ns = now;
    n = lkl_host_threads_running(running, LEASE_DIAG_RUNNING_MAX);
    lkl_printf("ps5: lease-long-running n=%u shown=%u\n", n, n < LEASE_DIAG_RUNNING_MAX ? n : LEASE_DIAG_RUNNING_MAX);
    for (i = 0; i < n && i < LEASE_DIAG_RUNNING_MAX; i++)
        lkl_printf("ps5: lease-long-running htid=%d oncpu=%d sel=%d pri=%d base=%d cls=%d user=%d %.15s\n", running[i].tid, running[i].oncpu, (int)running[i].sel,
                   (int)running[i].pri, (int)running[i].base, (int)running[i].cls, (int)running[i].user, running[i].name);
}

static void lease_diag_sample(unsigned int cpu, const struct k_peek *p)
{
    struct lease_diag_hold *d = &lease_diag[cpu];
    lkl_u64 now = OPS->time(), delta, unknown;
    lkl_u64 passes = lkl_cpu_carrier_passes(cpu);
    int state;

    if (!p->owner || p->owner != d->owner || p->held_ms < d->last_held_ms) {
        if (d->last_report_ns && !d->stack_reported &&
            !lease_diag_stack_take(cpu, d)) {
            if (d->stack_requested && !LKL_TARGET_PROF_STACKS)
                lkl_cpu_sample_missed_cpu(cpu);
            lease_diag_pcs(cpu, d->owner, d->pid, 0, 0);
        }
        lkl_zero(d, sizeof(*d));
        if (!p->owner)
            return;
        d->owner = p->owner;
        d->pass_start = passes;
    }
    delta = d->last_ns && now > d->last_ns ? now - d->last_ns : 0;
    if (delta > LEASE_DIAG_SAMPLE_NS)
        delta = LEASE_DIAG_SAMPLE_NS;
    state = lkl_host_thread_runstate((void *)(unsigned long)p->owner);
    if (state == (int)LKL_TARGET_TDS_RUNNING)
        d->cpu_ns += delta;
    else if (state == (int)ps5_fw(PS5_FW_PS5_CONST_RUNSTATE_CAN_RUN) ||
             state == (int)ps5_fw(PS5_FW_PS5_CONST_RUNSTATE_RUNQ))
        d->runnable_ns += delta;
    else if (state == (int)ps5_fw(PS5_FW_PS5_CONST_RUNSTATE_INHIB))
        d->blocked_ns += delta;
    d->last_ns = now;
    d->last_held_ms = p->held_ms;

    if (!d->stack_reported)
        (void)lease_diag_stack_take(cpu, d);
    if (d->last_report_ns && !d->stack_reported) {
        if (!d->stack_requested && state == (int)LKL_TARGET_TDS_RUNNING &&
            lkl_cpu_samples_snapshot_cpu(cpu, ~0ull, &lease_diag_stack) == 0) {
            d->stack_seen = lease_diag_stack.wr;
            d->stack_requested = lkl_cpu_sample_request_cpu(cpu, (unsigned long)p->owner);
        }
        if (now - d->last_report_ns >= 100000000ull) {
            if (d->stack_requested && !LKL_TARGET_PROF_STACKS)
                lkl_cpu_sample_missed_cpu(cpu);
            lease_diag_pcs(cpu, p->owner, d->pid, 0, 0);
            d->stack_reported = 1;
        }
    }
    if (p->held_ms < LEASE_DIAG_MS ||
        (d->last_report_ns && now - d->last_report_ns < LEASE_DIAG_RATE_NS))
        return;
    d->last_report_ns = now;
    unknown = p->held_ms * 1000000ull;
    delta = d->cpu_ns + d->runnable_ns + d->blocked_ns;
    unknown = unknown > delta ? unknown - delta : 0;
    lkl_printf("ps5: lease-long cpu=%u owner=%llx pid=%d comm=%.16s held_ms=%llu pass=%llu st=%d\n",
               cpu, (unsigned long long)p->owner, p->cur_pid, p->cur_comm,
               (unsigned long long)p->held_ms,
               (unsigned long long)(passes - d->pass_start), state);
    lkl_printf("ps5: lease-long-time cpu=%u owner=%llx on_ms=%llu desched_ms=%llu blocked_ms=%llu unknown_ms=%llu\n",
               cpu, (unsigned long long)p->owner,
               (unsigned long long)(d->cpu_ns / 1000000ull),
               (unsigned long long)(d->runnable_ns / 1000000ull),
               (unsigned long long)(d->blocked_ns / 1000000ull),
               (unsigned long long)(unknown / 1000000ull));
    lease_diag_sched(cpu, p->owner, now);
    if (state != (int)LKL_TARGET_TDS_RUNNING)
        lkl_target_lease_wait_report(cpu, p->owner);
    d->pid = p->cur_pid;
    if (d->stack_requested || d->stack_reported)
        return;
    if (lkl_cpu_samples_snapshot_cpu(cpu, ~0ull, &lease_diag_stack) == 0) {
        d->stack_seen = lease_diag_stack.wr;
        /* The owner may be asleep or descheduled; a saved native kstack
         * is not pinned by the lease peek and may disappear on exit.
         * Ask the holder to sample itself if it reaches another poll. */
        d->stack_requested = lkl_cpu_sample_request_cpu(cpu, (unsigned long)p->owner);
    }
}
#endif
/* Pending-IRQ watchdog: an IRQ queued to a CPU (the kernel stamps the first one) and still not run LEASE_IRQ_STUCK_MS later is the lost-wake signature (a queued IRQ must always end with some
 * thread running it within microseconds).  One line per CPU per second, naming what the wake depends on: owner / sleepers / handoffs of the lease, the CPU's event word and carrier_wake bits
 * (SMP: BIT0 waiting, BIT1 credit, BIT5 cancelled), irq_flags (bit 0 UP irqs_pending, bits 8.. softirq mask). */
#define LEASE_IRQ_STUCK_MS 10u
lkl_u64 lease_irq_stuck_reports;               /* reports printed since load (host tests) */
/* A queued device IRQ older than this moves to a CPU that can take it.  The kernel queues an IRQ to one CPU's event word only when no eligible token is free; the
 * holder runs it at its next poll point, but a holder that is asleep or descheduled keeps it as long as it stays off the CPU (one wedged token: irq-stuck age_ms=891151).
 * Linux delivers a device IRQ to any online CPU in its affinity mask, so another CPU running it is the same thing.  CPU events (timer, IPIs) stay put. */
#define LEASE_IRQ_RESTEER_MS 20u
lkl_u64 lease_irq_resteered;                   /* device IRQs re-delivered since load (host tests, SNAPSHOT-free) */
static void lease_irq_watch(unsigned int cpu, const struct k_peek *p)
{
    static lkl_u64 last_ns[LKL_SNAP_LEASE_MAX_CPUS];
    lkl_u64 now;

    if (p->irq_pend_ms < LEASE_IRQ_STUCK_MS || cpu >= LKL_SNAP_LEASE_MAX_CPUS)
        return;
    now = OPS->time();
    if (last_ns[cpu] && now - last_ns[cpu] < 1000000000ull)
        return;
    last_ns[cpu] = now;
    __atomic_add_fetch(&lease_irq_stuck_reports, 1, __ATOMIC_RELAXED);
#if LEASE_DIAG_ENABLED
    lkl_printf("ps5: irq-stuck cpu=%u age_ms=%llu owner=%llx count=%llu sleepers=%llu handoffs=%llu events=%llx carrier=%llx irq_flags=%x held_ms=%llu pid=%d comm=%.16s\n",
               cpu, (unsigned long long)p->irq_pend_ms, (unsigned long long)p->owner, (unsigned long long)p->count,
               (unsigned long long)p->sleepers, (unsigned long long)p->handoffs, (unsigned long long)p->irq_events,
               (unsigned long long)p->irq_carrier, p->irq_flags, (unsigned long long)p->held_ms, p->cur_pid, p->cur_comm);
#endif
}

/* The per-frame stall watchdog of the GPU device (dev_gpu.c) runs on this independent host thread, once per tick.  It returns nonzero when a frame sits in a guest-side stage (the core
 * answered, the guest did not finish): then say what every guest CPU's token and idle carrier are doing, so a lost wake / blocked worker behind it is visible. */
extern int lkl_gpu_frame_watch(lkl_u64 now) __attribute__((weak));
static void lease_frame_watch(void)
{
    if (lkl_gpu_frame_watch == 0 || lkl_gpu_frame_watch(0) == 0)
        return;
#if LEASE_DIAG_ENABLED
    {
        unsigned int cpu, n = lkl_ncpus();

        for (cpu = 0; cpu < n; cpu++) {
            struct k_peek p;

            if (lkl_cpu_lease_peek_cpu((int)cpu, &p) != 0)
                continue;
            lkl_printf("ps5: frame-stall guest cpu=%u owner=%llx pid=%d comm=%.16s held_ms=%llu count=%llu sleepers=%llu handoffs=%llu irq_pend_ms=%llu events=%llx carrier=%llx irq_flags=%x hostop_ph=%llu hostop_ms=%llu\n",
                       cpu, (unsigned long long)p.owner, p.cur_pid, p.cur_comm, (unsigned long long)p.held_ms, (unsigned long long)p.count, (unsigned long long)p.sleepers,
                       (unsigned long long)p.handoffs, (unsigned long long)p.irq_pend_ms, (unsigned long long)p.irq_events, (unsigned long long)p.irq_carrier, p.irq_flags,
                       (unsigned long long)p.hostop_ph, (unsigned long long)p.hostop_ms);
        }
    }
#endif
}


#if LKL_SMP
/* L1: a free token with sleepers queued behind it and no handoff since (a lost carrier wake: nobody takes the lease although somebody wants it), and the deferred-IRQ maxima.
 * Sampled with the holder peek of the 10 ms sampler, no lock.  A free-with-sleepers stagnation >= LEASE_FREE_STUCK_MS prints at most once a second per CPU:
 *   ps5: lease-free cpu=<n> sleepers=<n> free_ms=<ms> handoffs=<n> irq_pend_ms=<ms> events=<hex> carrier=<hex> irq_flags=<hex> reports=<n> */
#define LEASE_FREE_STUCK_MS 50u
static lkl_u64 lease_free_since_ns[LKL_SNAP_LEASE_MAX_CPUS], lease_free_hand[LKL_SNAP_LEASE_MAX_CPUS], lease_free_rep_ns[LKL_SNAP_LEASE_MAX_CPUS];
static lkl_u64 lease_free_cur[LKL_SNAP_LEASE_MAX_CPUS], lease_free_max[LKL_SNAP_LEASE_MAX_CPUS], lease_free_nrep[LKL_SNAP_LEASE_MAX_CPUS];
static lkl_u64 lease_irq_max[LKL_SNAP_LEASE_MAX_CPUS];

/* Counters of CPU `cpu` for the stats line: the current free-with-sleepers age, its maximum, the lines printed and the largest pending-IRQ age seen (all ms).  -1 when cpu is out of range. */
int lkl_lease_free_watch_get(unsigned int cpu, lkl_u64 *cur_ms, lkl_u64 *max_ms, lkl_u64 *reports, lkl_u64 *irq_pend_max_ms)
{
    if (cpu >= LKL_SNAP_LEASE_MAX_CPUS)
        return -1;
    *cur_ms = __atomic_load_n(&lease_free_cur[cpu], __ATOMIC_RELAXED);
    *max_ms = __atomic_load_n(&lease_free_max[cpu], __ATOMIC_RELAXED);
    *reports = __atomic_load_n(&lease_free_nrep[cpu], __ATOMIC_RELAXED);
    *irq_pend_max_ms = __atomic_load_n(&lease_irq_max[cpu], __ATOMIC_RELAXED);
    return 0;
}

static void lease_free_watch(unsigned int cpu, const struct k_peek *p)
{
    lkl_u64 now, ms;

    if (cpu >= LKL_SNAP_LEASE_MAX_CPUS)
        return;
    if (p->irq_pend_ms > __atomic_load_n(&lease_irq_max[cpu], __ATOMIC_RELAXED))
        __atomic_store_n(&lease_irq_max[cpu], p->irq_pend_ms, __ATOMIC_RELAXED);
    if (p->owner != 0 || p->sleepers == 0) {
        lease_free_since_ns[cpu] = 0;
        __atomic_store_n(&lease_free_cur[cpu], 0, __ATOMIC_RELAXED);
        return;
    }
    now = OPS->time();
    if (lease_free_since_ns[cpu] == 0 || p->handoffs != lease_free_hand[cpu]) {     /* progress (or a first look): the stagnation starts here */
        lease_free_since_ns[cpu] = now;
        lease_free_hand[cpu] = p->handoffs;
        __atomic_store_n(&lease_free_cur[cpu], 0, __ATOMIC_RELAXED);
        return;
    }
    ms = now > lease_free_since_ns[cpu] ? (now - lease_free_since_ns[cpu]) / 1000000ull : 0;
    __atomic_store_n(&lease_free_cur[cpu], ms, __ATOMIC_RELAXED);
    if (ms > __atomic_load_n(&lease_free_max[cpu], __ATOMIC_RELAXED))
        __atomic_store_n(&lease_free_max[cpu], ms, __ATOMIC_RELAXED);
    if (ms < LEASE_FREE_STUCK_MS || (lease_free_rep_ns[cpu] && now - lease_free_rep_ns[cpu] < 1000000000ull))
        return;
    lease_free_rep_ns[cpu] = now;
    __atomic_add_fetch(&lease_free_nrep[cpu], 1, __ATOMIC_RELAXED);
    lkl_printf("ps5: lease-free cpu=%u sleepers=%llu free_ms=%llu handoffs=%llu irq_pend_ms=%llu events=%llx carrier=%llx irq_flags=%x reports=%llu\n",
               cpu, (unsigned long long)p->sleepers, (unsigned long long)ms, (unsigned long long)p->handoffs, (unsigned long long)p->irq_pend_ms,
               (unsigned long long)p->irq_events, (unsigned long long)p->irq_carrier, p->irq_flags, (unsigned long long)lease_free_nrep[cpu]);
}

static void lease_brief_from_peek(struct lkl_lease_brief *o, const struct k_peek *p)
{
    o->owner = p->owner; o->count = p->count; o->handoffs = p->handoffs; o->held_ms = p->held_ms; o->pc = p->pc;
    o->hold_hint = p->hold_hint; o->hostop_ph = p->hostop_ph; o->hostop_ip = p->hostop_ip; o->pid = p->cur_pid;
    o->run_state = (lkl_s32)lkl_host_thread_runstate((void *)(unsigned long)p->owner);
    lkl_copy(o->comm, p->cur_comm, sizeof(o->comm));
}

static void sampler(void *unused)
{
    lkl_u64 prev[LKL_SNAP_LEASE_MAX_CPUS] = { 0 };
    unsigned int ncpus = lkl_ncpus();
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("lease.sampler"));      /* a periodic tick by design: the stop word moves only for the stop request */

    (void)unused;
    while (!__atomic_load_n(&wd.stop, __ATOMIC_ACQUIRE)) {
        int r = lkl_mw_wait_ms(&mw, &wd.stop, 0, SAMPLE_MS);

        if (r != 2)                 /* stop requested, or the core is DEAD */
            break;
        lkl_target_host_d0_wake();
        lease_frame_watch();
        for (unsigned int cpu = 0; cpu < ncpus; cpu++) {
            struct k_peek p;
            lkl_u64 cpu_ms = 0;
            int why;

            if (lkl_cpu_lease_peek_cpu(cpu, &p) != 0)
                continue;
            __atomic_fetch_add(&wd.samples, 1, __ATOMIC_RELAXED);
            lease_irq_watch(cpu, &p);
#if LKL_SMP
            if (p.irq_pend_ms >= LEASE_IRQ_RESTEER_MS)      /* its holder has not polled: a queued device IRQ may run on any free CPU in its affinity */
                __atomic_add_fetch(&lease_irq_resteered, lkl_irq_resteer_cpu((int)cpu), __ATOMIC_RELAXED);
#endif
            lease_free_watch(cpu, &p);
#if LEASE_DIAG_ENABLED
            lease_diag_sample(cpu, &p);
#endif
            if (p.owner == 0) {
                prev[cpu] = 0;
                __atomic_store_n(&wd.cpu_ms[cpu], 0, __ATOMIC_RELAXED);
                continue;
            }
            if (p.held_ms > __atomic_load_n(&wd.max_live_held_ms, __ATOMIC_RELAXED))
                __atomic_store_n(&wd.max_live_held_ms, p.held_ms, __ATOMIC_RELAXED);
            if (p.held_ms >= prev[cpu]) {       /* a younger age starts a new hold */
                cpu_ms = __atomic_load_n(&wd.cpu_ms[cpu], __ATOMIC_RELAXED);
                if (prev[cpu] > 0 && lkl_host_thread_runstate((void *)(unsigned long)p.owner) == RUNSTATE_ON_CPU) {
                    lkl_u64 dt = p.held_ms - prev[cpu];

                    cpu_ms += dt < 2 * SAMPLE_MS ? dt : 2 * SAMPLE_MS;
                }
            }
            __atomic_store_n(&wd.cpu_ms[cpu], cpu_ms, __ATOMIC_RELAXED);
            why = wd.threshold_ms ?
                tripped_by(p.held_ms, prev[cpu], cpu_ms, wd.threshold_ms, wd.wall_bound_ms) : 0;
            if (why) {
                struct lkl_lease_brief lb = { 0 };

                lease_brief_from_peek(&lb, &p); /* report the sampled holder of the token that tripped */
                lb.held_cpu_ms = cpu_ms;
                lb.reason = (lkl_u32)why;
                lb.wall_bound_ms = wd.wall_bound_ms;
                lkl_core_emit_lease_trip_event(wd.threshold_ms, &lb);
                __atomic_fetch_add(&wd.trips, 1, __ATOMIC_RELAXED);
                __atomic_fetch_or(&wd.flags, LKL_LEASE_F_TRIPPED, __ATOMIC_RELEASE);
                lkl_core_set_dead(LKL_HOST_DEAD_WATCHDOG);
                return;
            }
            prev[cpu] = p.held_ms;
        }
    }
}
#else
static void sampler(void *unused)
{
    lkl_u64 prev = 0, cpu_ms = 0;
    int why;
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("lease.sampler"));      /* a periodic tick by design: the stop word moves only for the stop request */

    (void)unused;
    while (!__atomic_load_n(&wd.stop, __ATOMIC_ACQUIRE)) {
        struct k_peek p;
        int r = lkl_mw_wait_ms(&mw, &wd.stop, 0, SAMPLE_MS);

        if (r != 2)                 /* stop requested, or the core is DEAD */
            break;
        lkl_target_host_d0_wake();
        lease_frame_watch();
        if (lkl_cpu_lease_peek(&p) != 0)
            continue;
        __atomic_fetch_add(&wd.samples, 1, __ATOMIC_RELAXED);
        lease_irq_watch(0, &p);
        if (p.owner == 0) {
            prev = 0;
            cpu_ms = 0;
            __atomic_store_n(&wd.cpu_ms, 0, __ATOMIC_RELAXED);
            continue;
        }
        if (p.held_ms > __atomic_load_n(&wd.max_live_held_ms, __ATOMIC_RELAXED))
            __atomic_store_n(&wd.max_live_held_ms, p.held_ms, __ATOMIC_RELAXED);
        if (p.held_ms < prev)                   /* a new hold: its on-CPU time starts again */
            cpu_ms = 0;
        else if (prev > 0 && lkl_host_thread_runstate((void *)(unsigned long)p.owner) == RUNSTATE_ON_CPU) {
            lkl_u64 dt = p.held_ms - prev;

            cpu_ms += dt < 2 * SAMPLE_MS ? dt : 2 * SAMPLE_MS;
        }
        __atomic_store_n(&wd.cpu_ms, cpu_ms, __ATOMIC_RELAXED);
        why = wd.threshold_ms ? tripped_by(p.held_ms, prev, cpu_ms, wd.threshold_ms, wd.wall_bound_ms) : 0;
        if (why) {
            struct lkl_lease_brief lb;

            lkl_core_lease_brief(&lb);          /* the holder, while it still holds: DEAD zeroes the live state */
            if (lb.held_ms < p.held_ms)
                lb.held_ms = p.held_ms;           /* the reading that tripped (the re-peek can only be younger or a later hold) */
            lb.held_cpu_ms = cpu_ms;
            lb.reason = (lkl_u32)why;
            lb.wall_bound_ms = wd.wall_bound_ms;
            lkl_core_emit_lease_trip_event(wd.threshold_ms, &lb);
            __atomic_fetch_add(&wd.trips, 1, __ATOMIC_RELAXED);
            __atomic_fetch_or(&wd.flags, LKL_LEASE_F_TRIPPED, __ATOMIC_RELEASE);
            lkl_core_set_dead(LKL_HOST_DEAD_WATCHDOG);
            break;
        }
        prev = p.held_ms;
    }
}
#endif

int lkl_core_lease_start(lkl_u32 threshold_ms)
{
    if (threshold_ms == 0 && !LEASE_DIAG_ENABLED && !LKL_TARGET_HOST_D0)
        return 0;
    wd.stop = 0;
    wd.threshold_ms = threshold_ms;
    wd.wall_bound_ms = threshold_ms > WALL_BOUND_MIN_MS / 20u ? (threshold_ms > 0xffffffffu / 20u ? 0xffffffffu : threshold_ms * 20u) : WALL_BOUND_MIN_MS;
#if LKL_SMP
    wd.samples = wd.trips = wd.max_live_held_ms = 0;
    lkl_zero(wd.cpu_ms, sizeof(wd.cpu_ms));
#else
    wd.samples = wd.trips = wd.max_live_held_ms = wd.cpu_ms = 0;
#endif
#if LEASE_DIAG_ENABLED
    lkl_zero(lease_diag, sizeof(lease_diag));
    lkl_cpu_sample_configure((unsigned long)__core_text_start,
                             (unsigned long)__core_code_end);
#endif
    __atomic_store_n(&wd.flags, threshold_ms ? LKL_LEASE_F_ARMED : 0, __ATOMIC_RELEASE);
    wd.tid = OPS->thread_create(sampler, (void *)0);
    if (wd.tid == 0) {
#if LEASE_DIAG_ENABLED
        if (!LKL_TARGET_PROF_STACKS)
            lkl_cpu_sample_configure(0, 0);
#endif
        __atomic_store_n(&wd.flags, 0, __ATOMIC_RELEASE);
        wd.threshold_ms = 0;
        return LKL_ENOMEM;
    }
    return 0;
}

/* Idempotent; a wedged sampler must not trap the HALT syscall in its join. */
int lkl_core_lease_stop(void)
{
    if (wd.tid == 0)
        return 0;
    __atomic_store_n(&wd.stop, 1, __ATOMIC_RELEASE);
    lkl_host_wake(&wd.stop);
    if (lkl_host_thread_join_bounded(wd.tid, 100) != 0)
        return LKL_EBUSY;
    wd.tid = 0;
#if LEASE_DIAG_ENABLED
    if (!LKL_TARGET_PROF_STACKS)
        lkl_cpu_sample_configure(0, 0);
#endif
    return 0;
}

/* Counters that live in the core (knob and sampler); readable in any state. */
void lkl_core_lease_counters(struct lkl_snap_lease *o)
{
    o->flags |= __atomic_load_n(&wd.flags, __ATOMIC_ACQUIRE);
    o->threshold_ms = wd.threshold_ms;
    o->samples = __atomic_load_n(&wd.samples, __ATOMIC_RELAXED);
    o->trips = __atomic_load_n(&wd.trips, __ATOMIC_RELAXED);
    o->max_live_held_ms = __atomic_load_n(&wd.max_live_held_ms, __ATOMIC_RELAXED);
#if LKL_SMP
    o->held_cpu_ms = __atomic_load_n(&wd.cpu_ms[0], __ATOMIC_RELAXED);
    for (lkl_u32 cpu = 0; cpu < o->ncpus; cpu++)
        if (cpu < LKL_SNAP_LEASE_BASE_CPUS)
            o->cpus[cpu].held_cpu_ms = cpu == 0 ? o->held_cpu_ms : __atomic_load_n(&wd.cpu_ms[cpu], __ATOMIC_RELAXED);
        else
            ((struct lkl_snap_lease_with_bind *)o)->cpus_ext[cpu - LKL_SNAP_LEASE_BASE_CPUS].held_cpu_ms =
                __atomic_load_n(&wd.cpu_ms[cpu], __ATOMIC_RELAXED);
#else
    o->held_cpu_ms = __atomic_load_n(&wd.cpu_ms, __ATOMIC_RELAXED);
    if (o->ncpus)
        o->cpus[0].held_cpu_ms = o->held_cpu_ms;
#endif
    o->wall_bound_ms = wd.wall_bound_ms;
}

#if defined(LKL_SMP) && LKL_TARGET_SMP_WATCHDOG_STATS
lkl_u64 lkl_core_lease_watchdog_trips(void)
{
    return __atomic_load_n(&wd.trips, __ATOMIC_RELAXED);
}
#endif

#if LKL_SMP
void lkl_core_lease_brief(struct lkl_lease_brief *o)
{
    struct k_peek p;

    lkl_zero(o, sizeof(*o));
    if (lkl_cpu_lease_peek(&p) == 0)
        lease_brief_from_peek(o, &p);
}

/* Kernel-side values: lock-free reads of the LKL kernel's statics; run inside a guarded entry. */
int lkl_core_lease_fill(void *arg)
{
    struct lkl_snap_lease *o = arg;
    static struct k_holdhist hh;    /* too big for the stack of a short frame; the caller serialises (snap_lock) */
    lkl_u32 k, b, ncpus = 1;

    if (lkl_cpu_acct_holdhist_snapshot(&hh) == 0) {
        for (k = 0; k < HIST_KINDS; k++)
            for (b = 0; b < HIST_BUCKETS; b++) {
                o->kind_holds[k] += hh.count[k][b];
                o->kind_tsc[k] += hh.tsc[k][b];
                o->hist_count[b] += hh.count[k][b];
                o->hist_tsc[b] += hh.tsc[k][b];
            }
        for (k = 0; k < HIST_KINDS; k++) {
            o->holds_total += o->kind_holds[k];
            o->held_tsc_total += o->kind_tsc[k];
        }
        o->max_tsc = hh.max_tsc;
        o->max_kind = hh.max_kind;
        o->max_key = hh.max_key;
        o->max_switches = hh.max_switches;
    }
    if (o->version == LKL_SNAP_LEASE_VERSION) {
        o->ncpus = ncpus = lkl_ncpus();
        if (o->size < sizeof(struct lkl_snap_lease_with_bind) && ncpus > LKL_SNAP_LEASE_BASE_CPUS)
            o->ncpus = ncpus = LKL_SNAP_LEASE_BASE_CPUS;
        o->borrowed_schedule_refusals = lkl_thread_borrowed_schedule_refusals();
        if (o->size >= sizeof(struct lkl_snap_lease_with_bind)) {
            struct lkl_snap_lease_with_bind *full = (void *)o;

            for (k = 0; k < ncpus; k++)
                for (b = 0; b < LKL_SNAP_LEASE_REFUSAL_SITES; b++) {
                    struct lkl_snap_lease_refusal_site *r = &full->refusal_sites[k][b];
                    unsigned long site, state;
                    lkl_u64 count;
                    int pid;

                    if (!lkl_thread_borrowed_schedule_site(k, b, &site, &count, &pid, &state))
                        continue;
                    r->site = site;
                    r->count = count;
                    r->pid = pid;
                    r->state = state;
                }
        }
        lkl_cpu_acct_bind_snapshot(&((struct lkl_snap_lease_with_bind *)o)->bind);
    }
    for (k = 0; k < ncpus; k++) {
        struct lkl_snap_lease_with_bind *full = (struct lkl_snap_lease_with_bind *)o;
        struct lkl_snap_lease_cpu *c = k < LKL_SNAP_LEASE_BASE_CPUS ?
            &o->cpus[k] : &full->cpus_ext[k - LKL_SNAP_LEASE_BASE_CPUS];
        struct k_peek p;

        if (o->ncpus) {
            struct lkl_snap_lease_cpu_acct *acct = k < LKL_SNAP_LEASE_BASE_CPUS ?
                &o->cpu_acct[k] : &full->cpu_acct_ext[k - LKL_SNAP_LEASE_BASE_CPUS];

            lkl_cpu_token_acct_snapshot(k, acct);
        }
        if (lkl_cpu_lease_peek_cpu(k, &p) != 0)
            continue;
        c->owner = p.owner; c->held_ms = p.held_ms; c->hold_hint = p.hold_hint;
        c->pc = p.pc; c->caller_pc = p.caller_pc; c->switches = p.switches;
        c->cur_pid = p.cur_pid; c->cur_state = p.cur_state; c->cur_key = p.cur_key;
        lkl_copy(c->cur_comm, p.cur_comm, sizeof(c->cur_comm));
        c->hostop_ph = p.hostop_ph; c->hostop_ip = p.hostop_ip; c->hostop_ms = p.hostop_ms;
        c->hostop_a = p.hostop_a; c->hostop_b = p.hostop_b;
        c->count = p.count; c->handoffs = p.handoffs; c->sleepers = p.sleepers;
        c->irq_flags = p.irq_flags;
        c->holder_run_state = (lkl_u32)lkl_host_thread_runstate((void *)(unsigned long)p.owner);
        if (k != 0)
            continue;
        if (c->owner)
            o->flags |= LKL_LEASE_F_HELD;
        o->owner = c->owner; o->held_ms = c->held_ms; o->hold_hint = c->hold_hint;
        o->pc = c->pc; o->caller_pc = c->caller_pc; o->switches = c->switches;
        o->cur_pid = c->cur_pid; o->cur_state = c->cur_state;
        lkl_copy(o->cur_comm, c->cur_comm, sizeof(o->cur_comm));
        o->hostop_ph = c->hostop_ph; o->hostop_ip = c->hostop_ip; o->hostop_ms = c->hostop_ms;
        o->count = c->count; o->handoffs = c->handoffs; o->sleepers = c->sleepers;
        o->irq_flags = c->irq_flags; o->host_irq_pending = lkl_host_irq_pending();
        o->holder_run_state = c->holder_run_state;
    }
    return 0;
}
#else

void lkl_core_lease_brief(struct lkl_lease_brief *o)
{
    struct k_peek p;
    unsigned k;

    for (k = 0; k < sizeof(*o); k++)
        ((char *)o)[k] = 0;
    if (lkl_cpu_lease_peek(&p) != 0)
        return;
    o->owner = p.owner; o->count = p.count; o->handoffs = p.handoffs; o->held_ms = p.held_ms; o->pc = p.pc;
    o->hold_hint = p.hold_hint; o->hostop_ph = p.hostop_ph; o->hostop_ip = p.hostop_ip; o->pid = p.cur_pid;
    o->run_state = (lkl_s32)lkl_host_thread_runstate((void *)(unsigned long)p.owner);
    for (k = 0; k < sizeof(o->comm); k++)
        o->comm[k] = p.cur_comm[k];
}

/* Kernel-side values: lock-free reads of the LKL kernel's statics; run inside a guarded entry. */
int lkl_core_lease_fill(void *arg)
{
    struct lkl_snap_lease *o = arg;
    static struct k_holdhist hh;    /* too big for the stack of a short frame; the caller serialises (snap_lock) */
    struct k_peek p;
    lkl_u32 k, b;

    if (lkl_cpu_acct_holdhist_snapshot(&hh) == 0) {
        for (k = 0; k < HIST_KINDS; k++)
            for (b = 0; b < HIST_BUCKETS; b++) {
                o->kind_holds[k] += hh.count[k][b];
                o->kind_tsc[k] += hh.tsc[k][b];
                o->hist_count[b] += hh.count[k][b];
                o->hist_tsc[b] += hh.tsc[k][b];
            }
        for (k = 0; k < HIST_KINDS; k++) {
            o->holds_total += o->kind_holds[k];
            o->held_tsc_total += o->kind_tsc[k];
        }
        o->max_tsc = hh.max_tsc;
        o->max_kind = hh.max_kind;
        o->max_key = hh.max_key;
        o->max_switches = hh.max_switches;
    }
    if (lkl_cpu_lease_peek(&p) == 0) {
        if (p.owner)
            o->flags |= LKL_LEASE_F_HELD;
        o->owner = p.owner; o->held_ms = p.held_ms; o->hold_hint = p.hold_hint;
        o->pc = p.pc; o->caller_pc = p.caller_pc; o->switches = p.switches;
        o->cur_pid = p.cur_pid; o->cur_state = p.cur_state;
        for (k = 0; k < sizeof(o->cur_comm); k++)
            o->cur_comm[k] = p.cur_comm[k];
        o->hostop_ph = p.hostop_ph; o->hostop_ip = p.hostop_ip; o->hostop_ms = p.hostop_ms;
        o->count = p.count; o->handoffs = p.handoffs; o->sleepers = p.sleepers;
        o->irq_flags = p.irq_flags; o->host_irq_pending = lkl_host_irq_pending();
        o->holder_run_state = (lkl_u32)lkl_host_thread_runstate((void *)(unsigned long)p.owner);
        if (o->version == LKL_SNAP_LEASE_VERSION) {
            struct lkl_snap_lease_cpu *c = &o->cpus[0];

            o->ncpus = 1;
            c->owner = p.owner; c->held_ms = p.held_ms; c->hold_hint = p.hold_hint;
            c->pc = p.pc; c->caller_pc = p.caller_pc; c->switches = p.switches;
            c->cur_pid = p.cur_pid; c->cur_state = p.cur_state; c->cur_key = p.cur_key;
            lkl_copy(c->cur_comm, p.cur_comm, sizeof(c->cur_comm));
            c->hostop_ph = p.hostop_ph; c->hostop_ip = p.hostop_ip; c->hostop_ms = p.hostop_ms;
            c->hostop_a = p.hostop_a; c->hostop_b = p.hostop_b;
            c->count = p.count; c->handoffs = p.handoffs; c->sleepers = p.sleepers;
            c->irq_flags = p.irq_flags;
            c->holder_run_state = o->holder_run_state;
        }
    }
    return 0;
}

#endif

/* ---- control-plane lease waits (kernel cpu_lease.inc: lkl_cpu_ctl_arm) -------------------------------------------------------------------------
 * A ctl op that enters Linux and finds the CPU lease busy must neither wait for ever nor be unkillable: the kernel's lkl_cpu_get() asks
 * ctl_budget() (the calling thread's budget, set around the op by lkl_core_ctl_mark) and, for a marked thread, waits in ctl_wait() (a PCATCH host
 * wait on ctl_word, woken by ctl_notify() whenever the lease is released) for at most that long: -EBUSY on expiry, -EINTR on a signal, before any
 * Linux state was touched.  Armed after BOOT, disarmed at teardown; unmarked threads (endpoints, kthreads) keep the unbounded protocol. */
#define CTL_LEASE_BUDGET_MS 10000u

extern void lkl_cpu_ctl_arm(unsigned int (*budget_ms)(void), unsigned int (*seen)(void), int (*wait)(unsigned int seen, unsigned int ms),
                            void (*notify)(void));

static lkl_u32 ctl_word;
static lkl_u32 ctl_armed;
static lkl_u32 ctl_budget_ms = CTL_LEASE_BUDGET_MS;

static unsigned int ctl_budget(void) { return lkl_host_ctl_budget(); }
static unsigned int ctl_seen(void) { return __atomic_load_n(&ctl_word, __ATOMIC_ACQUIRE); }
static int ctl_wait(unsigned int seen, unsigned int ms)
{
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("lease.ctl_wait"));     /* a control thread waiting for the lease: ctl_notify moves the word at every release that has a waiter */

    return lkl_mw_wait_ms_intr(&mw, &ctl_word, seen, ms);
}
static void ctl_notify(void)
{
    __atomic_add_fetch(&ctl_word, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&ctl_word);
}

void lkl_core_ctl_lease_arm(int on)
{
    __atomic_store_n(&ctl_armed, on != 0, __ATOMIC_RELEASE);
    if (on)
        lkl_cpu_ctl_arm(ctl_budget, ctl_seen, ctl_wait, ctl_notify);
    else
        lkl_cpu_ctl_arm((unsigned int (*)(void))0, (unsigned int (*)(void))0, (int (*)(unsigned int, unsigned int))0, (void (*)(void))0);
}

/* Around one ctl op of a control thread (not for BOOT/INIT, which start Linux, nor for ops that block by design). */
void lkl_core_ctl_mark(int on)
{
    if (!__atomic_load_n(&ctl_armed, __ATOMIC_ACQUIRE))
        return;
    lkl_host_ctl_budget_set(on ? ctl_budget_ms : 0);
}

#if LKL_CORE_TEST
void lkl_core_ctl_budget_set(lkl_u32 ms) { ctl_budget_ms = ms ? ms : CTL_LEASE_BUDGET_MS; }
#endif
