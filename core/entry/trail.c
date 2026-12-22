/*
 * trail.c - the core trail: a one-second `ps5: trail` carrier on the wake watchdog thread (see trail.h for the line set).
 *
 * K1: the 15 s `ps5: stats` line is driven by the guest's tick programming, so it stops in a freeze or a tickless guest; this carrier is driven by the watchdog thread and prints
 * `ovd_ms`, how long that line has been overdue, which is itself the freeze detector.  K2: the text ring's production and loss counters (host_log.c).  G3 / HL1: host gauges and
 * the host / proc lifetimes.  H0: the self-dump of the last minute, on alarm.
 *
 * Nothing here takes a lock, enters Linux or allocates: relaxed loads of other subsystems' counters, formatted into static buffers (one thread uses them).  The producers of the
 * other slices are `int <x>_line(char *buf, unsigned long n)` functions (body only); they are declared weak, so a build without one still links.
 */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_target.h"
#include "host_log.h"
#include "host_life.h"
#include "lease_internal.h"
#include "lkl_proc.h"
#include "trail.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;
extern int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) LKL_HIDDEN;

/* Producers of other slices (net_sock.c, bridge.c, window.c, ps5_s6_lines.c, fd_acct.c, dev_gpu.c) and the target hook. */
extern int lkl_net_io_line(char *buf, unsigned long n) __attribute__((weak));
extern int lkl_bridge_line(char *buf, unsigned long n) __attribute__((weak));
extern int lkl_win_line(char *buf, unsigned long n) __attribute__((weak));
extern int lkl_kq_line(char *buf, unsigned long n) __attribute__((weak));
extern int lkl_fd_acct_line(char *buf, unsigned long n) __attribute__((weak));
extern int lkl_dev_gpu_line(char *buf, unsigned long n) __attribute__((weak));
extern int lkl_target_trail_line(char *buf, unsigned long n) __attribute__((weak));
extern void dev_virtio_vq_watch(int summary) __attribute__((weak));    /* V1 (dev/dev_virtio.c): with summary != 0 it prints its inventory line */

#define LU(x) ((unsigned long long)(x))
#define NS_PER_S      1000000000ull
#define NS_PER_MS     1000000ull
#define SAMPLE_NS     NS_PER_S
#define SLOW_PERIOD   15u                   /* one producer line per second out of every 15 */
#define DEEP_GAP_NS   (60ull * NS_PER_S)    /* at most one dump a minute */
#define DEEP_PER_CLASS 3u                   /* ... and three per alarm class per boot */
#define DEEP_PER_TICK 25u                   /* dump lines per wakewd tick (250 ms): about 10 ms apart */
#define DEEP_THIN     4u                    /* every 4th second of the last minute */
#define DEEP_SAMPLES  15u
#define ALARM_OVD_MS  30000ull
#define ALARM_LEASE_MS 30000ull
#define ALARM_SLEEP_NS (30ull * NS_PER_S)
#define MAX_CPUS      16u
/* A sample body is stored with room for the longest dump prefix `ps5: trail deep=NNN a: `: 199 - 1 (newline) - 21 - 3 = 174 characters. */
#define SAMPLE_CAP    175u
#define CLASSES       5u

volatile lkl_u64 lkl_trail_deep_req;

static struct {
    lkl_u64 start_ns, last_ns, next_ns, last_deep_ns;
    lkl_u32 seq;
    lkl_u32 ext_req;
    lkl_u64 prev_loss;
    lkl_u32 loss_valid;
    lkl_u32 deep_id, deep_total;
    lkl_u8 class_n[CLASSES];
    /* the sample ring: the bodies of lines a and b, indexed by seq % LKL_TRAIL_RING; ring_seq says which sample a slot holds */
    lkl_u32 ring_seq[LKL_TRAIL_RING];
    char a[LKL_TRAIL_RING][SAMPLE_CAP];
    char b[LKL_TRAIL_RING][SAMPLE_CAP];
    /* the dump in progress */
    lkl_u32 d_active, d_phase, d_idx, d_lines, d_mask;
    lkl_u32 d_first, d_count;           /* thinned sample range of this dump: seq of the oldest, number of samples */
    const struct lkl_host_wd_stats *wd;
    char buf[LKL_TRAIL_LINE + 1];       /* scratch for one body */
    struct k_peek pk;
} T;

static unsigned
trail_ncpus(void)
{
#if LKL_SMP
    unsigned n = lkl_ncpus();

    return n > MAX_CPUS ? MAX_CPUS : n;
#else
    return 1;
#endif
}

static unsigned
digits(lkl_u32 v)
{
    unsigned d = 1;

    while (v >= 10) {
        v /= 10;
        d++;
    }
    return d;
}

/* The lease and the kernel's statics are read only while the guest is RUNNING (a stopped or not yet started kernel is never entered). */
static int
lease_running(void)
{
    return lkl_ld32(&lkl_keep.state) == LKL_STATE_RUNNING;
}

/* ---- the producer lines ------------------------------------------------------------------------------------------------------------------------------------------------------ */

static int
proc_line(char *buf, unsigned long n)
{
    static struct lkl_proc_stats s;
    int r;

    if (n == 0)
        return 0;
    lkl_proc_stats_get(&s);
    r = host_snprintf(buf, n,
        "proc live=%u created=%llu reaped=%llu orph=%llu/%llu/%llu fork1_retry=%llu/%llu vmspace_retry=%llu/%llu pasid=%llu/%llu leak=%llu wait=%llu thr=%llu/%llu forks=%llu failed=%llu exec=%llu/%llu",
        s.live, LU(s.endpoints_created), LU(s.reaped), LU(s.orphans_adopted), LU(s.orphans_exited), LU(s.orphans_failed), LU(s.fork1_retries), LU(s.fork1_retry_failed),
        LU(s.vmspace_retries), LU(s.vmspace_retry_failed), LU(s.vmspace_pasid_free), LU(s.vmspace_pasid_dropped), LU(s.vmspace_leaked), LU(s.vmspace_pasid_waits), LU(s.threads_created), LU(s.thread_exits),
        LU(s.forks + s.vforks), LU(s.fork_failed), LU(s.execs), LU(s.exec_failed));
    return r < 0 ? 0 : (int)((unsigned long)r < n ? (unsigned long)r : n - 1);
}

typedef int (*line_fn)(char *buf, unsigned long n);

/* The host's memory-pool counters (core/target/ps5/ps5_hostbe.c): absent on targets that have none. */
extern int lkl_target_d0_record_lo_line(char *buf, unsigned long n) __attribute__((weak));
extern int lkl_target_d0_record_hi_line(char *buf, unsigned long n) __attribute__((weak));
extern int lkl_target_power_cause_line(char *buf, unsigned long n) __attribute__((weak));

/* The periodic producers, one per second of every SLOW_PERIOD.  The net line keeps a delta state: only this thread calls it. */
static line_fn
slow_fn(unsigned i)
{
    switch (i) {
    case 0: return lkl_host_life_line;
    case 1: return proc_line;
    case 2: return lkl_net_io_line;
    case 3: return lkl_bridge_line;
    case 4: return lkl_win_line;
    case 5: return lkl_kq_line;
    case 6: return lkl_fd_acct_line;
    case 7: return lkl_dev_gpu_line;
    case 8: return lkl_target_d0_record_lo_line;
    case 9: return lkl_target_d0_record_hi_line;
    case 10: return lkl_target_power_cause_line;
    default: return (line_fn)0;
    }
}

/* ---- the lease line and the alarm inputs -------------------------------------------------------------------------------------------------------------------------------- */

/* c line: lease n=<cpus> <cpu>=<held_ms>/<sleepers>/<irq_pend_ms>/<pid> ...; returns the longest held_ms seen (the alarm input). */
static lkl_u64
lease_line(char *buf, unsigned long n, int *any)
{
    lkl_u64 worst = 0;
    unsigned long o = 0;
    unsigned cpu, ncpu = trail_ncpus();
    int r;

    *any = 0;
    r = host_snprintf(buf, n, "lease n=%u", ncpu);
    if (r < 0)
        return 0;
    o = (unsigned long)r < n ? (unsigned long)r : n - 1;
    for (cpu = 0; cpu < ncpu && o + 1 < n; cpu++) {
        if (lkl_cpu_lease_peek_cpu((int)cpu, &T.pk) != 0) {
            r = host_snprintf(buf + o, n - o, " %u=peek_fail", cpu);
        } else {
            if (T.pk.owner != 0 && T.pk.held_ms > worst)
                worst = T.pk.held_ms;
            r = host_snprintf(buf + o, n - o, " %u=%llu/%llu/%llu/%d", cpu, LU(T.pk.held_ms), LU(T.pk.sleepers), LU(T.pk.irq_pend_ms), (int)T.pk.cur_pid);
        }
        if (r < 0)
            break;
        o += (unsigned long)r < n - o ? (unsigned long)r : n - o - 1;
        *any = 1;
    }
    return worst;
}

/* ---- printing ------------------------------------------------------------------------------------------------------------------------------------------------------------------- */

/* One producer line, `ps5: trail <body>`: the body gets 199 - 11 characters, the newline included. */
static void
emit_producer(line_fn fn)
{
    if (fn == (line_fn)0)
        return;
    if (fn(T.buf, LKL_TRAIL_LINE - 11u) > 0)
        lkl_printf("ps5: trail %s\n", T.buf);
}

/* ---- the sample ------------------------------------------------------------------------------------------------------------------------------------------------------------------ */

static void
sample_format(lkl_u32 seq, lkl_u64 now, lkl_u64 ovd_ms, const struct lkl_host_wd_stats *wd, lkl_u64 loss)
{
    struct lkl_host_log_counts lc;
    struct lkl_host_stats hs;
    lkl_u64 set, cb, run;
    lkl_u32 slot = seq % LKL_TRAIL_RING;

    lkl_host_log_counts(&lc);
    lkl_host_stats(&hs);
    lkl_host_timer_counts(&set, &cb, &run);
    T.ring_seq[slot] = seq;
    host_snprintf(T.a[slot], SAMPLE_CAP,
        "seq=%u up_ms=%llu dt_ms=%llu ovd_ms=%llu deep=%u/%x lg=%llu/%llu/%llu/%lluK lost=%lluK trunc=%llu wd=%llu/%llu/%llu slp=%llu",
        seq, LU((now - T.start_ns) / NS_PER_MS), LU(T.last_ns != 0 && now > T.last_ns ? (now - T.last_ns) / NS_PER_MS : 0), LU(ovd_ms),
        (unsigned)(lkl_trail_deep_req >> 32), (unsigned)(lkl_trail_deep_req & 0xffffffffu), LU(lc.entries), LU(lc.writes), LU(lc.printfs), LU(lc.bytes >> 10),
        LU(lc.lost_bytes >> 10), LU(lc.trunc), LU(wd->scans), LU(wd->events), LU(loss), LU(wd->oldest_age_ns / NS_PER_MS));
    host_snprintf(T.b[slot], SAMPLE_CAP,
        "kth=%u co=%u park=%u wt=%u obj=%u stk=%u wired_mb=%llu tm=%llu/%llu/%llu irqp=%llu",
        hs.nkthread, hs.ncallout, hs.nparked, hs.nwaiters, hs.nobject, hs.ntask_stack, LU(hs.ram_wired_bytes >> 20), LU(set), LU(cb), LU(run), LU(lkl_host_irq_pending()));
}


/* Called with the alarm mask of this sample: starts a dump unless one is running or the limits forbid it. */
static void
deep_begin(lkl_u64 now, lkl_u32 mask, lkl_u32 seq)
{
    lkl_u32 ok = 0, c, avail;

    if (mask == 0 || T.d_active)
        return;
    if (T.deep_total != 0 && now - T.last_deep_ns < DEEP_GAP_NS)
        return;
    for (c = 0; c < CLASSES; c++)
        if ((mask & (1u << c)) && T.class_n[c] < DEEP_PER_CLASS)
            ok |= 1u << c;
    if (ok == 0)
        return;
    for (c = 0; c < CLASSES; c++)
        if (ok & (1u << c))
            T.class_n[c]++;
    T.deep_total++;
    T.last_deep_ns = now;
    T.deep_id++;
    T.d_active = 1;
    T.d_phase = T.d_idx = T.d_lines = 0;
    T.d_mask = ok;
    avail = seq < LKL_TRAIL_RING ? seq : LKL_TRAIL_RING;            /* samples 1..seq exist; the ring keeps the last LKL_TRAIL_RING */
    T.d_count = (avail - 1u) / DEEP_THIN + 1u;                      /* thinned: seq, seq-4, ... printed oldest first */
    if (T.d_count > DEEP_SAMPLES)
        T.d_count = DEEP_SAMPLES;
    T.d_first = seq - DEEP_THIN * (T.d_count - 1u);
    lkl_trail_deep_req = (lkl_u64)T.deep_id << 32 | ok;
}

/* The next line of the dump into buf: 1 = a line, 0 = nothing at this step (advance), -1 = the dump is complete. */
static int
deep_next(char *buf, unsigned long cap)
{
    const struct lkl_host_wd_stats *w = T.wd;
    unsigned ncpu = trail_ncpus();
    int r;

    switch (T.d_phase) {
    case 0:                                                     /* begin */
        r = host_snprintf(buf, cap, "begin reason=%x up_ms=%llu samples=%u lines_max=%u", T.d_mask, LU((T.last_ns - T.start_ns) / NS_PER_MS), T.d_count, LKL_TRAIL_DEEP_LINES);
        T.d_phase = 1;
        T.d_idx = 0;
        return r > 0;
    case 1: {                                                   /* the thinned samples, a then b, oldest first */
        lkl_u32 k = T.d_idx / 2, seq, slot;

        if (k >= T.d_count) {
            T.d_phase = 2;
            T.d_idx = 0;
            return 0;
        }
        seq = T.d_first + k * DEEP_THIN;
        slot = seq % LKL_TRAIL_RING;
        T.d_idx++;
        if (T.ring_seq[slot] != seq)
            return 0;                                           /* overwritten (cannot happen within one dump) */
        r = host_snprintf(buf, cap, "%s: %s", (T.d_idx & 1) ? "a" : "b", (T.d_idx & 1) ? T.a[slot] : T.b[slot]);
        return r > 0;
    }
    case 2:                                                     /* the watchdog inventory (W1) */
        T.d_idx++;
        if (T.d_idx == 1) {
            r = host_snprintf(buf, cap, "wd scans=%llu passes=%llu armed=%u max_age_ms=%llu ev=%llu deferred=%llu word=%llu timer=%llu mutex=%llu owed=%llu granted=%llu",
                              LU(w->scans), LU(w->passes), w->armed_now, LU(w->max_age_ns / NS_PER_MS), LU(w->events), LU(w->deferred), LU(w->word_lost), LU(w->timer_late),
                              LU(w->mutex_lost), LU(w->sem_owed), LU(w->sem_granted));
            return r > 0;
        }
        if (T.d_idx == 2) {
            r = host_snprintf(buf, cap, "wd sleepers hist=%u/%u/%u/%u/%u oldest_ms=%llu tid=%u kind=%u obj=%llx name=%.15s ladder_ev=%llu", w->age_hist[0], w->age_hist[1], w->age_hist[2],
                              w->age_hist[3], w->age_hist[4], LU(w->oldest_age_ns / NS_PER_MS), w->oldest_tid, w->oldest_kind, LU(w->oldest_obj), w->oldest_name, LU(w->sleeper_events));
            return r > 0;
        }
        T.d_phase = 3;
        T.d_idx = 0;
        return 0;
    case 3:                                                     /* the virtqueue scan (V1): its own summary line, untagged */
        if (dev_virtio_vq_watch != 0)
            dev_virtio_vq_watch(1);
        T.d_phase = 4;
        T.d_idx = 0;
        return 0;
    case 4: {                                                   /* the lease of every cpu */
        unsigned cpu = T.d_idx++;

        if (cpu >= ncpu || !lease_running()) {
            T.d_phase = 5;
            T.d_idx = 0;
            return 0;
        }
        if (lkl_cpu_lease_peek_cpu((int)cpu, &T.pk) != 0)
            r = host_snprintf(buf, cap, "lease cpu=%u peek_fail", cpu);
        else
            r = host_snprintf(buf, cap, "lease cpu=%u owner=%llx st=%d held_ms=%llu pid=%d handoffs=%llu sleepers=%llu irq_pend_ms=%llu irq_ev=%llx carrier=%llx hostop=%llu/%llu",
                              cpu, LU(T.pk.owner), T.pk.owner != 0 ? lkl_host_thread_runstate((void *)(unsigned long)T.pk.owner) : -1, LU(T.pk.held_ms), (int)T.pk.cur_pid,
                              LU(T.pk.handoffs), LU(T.pk.sleepers), LU(T.pk.irq_pend_ms), LU(T.pk.irq_events), LU(T.pk.irq_carrier), LU(T.pk.hostop_ph), LU(T.pk.hostop_ms));
        return r > 0;
    }
    case 5: {                                                   /* host, proc, win, kfds, gpu, bridge, kq, the host pool record */
        static const unsigned order[] = { 0, 1, 4, 6, 7, 3, 5, 8, 9, 10 };
        line_fn fn;

        if (T.d_idx >= sizeof(order) / sizeof(order[0])) {
            T.d_phase = 6;
            return 0;
        }
        fn = slow_fn(order[T.d_idx++]);
        if (fn == (line_fn)0)
            return 0;
        r = fn(buf, cap);
        return r > 0;
    }
    default:
        return -1;
    }
}

/* Up to DEEP_PER_TICK lines of the dump per call; `end` closes it. */
static void
deep_pump(void)
{
    unsigned budget = DEEP_PER_TICK;

    while (T.d_active && budget != 0) {
        unsigned long cap = LKL_TRAIL_LINE - (16u + digits(T.deep_id) + 1u);
        int rc;

        if (T.d_lines + 1u >= LKL_TRAIL_DEEP_LINES)
            T.d_phase = 6;                                      /* the line cap: finish with the end line */
        rc = deep_next(T.buf, cap);
        if (rc < 0) {
            lkl_printf("ps5: trail deep=%u end lines=%u\n", T.deep_id, T.d_lines + 1u);
            T.d_active = 0;
            return;
        }
        if (rc == 0)
            continue;
        lkl_printf("ps5: trail deep=%u %s\n", T.deep_id, T.buf);
        T.d_lines++;
        budget--;
    }
}

void
lkl_trail_reset(void)
{
    unsigned i;

    T.start_ns = T.last_ns = T.next_ns = T.last_deep_ns = 0;
    T.seq = T.ext_req = T.loss_valid = T.deep_id = T.deep_total = 0;
    T.prev_loss = 0;
    for (i = 0; i < CLASSES; i++)
        T.class_n[i] = 0;
    for (i = 0; i < LKL_TRAIL_RING; i++)
        T.ring_seq[i] = 0;
    T.d_active = 0;
    T.wd = (const struct lkl_host_wd_stats *)0;
    lkl_trail_deep_req = 0;
}

void
lkl_trail_deep_request(void)
{
    __atomic_store_n(&T.ext_req, 1, __ATOMIC_RELAXED);
}

void
lkl_trail_tick(lkl_u64 now_ns, const struct lkl_host_wd_stats *wd)
{
    lkl_u64 due, ovd_ms = 0, loss, lease_worst = 0;
    lkl_u32 alarm = 0, seq;
    int any;

    T.wd = wd;
    if (T.start_ns == 0) {
        T.start_ns = now_ns;
        T.next_ns = now_ns;
    }
    deep_pump();
    if (now_ns < T.next_ns)
        return;
    T.next_ns += SAMPLE_NS;
    if (T.next_ns <= now_ns)
        T.next_ns = now_ns + SAMPLE_NS;                         /* the thread was starved for more than a second: no catch-up burst */
    seq = ++T.seq;

    due = host_stats_due_ns();
    if (due != 0 && now_ns > due)
        ovd_ms = (now_ns - due) / NS_PER_MS;
    loss = wd->word_lost + wd->timer_late + wd->mutex_lost + wd->sem_owed + wd->sem_granted;
    sample_format(seq, now_ns, ovd_ms, wd, loss);
    lkl_printf("ps5: trail a: %s\n", T.a[seq % LKL_TRAIL_RING]);
    lkl_printf("ps5: trail b: %s\n", T.b[seq % LKL_TRAIL_RING]);
    T.last_ns = now_ns;

    if (lease_running()) {
        lease_worst = lease_line(T.buf, LKL_TRAIL_LINE - 14u, &any);
        if (any)
            lkl_printf("ps5: trail c: %s\n", T.buf);
    }
    if (lkl_target_trail_line != 0 && lkl_target_trail_line(T.buf, LKL_TRAIL_LINE - 14u) > 0)
        lkl_printf("ps5: trail t: %s\n", T.buf);
    if ((seq % SLOW_PERIOD) < 11u)
        emit_producer(slow_fn(seq % SLOW_PERIOD));

    if (ovd_ms >= ALARM_OVD_MS)
        alarm |= LKL_TRAIL_R_OVD;
    if (T.loss_valid && loss > T.prev_loss)
        alarm |= LKL_TRAIL_R_WD;
    T.prev_loss = loss;
    T.loss_valid = 1;
    if (lease_worst >= ALARM_LEASE_MS)
        alarm |= LKL_TRAIL_R_LEASE;
    if (wd->oldest_age_ns >= ALARM_SLEEP_NS)
        alarm |= LKL_TRAIL_R_SLEEP;
    if (__atomic_exchange_n(&T.ext_req, 0, __ATOMIC_RELAXED))
        alarm |= LKL_TRAIL_R_EXT;
    deep_begin(now_ns, alarm, seq);
}
