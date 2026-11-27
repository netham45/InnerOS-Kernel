/*
 * lease.c - the CPU-lease watchdog (plan section 5, containment item 6).
 *
 * Counting is the LKL kernel's own always-on cpu_acct (every completed hold: kind, cycles histogram, longest hold, its
 * task key; plus a lock-free peek at the hold in progress: owner, age, call site, current task, host op in flight).  This
 * file only (1) reports those through SNAPSHOT (LKL_SNAP_LEASE), and (2) when BOOT's knob lease_watchdog_ms is non-zero,
 * runs one sampler kthread that peeks every few milliseconds and declares the core DEAD (LKL_HOST_DEAD_WATCHDOG) when a
 * single hold has kept its holder ON A CPU longer than the threshold (a spinning / livelocked holder), or has lasted longer than the
 * wall bound max(20 x threshold, 30 s) whatever the holder did (a holder asleep for ever: a deadlock).  The on-CPU time is sampled: at
 * every sample the holder's host thread state is read (lkl_host_thread_runstate: TDS_RUNNING = on a CPU) and the interval since the
 * previous sample (capped at two sampling periods, so a sampler that was itself starved credits nothing it did not observe) is charged
 * to the hold's on-CPU time only when the holder is running.  A holder that is runnable but not running (host CPU contention) or asleep
 * in the host (vm_wait under memory pressure, a page-in) accrues wall time only: that is a loaded host, not a wedged core.
 * DEAD is the only action: the watchdog kills nothing, and with the knob off (default) no thread exists and nothing here runs outside a
 * SNAPSHOT call.  No printing.
 */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_lease.h"
#include "lease_internal.h"
#include "lkl_mw.h"

#define OPS (&lkl_core_host_ops)

extern int lkl_cpu_lease_peek(struct k_peek *out);
extern int lkl_cpu_acct_holdhist_snapshot(struct k_holdhist *out);

#define SAMPLE_MS 10u
#define RUNSTATE_ON_CPU 4            /* FreeBSD TDS_RUNNING (identical enum on 11.0, 11.4 and 14.4) */

static struct {
    lkl_u32 stop;                   /* word the sampler sleeps on */
    lkl_u32 threshold_ms;           /* 0 = no sampler */
    lkl_u32 flags;                  /* LKL_LEASE_F_ARMED | TRIPPED (atomic) */
    lkl_u64 tid;
    lkl_u64 samples, trips, max_live_held_ms;
    lkl_u64 cpu_ms;                 /* the current hold's sampled on-CPU time (published for SNAPSHOT) */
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
        if (lkl_cpu_lease_peek(&p) != 0)
            continue;
        __atomic_fetch_add(&wd.samples, 1, __ATOMIC_RELAXED);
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
        why = tripped_by(p.held_ms, prev, cpu_ms, wd.threshold_ms, wd.wall_bound_ms);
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

int lkl_core_lease_start(lkl_u32 threshold_ms)
{
    if (threshold_ms == 0)
        return 0;
    wd.stop = 0;
    wd.threshold_ms = threshold_ms;
    wd.wall_bound_ms = threshold_ms > WALL_BOUND_MIN_MS / 20u ? (threshold_ms > 0xffffffffu / 20u ? 0xffffffffu : threshold_ms * 20u) : WALL_BOUND_MIN_MS;
    wd.samples = wd.trips = wd.max_live_held_ms = wd.cpu_ms = 0;
    __atomic_store_n(&wd.flags, LKL_LEASE_F_ARMED, __ATOMIC_RELEASE);
    wd.tid = OPS->thread_create(sampler, (void *)0);
    if (wd.tid == 0) {
        __atomic_store_n(&wd.flags, 0, __ATOMIC_RELEASE);
        wd.threshold_ms = 0;
        return LKL_ENOMEM;
    }
    return 0;
}

/* Idempotent; joins the sampler (it exits within one SAMPLE_MS, or at once on DEAD). */
void lkl_core_lease_stop(void)
{
    if (wd.tid == 0)
        return;
    __atomic_store_n(&wd.stop, 1, __ATOMIC_RELEASE);
    lkl_host_wake(&wd.stop);
    (void)OPS->thread_join(wd.tid);
    wd.tid = 0;
}

/* Counters that live in the core (knob and sampler); readable in any state. */
void lkl_core_lease_counters(struct lkl_snap_lease *o)
{
    o->flags |= __atomic_load_n(&wd.flags, __ATOMIC_ACQUIRE);
    o->threshold_ms = wd.threshold_ms;
    o->samples = __atomic_load_n(&wd.samples, __ATOMIC_RELAXED);
    o->trips = __atomic_load_n(&wd.trips, __ATOMIC_RELAXED);
    o->max_live_held_ms = __atomic_load_n(&wd.max_live_held_ms, __ATOMIC_RELAXED);
    o->held_cpu_ms = __atomic_load_n(&wd.cpu_ms, __ATOMIC_RELAXED);
    o->wall_bound_ms = wd.wall_bound_ms;
}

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
    }
    return 0;
}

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
