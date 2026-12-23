/*
 * wakewd.c - the always-on wake watchdog (docs/PS5_WAKE_WATCHDOG.md).
 *
 * One native kthread, independent of every guest token and of the guest's tick: it sleeps in a DEAD-agnostic timed wait (250 ms), so it keeps reporting while the guest is stalled,
 * while the core is DEAD and while teardown is stuck.  Each tick it calls lkl_host_wake_watch() (core/host/host_wait.c) with a fixed budget - a bounded number of thread records
 * visited, a bounded number of events emitted, nothing allocated - and prints every finding as one `ps5: wakewd` line (and, under a PF build, one PF_WAKE_STUCK record).  Every ten
 * seconds it prints a heartbeat with the cumulative counters.  A heartbeat with word=0 timer=0 mutex=0 owed=0 granted=0 says only this: no sleep on a host semaphore, host mutex or
 * word wait (the covered set in docs/PS5_WAKE_WATCHDOG.md) was found with its predicate true for 100 ms in two visits, in the records the bounded sweep reached (`passes` counts
 * complete sweeps).  It says nothing about wakes that never reach those objects (Linux futex / scheduler / IPI paths) and nothing while `deferred` is non-zero.  A log without any
 * `ps5: wakewd` line means the watchdog was not running.
 *
 * What a finding means is defined in core/host/lkl_host.h (LKL_HOST_WD_*).  The thread never takes the CPU lease and never calls into Linux.
 * The same thread carries the core trail (core/entry/trail.c, one `ps5: trail` sample a second): it needs nothing of the guest, so it keeps printing in a freeze.
 */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_target.h"
#include "trail.h"

#if defined(LKL_PF) && LKL_PF
#include "lkl_pf.h"
#define PF_KIND(name, id, desc) PF_##name = id,
enum {
#include "lkl_pf_kinds_wait.h"
};
#undef PF_KIND
#endif

#define OPS (&lkl_core_host_ops)

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

#define WW_TICK_MS      250u            /* the scan period */
#define WW_MIN_MS       100u            /* a lost-wake finding must be this old */
#define WW_CONFIRM      2u              /* consecutive visits of the same sleep */
#define WW_RECORDS      256u            /* thread records visited per tick (a bound on the work, not on the coverage: the cursor persists) */
#define WW_EVENTS       16u             /* events per tick; the rest stays pending in the thread records */
#define WW_BEAT_NS      10000000000ull  /* heartbeat period */
#define WW_CAL_NS       1000000000ull   /* TSC calibration window */

static struct {
    lkl_u32 stop;                       /* the word the thread sleeps on */
    lkl_u64 tid;
    struct lkl_host_wd_stats st;
    lkl_u64 base_ns, base_tsc, khz;
    lkl_u64 beat_ns;
    lkl_u32 rq_tick;                    /* ticks since the last runnable-wait snapshot */
    lkl_u64 rq_calls, rq_events, rq_over_seen, rq_max_age_ns, rq_dropped;
    lkl_u32 rq_tracked, rq_over, rq_cursor;
} ww;

/* The kernel's runnable-wait table (kernel/arch/lkl/include/asm/wait_track.h, kernel/arch/lkl/kernel/wait_track.c): every task waiting on a guest runqueue for a CPU, lock-free, read
 * here without a CPU token.  Layout mirrored; both sides assert the size. */
#define WW_RQ_MAX 16
struct k_wt_entry {
    lkl_u32 pid, tgid, cpu, pad;
    lkl_u64 age_tsc;
    char comm[16];
};
struct k_wt_snap {
    lkl_u32 version, count, slots, tracked, over, next;
    lkl_u64 max_age_tsc, now_tsc, dropped;
    struct k_wt_entry e[WW_RQ_MAX];
};
_Static_assert(sizeof(struct k_wt_snap) == 688, "kernel struct lkl_wait_track_snap layout");
int lkl_wait_track_snapshot(struct k_wt_snap *out, lkl_u64 min_age_tsc, lkl_u32 start);

/* Ladder memory of the runnable waits already reported (pid + the TSC at which it was queued identify one wait); a full cache re-reports, it never suppresses. */
#define WW_RQ_SEEN 64u
static struct {
    lkl_u32 pid, level;
    lkl_u64 queued_tsc;
} ww_seen[WW_RQ_SEEN];
static lkl_u32 ww_seen_next;
static void ww_runq(lkl_u64 tsc_unused);

static const char *const ww_kind[] = { "?", "word_lost", "timer_late", "mutex_lost", "sem_owed", "sem_granted", "sleeper" };
/* The stranded-endpoint watch (core/entry/eptwatch.c) runs and stops with this watchdog; weak so a host test of this file links without it. */
/* The stutter attribution (stutter_run.c, LKL_PF builds) runs beside this watchdog. */
extern int lkl_core_stutter_start(void) __attribute__((weak));
extern int lkl_core_stutter_stop(void) __attribute__((weak));
extern int lkl_core_ept_watch_start(void) __attribute__((weak));
extern int lkl_core_ept_watch_stop(void) __attribute__((weak));
/* V1 (dev/dev_virtio.c): weak so a host test of this file links without the device layer. */
extern void dev_virtio_vq_watch(int summary) __attribute__((weak));
/* The per-thread wait recorder's printer (core/entry/wrec.c): weak so a host test of this file links without it. */
extern void lkl_wrec_tick(lkl_u64 now_ns, lkl_u64 tsc, lkl_u64 tsc_khz) __attribute__((weak));
extern void lkl_wrec_reset(void) __attribute__((weak));

#if LKL_TARGET_TD_SCHED_PROBE
/* The scheduler state of one thread of a SEM_GRANTED finding (the recipient that never ran, the thread that granted to it): is it queued behind something better, and on which CPU? */
static void
ww_sched(const char *who, lkl_u32 tid, void *td)
{
    struct lkl_host_td_probe o;

    if (td == (void *)0 || lkl_host_thread_probe(td, &o) != 0) {
        lkl_printf("ps5: wakewd-sched tid=%u %s=%llx gone\n", tid, who, (unsigned long long)(unsigned long)td);
        return;
    }
    lkl_printf("ps5: wakewd-sched tid=%u %s=%llx st=%d oncpu=%d sel=%d pri=%d base=%d cls=%d user=%d htid=%d %.15s\n", tid, who, (unsigned long long)(unsigned long)td,
               o.state, o.oncpu, (int)o.sel, (int)o.pri, (int)o.base, (int)o.cls, (int)o.user, o.tid, o.name);
}
#endif

/* Every finding that says "this sleeper was (or should have been) woken and has not run" carries the host's view of the sleeper (state, CPU, priority) and of its waker: a thread that was
 * woken and is still asleep in the guest's words (WORD_LOST with sig_n > 0) is either not on the sleep queue (a real lost wake) or runnable and never dispatched by the host (rs=2/3).  Only the
 * every-sleeper SLEEPER ladder is left out: it would probe every idle thread. */
static int
ww_probe_kind(lkl_u32 kind)
{
    return kind >= LKL_HOST_WD_WORD_LOST && kind <= LKL_HOST_WD_SEM_GRANTED;
}

static void
ww_emit(const struct lkl_host_wd_event *e, void *arg)
{
    int rs = -1;

    (void)arg;
    if (ww_probe_kind(e->kind))
        rs = lkl_host_thread_runstate(e->td);       /* 1 asleep (the wakeup(9) never ran it), 2/3 runnable (the host never scheduled it), 4 on a CPU */
    lkl_printf("ps5: wakewd %s l=%u tid=%u %.15s obj=%llx age=%llu a=%llx b=%llx sg=%llu/%u/%llx rs=%d\n",
               e->kind < 7 ? ww_kind[e->kind] : ww_kind[0], e->level, e->tid, e->name, (unsigned long long)e->obj,
               (unsigned long long)(e->age_ns / 1000000ull), (unsigned long long)e->a, (unsigned long long)e->b,
               (unsigned long long)(e->sig_age_ns / 1000000ull), e->sig_n, (unsigned long long)(unsigned long)e->sig_td, rs);
#if LKL_TARGET_TD_SCHED_PROBE
    if (ww_probe_kind(e->kind)) {
        ww_sched("recip", e->tid, e->td);
        ww_sched("waker", e->tid, e->sig_td);
    }
#endif
#if defined(LKL_PF) && LKL_PF
    if (lkl_pf_active()) {
        uint64_t now = lkl_pf_now_ns();

        lkl_pf_rec(PF_WAKE_STUCK, e->tid, now - e->age_ns, now, (uint64_t)e->kind << 32 | e->level, e->obj,
                   (uint64_t)(e->sig_age_ns / 1000ull) << 32 | e->sig_n);
    }
#endif
}

static void
ww_beat(lkl_u64 now_ns)
{
    const struct lkl_host_wd_stats *s = &ww.st;

    ww.beat_ns = now_ns;
    lkl_printf("ps5: wakewd ok scans=%llu passes=%llu armed=%u max_age_ms=%llu ev=%llu deferred=%llu word=%llu timer=%llu mutex=%llu owed=%llu granted=%llu\n",
               (unsigned long long)s->scans, (unsigned long long)s->passes, s->armed_now, (unsigned long long)(s->max_age_ns / 1000000ull),
               (unsigned long long)s->events, (unsigned long long)s->deferred, (unsigned long long)s->word_lost, (unsigned long long)s->timer_late,
               (unsigned long long)s->mutex_lost, (unsigned long long)s->sem_owed, (unsigned long long)s->sem_granted);
    lkl_printf("ps5: wakewd sleepers hist=%u/%u/%u/%u/%u oldest_ms=%llu tid=%u kind=%u obj=%llx name=%.15s ladder_ev=%llu\n",
               s->age_hist[0], s->age_hist[1], s->age_hist[2], s->age_hist[3], s->age_hist[4], (unsigned long long)(s->oldest_age_ns / 1000000ull),
               s->oldest_tid, s->oldest_kind, (unsigned long long)s->oldest_obj, s->oldest_name, (unsigned long long)s->sleeper_events);
}

/* One tick (the thread body without its sleep, so a host test can drive it with a clock of its own). */
static void
ww_tick(lkl_u64 now_ns, lkl_u64 tsc)
{
    struct lkl_host_wd_scan sc = { 0 };

    if (ww.base_ns == 0) {
        ww.base_ns = now_ns;
        ww.base_tsc = tsc;
        ww.beat_ns = now_ns;
        return;
    }
    if (now_ns > ww.base_ns && now_ns - ww.base_ns >= (ww.khz ? WW_CAL_NS : WW_TICK_MS * 1000000ull / 2)) {
        ww.khz = (tsc - ww.base_tsc) * 1000000ull / (now_ns - ww.base_ns);      /* cycles per ms; the window is short enough not to overflow */
        ww.base_ns = now_ns;
        ww.base_tsc = tsc;
    }
    if (ww.khz == 0)
        return;
    sc.now_ns = now_ns;
    sc.tsc_khz = ww.khz;
    sc.min_ms = WW_MIN_MS;
    sc.confirm = WW_CONFIRM;
    sc.max_records = WW_RECORDS;
    sc.max_events = WW_EVENTS;
    sc.emit = ww_emit;
    lkl_host_wake_watch(&sc, &ww.st);
    if (dev_virtio_vq_watch != 0)               /* V1: lost kick / lost completion on every virtqueue, on this independent thread */
        dev_virtio_vq_watch(now_ns - ww.beat_ns >= WW_BEAT_NS);
    if (++ww.rq_tick >= 4u) {                   /* once a second */
        ww.rq_tick = 0;
        ww_runq(tsc);
    }
    if (lkl_wrec_tick != 0)                     /* the per-thread wait recorder: new stalls at once, the top threads every 15 s */
        lkl_wrec_tick(now_ns, tsc, ww.khz);
    if (now_ns - ww.beat_ns >= WW_BEAT_NS) {
        ww_beat(now_ns);
        lkl_printf("ps5: wakewd rq calls=%llu tracked=%u over=%u over_seen=%llu max_age_ms=%llu dropped=%llu ev=%llu\n", (unsigned long long)ww.rq_calls, ww.rq_tracked, ww.rq_over,
                   (unsigned long long)ww.rq_over_seen, (unsigned long long)(ww.rq_max_age_ns / 1000000ull), (unsigned long long)ww.rq_dropped, (unsigned long long)ww.rq_events);
    }
}

static void
ww_runq(lkl_u64 tsc_unused)
{
    static struct k_wt_snap snap;
    lkl_u32 round;

    (void)tsc_unused;
    ww.rq_calls++;
    for (round = 0; round < 4; round++) {       /* up to four snapshots a second: more than 16 overdue tasks are walked through with the rotating cursor */
        lkl_u32 i, j;

        if (lkl_wait_track_snapshot(&snap, WW_MIN_MS * ww.khz, ww.rq_cursor) != 0)
            return;
        ww.rq_cursor = snap.next;               /* 0 once a snapshot did not fill its entries: the whole table was seen */
        if (round == 0) {
            ww.rq_tracked = snap.tracked;
            ww.rq_over = snap.over;
            ww.rq_dropped = snap.dropped;
            ww.rq_max_age_ns = snap.max_age_tsc * 1000000ull / ww.khz;
            ww.rq_over_seen += snap.over;
        }
        for (i = 0; i < snap.count && i < WW_RQ_MAX; i++) {
            const struct k_wt_entry *e = &snap.e[i];
            lkl_u64 age_ms = e->age_tsc / ww.khz, queued = snap.now_tsc - e->age_tsc, thr = WW_MIN_MS;
            lkl_u32 level = 0, slot = WW_RQ_SEEN;

            while (level < 14 && age_ms / 10 >= thr) {
                thr *= 10;
                level++;
            }
            for (j = 0; j < WW_RQ_SEEN; j++)
                if (ww_seen[j].pid == e->pid && ww_seen[j].queued_tsc == queued) {
                    slot = j;
                    break;
                }
            if (slot == WW_RQ_SEEN) {           /* a wait not seen before (or evicted from the cache: it is then reported again, never suppressed) */
                slot = ww_seen_next++ % WW_RQ_SEEN;
                ww_seen[slot].pid = e->pid;
                ww_seen[slot].queued_tsc = queued;
                ww_seen[slot].level = 0;
            } else if (ww_seen[slot].level >= level + 1u) {
                continue;                       /* this step of this wait was reported already */
            }
            ww_seen[slot].level = level + 1u;
            ww.rq_events++;
            lkl_printf("ps5: wakewd runq_wait l=%u tid=%u %.15s cpu=%u age=%llu tgid=%u\n", level, e->pid, e->comm, e->cpu, (unsigned long long)age_ms, e->tgid);
#if defined(LKL_PF) && LKL_PF
            if (lkl_pf_active()) {
                uint64_t now = lkl_pf_now_ns();

                lkl_pf_rec(PF_WAKE_STUCK, e->pid, now - age_ms * 1000000ull, now, 6ull << 32 | level, 0, 0);
            }
#endif
        }
        if (ww.rq_cursor == 0)
            break;
    }
}

static void
ww_thread(void *unused)
{
    (void)unused;
    while (!__atomic_load_n(&ww.stop, __ATOMIC_ACQUIRE)) {
        /* DEAD does not interrupt a teardown wait: the watchdog outlives the core's death and still reports. */
        if (lkl_host_wait_ms_teardown(&ww.stop, 0, WW_TICK_MS) == 0)
            break;                                  /* the stop word moved */
        ww_tick(OPS->time(), __builtin_ia32_rdtsc());
        lkl_trail_tick(OPS->time(), &ww.st);
    }
}

int
lkl_core_wake_watch_start(void)
{
    if (ww.tid != 0)
        return 0;
    __atomic_store_n(&ww.stop, 0, __ATOMIC_RELEASE);
    ww.st = (struct lkl_host_wd_stats){ 0 };
    lkl_trail_reset();
    if (lkl_wrec_reset != 0)
        lkl_wrec_reset();
    ww.base_ns = ww.base_tsc = ww.khz = ww.beat_ns = 0;
    ww.rq_tick = ww.rq_tracked = ww.rq_over = ww.rq_cursor = 0;
    ww.rq_calls = ww.rq_events = ww.rq_over_seen = ww.rq_max_age_ns = ww.rq_dropped = 0;
    for (ww_seen_next = 0; ww_seen_next < WW_RQ_SEEN; ww_seen_next++)
        ww_seen[ww_seen_next].pid = 0, ww_seen[ww_seen_next].level = 0, ww_seen[ww_seen_next].queued_tsc = 0;
    ww_seen_next = 0;
    ww.tid = OPS->thread_create(ww_thread, (void *)0);
    if (ww.tid != 0 && lkl_core_ept_watch_start != 0)
        (void)lkl_core_ept_watch_start();       /* a diagnostic: its failure never fails BOOT */
    if (ww.tid != 0 && lkl_core_stutter_start != 0)
        (void)lkl_core_stutter_start();         /* the same */
    return ww.tid == 0 ? LKL_ENOMEM : 0;
}

/* Idempotent; a wedged thread must not trap the HALT syscall in its join (EBUSY keeps its static state for the retry). */
int
lkl_core_wake_watch_stop(void)
{
    if (ww.tid == 0)
        return 0;
    if (lkl_core_ept_watch_stop != 0 && lkl_core_ept_watch_stop() != 0)
        return LKL_EBUSY;
    if (lkl_core_stutter_stop != 0 && lkl_core_stutter_stop() != 0)
        return LKL_EBUSY;
    __atomic_store_n(&ww.stop, 1, __ATOMIC_RELEASE);
    lkl_host_wake(&ww.stop);
    if (lkl_host_thread_join_bounded(ww.tid, 100) != 0)
        return LKL_EBUSY;
    ww.tid = 0;
    return 0;
}
