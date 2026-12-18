/*
 * Host test of the wake watchdog thread (core/entry/wakewd.c): start/stop lifecycle, TSC calibration, the per-tick budget it hands to lkl_host_wake_watch(), the exact
 * `ps5: wakewd` line format and its length bound (a ring record is < 199 characters), the PF record and the ten-second heartbeat.  The scan itself is core/host/host_wait.c
 * (tests/core_host_ops_host.c test_wake_watch); here it is a mock that feeds hand-made events and counters.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/entry/wakewd.c"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

struct lkl_host_operations lkl_core_host_ops;

static char ring[1 << 16];
static int longest, nrec;
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    char rec[2048];
    size_t l;

    va_start(ap, fmt);
    vsnprintf(rec, sizeof(rec), fmt, ap);
    va_end(ap);
    l = strlen(rec);
    nrec++;
    if ((int)l - 1 > longest)
        longest = (int)l - 1;
    if (strlen(ring) + l < sizeof(ring))
        strcat(ring, rec);
    return 0;
}

/* the scan mock */
static int scans;
static struct lkl_host_wd_scan last_scan;
static int emit_n, emit_kind;
static struct lkl_host_wd_stats fake_stats;
static struct lkl_host_wd_event fake_event;
void lkl_host_wake_watch(const struct lkl_host_wd_scan *scan, struct lkl_host_wd_stats *stats)
{
    int i;

    scans++;
    last_scan = *scan;
    *stats = fake_stats;
    for (i = 0; i < emit_n; i++) {
        struct lkl_host_wd_event e = fake_event;

        e.kind = (lkl_u32)emit_kind;
        scan->emit(&e, scan->arg);
    }
}
static struct k_wt_snap fake_snap[4];
static int snap_calls;
static lkl_u32 snap_starts[8];
static lkl_u64 snap_min;
int lkl_wait_track_snapshot(struct k_wt_snap *out, lkl_u64 min_age_tsc, lkl_u32 start)
{
    snap_starts[snap_calls < 8 ? snap_calls : 7] = start;
    snap_min = min_age_tsc;
    *out = fake_snap[snap_calls < 4 ? snap_calls : 3];
    snap_calls++;
    return 0;
}
static int runstate = 3;
int lkl_host_thread_runstate(void *td) { (void)td; return runstate; }
static int probe_gone;
int lkl_host_thread_probe(void *td, struct lkl_host_td_probe *o)
{
    if (probe_gone || td == NULL)
        return -1;
    memset(o, 0, sizeof(*o));
    o->state = 3; o->oncpu = 255; o->tid = (lkl_s32)(unsigned long)td; o->sel = 9; o->pri = 746; o->base = 746; o->cls = 2; o->user = 746;
    strcpy(o->name, "thr");
    return 0;
}
int lkl_host_wait_ms_teardown(lkl_u32 *word, lkl_u32 val, lkl_u32 ms) { (void)word; (void)val; (void)ms; return 2; }
static int woke;
void lkl_host_wake(const void *word) { (void)word; woke++; }
static int trail_resets, trail_ticks;                       /* the trail is tested by tests/core_trail_host.c */
void lkl_trail_reset(void) { trail_resets++; }
void lkl_trail_tick(lkl_u64 now_ns, const struct lkl_host_wd_stats *wd) { (void)now_ns; (void)wd; trail_ticks++; }
static int joins, join_rc;
int lkl_host_thread_join_bounded(lkl_thread_t tid, lkl_u32 ms) { (void)tid; (void)ms; joins++; return join_rc; }
static int creates, create_fail;
static void (*created_fn)(void *);
static lkl_thread_t mock_create(void (*f)(void *), void *arg)
{
    (void)arg;
    creates++;
    created_fn = f;
    return create_fail ? 0 : 9;
}
#if defined(LKL_PF) && LKL_PF
static int pf_on = 1, pf_recs;
static uint32_t pf_kind;
static uint64_t pf_a, pf_b, pf_c, pf_t0, pf_t1;
int lkl_pf_active(void) { return pf_on; }
uint64_t lkl_pf_now_ns(void) { return 5000000000ull; }
void lkl_pf_rec(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1, uint64_t a, uint64_t b, uint64_t c)
{
    (void)tid;
    pf_recs++;
    pf_kind = kind; pf_t0 = t0; pf_t1 = t1; pf_a = a; pf_b = b; pf_c = c;
}
#endif

static void reset_ring(void) { ring[0] = 0; longest = 0; nrec = 0; }

int main(void)
{
    lkl_u64 t = 1000000000ull, tsc = 1000;

    lkl_core_host_ops.thread_create = mock_create;

    /* lifecycle: start creates one thread, a second start is a no-op, stop joins, stop is idempotent, a failed join keeps the state for the retry */
    CHECK(lkl_core_wake_watch_start() == 0 && creates == 1 && ww.tid == 9 && created_fn == ww_thread);
    CHECK(trail_resets == 1 && trail_ticks == 0);              /* BOOT resets the trail; ticks come from the thread body */
    CHECK(lkl_core_wake_watch_start() == 0 && creates == 1);
    join_rc = 1;
    CHECK(lkl_core_wake_watch_stop() == LKL_EBUSY && ww.tid == 9 && ww.stop == 1 && woke == 1);
    join_rc = 0;
    CHECK(lkl_core_wake_watch_stop() == 0 && ww.tid == 0 && joins == 2);
    CHECK(lkl_core_wake_watch_stop() == 0 && joins == 2);
    create_fail = 1;
    CHECK(lkl_core_wake_watch_start() == LKL_ENOMEM && ww.tid == 0);
    create_fail = 0;
    CHECK(lkl_core_wake_watch_start() == 0 && ww.stop == 0 && ww.base_ns == 0 && ww.khz == 0);

    /* first tick: baseline only; second: calibrated, scan runs with the fixed budget */
    ww_tick(t, tsc);
    CHECK(scans == 0 && ww.base_ns == t);
    t += 250000000ull;
    tsc += 250000000ull * 3600000ull / 1000000ull / 1000ull * 1000ull;       /* 250 ms at 3.6 GHz */
    ww_tick(t, tsc);
    CHECK(scans == 1 && ww.khz == 3600000ull);
    CHECK(last_scan.tsc_khz == 3600000ull && last_scan.now_ns == t && last_scan.min_ms == 100 && last_scan.confirm == 2);
    CHECK(last_scan.max_records == 256 && last_scan.max_events == 16 && last_scan.emit != NULL);

    /* a clock that did not advance calibrates nothing: no scan with a zero frequency */
    ww.khz = 0;
    ww.base_ns = t;
    ww.base_tsc = tsc;
    t += 250000000ull;
    ww_tick(t, tsc);
    CHECK(scans == 1 && ww.khz == 0);
    ww.khz = 3600000ull;
    ww.base_ns = t;
    ww.base_tsc = tsc;

    /* every kind: one line each, in the documented format, within the ring record bound even with the largest values */
    memset(&fake_event, 0, sizeof(fake_event));
    fake_event.tid = 4000000000u;
    fake_event.td = (void *)0x7fffffffffffull;
    fake_event.obj = 0xffffffffffffffffull;
    fake_event.age_ns = 9999999999999ull * 1000000ull;
    fake_event.a = fake_event.b = 0xffffffffffffffffull;
    fake_event.sig_age_ns = 8888888888888ull * 1000000ull;
    fake_event.sig_td = (void *)0x7fffffffffffull;
    fake_event.sig_n = 4000000000u;
    fake_event.sig_same_chan = 1;
    fake_event.level = 14;
    fake_event.confirms = 4000000000u;
    memcpy(fake_event.name, "abcdefghijklmno", 16);
    for (emit_kind = 1; emit_kind <= 5; emit_kind++) {
        reset_ring();
        emit_n = 1;
        t += 250000000ull;
        tsc += 250000000ull * 36ull / 10ull;
        ww_tick(t, tsc);
        CHECK(nrec == (LKL_TARGET_TD_SCHED_PROBE ? 3 : 1) && longest < 199);       /* every lost-wake finding adds the recipient's and the waker's scheduler lines */
        CHECK(strstr(ring, "ps5: wakewd ") == ring);
        CHECK(strstr(ring, ww_kind[emit_kind]) == ring + strlen("ps5: wakewd "));
        CHECK(strstr(ring, " l=14 tid=4000000000 abcdefghijklmno obj=ffffffffffffffff ") != NULL);
        CHECK(strstr(ring, " sg=8888888888888/4000000000/7fffffffffff rs=") != NULL);
    }
    CHECK(strstr(ring, " rs=3\n") != NULL);                               /* the host thread state is looked up for every finding kind */
#if LKL_TARGET_TD_SCHED_PROBE
    CHECK(strstr(ring, "ps5: wakewd-sched tid=4000000000 recip=7fffffffffff st=3 oncpu=255 sel=9 pri=746 base=746 cls=2 user=746 htid=") != NULL);
    CHECK(strstr(ring, "ps5: wakewd-sched tid=4000000000 waker=7fffffffffff st=3 oncpu=255 sel=9 pri=746 base=746 cls=2 user=746 htid=") != NULL);
    reset_ring();
    emit_kind = LKL_HOST_WD_SEM_GRANTED;
    probe_gone = 1;
    t += 250000000ull;
    tsc += 250000000ull * 36ull / 10ull;
    ww_tick(t, tsc);
    CHECK(strstr(ring, "ps5: wakewd-sched tid=4000000000 recip=7fffffffffff gone\n") != NULL);
    CHECK(strstr(ring, "ps5: wakewd-sched tid=4000000000 waker=7fffffffffff gone\n") != NULL);
    probe_gone = 0;
#endif
    reset_ring();
    emit_kind = LKL_HOST_WD_SLEEPER;
    t += 250000000ull;
    tsc += 250000000ull * 36ull / 10ull;
    ww_tick(t, tsc);
    CHECK(nrec == 1 && longest < 199 && strstr(ring, "ps5: wakewd sleeper l=14 tid=4000000000 abcdefghijklmno obj=ffffffffffffffff ") == ring);
    CHECK(strstr(ring, " rs=-1\n") != NULL);                              /* the all-sleepers ladder does not probe */
    reset_ring();
    emit_kind = LKL_HOST_WD_WORD_LOST;
    t += 250000000ull;
    tsc += 250000000ull * 36ull / 10ull;
    ww_tick(t, tsc);
    CHECK(strstr(ring, " rs=3\n") != NULL);                               /* WORD_LOST: the woken-but-not-run sleeper's host state is named as well */

#if defined(LKL_PF) && LKL_PF
    CHECK(pf_recs >= 6 && pf_kind == 0x216 && (pf_a >> 32) == 1 && (pf_a & 0xffffffffu) == 14 && pf_b == 0xffffffffffffffffull && pf_t1 == 5000000000ull);
    pf_on = 0;
    {
        int before = pf_recs;

        t += 250000000ull;
        tsc += 250000000ull * 36ull / 10ull;
        ww_tick(t, tsc);
        CHECK(pf_recs == before);                                        /* PF off: the text line is still the lossless channel */
    }
#endif

    /* runnable waits: ladder per wait (pid + queued stamp), no repeat of a reported step, a rotating cursor when more than one snapshot of entries is overdue */
    {
        const lkl_u64 khz = 3600000ull;
        int k;

        ww.khz = khz;
        memset(fake_snap, 0, sizeof(fake_snap));
        fake_snap[0].count = 2;
        fake_snap[0].tracked = 7;
        fake_snap[0].over = 2;
        fake_snap[0].dropped = 3;
        fake_snap[0].max_age_tsc = 2000ull * khz;
        fake_snap[0].now_tsc = 1000000000000ull;
        fake_snap[0].e[0] = (struct k_wt_entry){ .pid = 100, .tgid = 90, .cpu = 1, .age_tsc = 150ull * khz };
        memcpy(fake_snap[0].e[0].comm, "kwin_wayland", 13);
        fake_snap[0].e[1] = (struct k_wt_entry){ .pid = 101, .tgid = 90, .cpu = 2, .age_tsc = 2000ull * khz };
        memcpy(fake_snap[0].e[1].comm, "QThread", 8);
        reset_ring();
        snap_calls = 0;
        ww_runq(0);
        CHECK(snap_calls == 1 && snap_starts[0] == 0 && snap_min == 100ull * khz);
        CHECK(nrec == 2 && longest < 199);
        CHECK(strstr(ring, "ps5: wakewd runq_wait l=0 tid=100 kwin_wayland cpu=1 age=150 tgid=90\n") != NULL);
        CHECK(strstr(ring, "ps5: wakewd runq_wait l=1 tid=101 QThread cpu=2 age=2000 tgid=90\n") != NULL);
        CHECK(ww.rq_tracked == 7 && ww.rq_over == 2 && ww.rq_dropped == 3 && ww.rq_max_age_ns == 2000000000ull && ww.rq_events == 2);
        reset_ring();
        snap_calls = 0;
        ww_runq(0);
        CHECK(nrec == 0);                                                 /* the same waits at the same steps: nothing again */
        fake_snap[0].now_tsc += 1100ull * khz;                           /* 1.1 s later, the same queued stamps */
        fake_snap[0].e[0].age_tsc += 1100ull * khz;
        fake_snap[0].e[1].age_tsc += 1100ull * khz;
        snap_calls = 0;
        ww_runq(0);
        CHECK(nrec == 1 && strstr(ring, "runq_wait l=1 tid=100 kwin_wayland cpu=1 age=1250 ") != NULL);   /* only the first wait reached its next step (1 s); the second is at 3.1 s: step 1 still */

        /* more overdue tasks than one snapshot carries: the cursor handed back by the kernel is passed to the next snapshot of the same second */
        memset(fake_snap, 0, sizeof(fake_snap));
        fake_snap[0].count = 16;
        fake_snap[0].over = 19;
        fake_snap[0].next = 37;
        fake_snap[0].now_tsc = 5000000000000ull;
        fake_snap[1].count = 3;
        fake_snap[1].over = 19;
        fake_snap[1].next = 0;
        fake_snap[1].now_tsc = 5000000000000ull;
        for (k = 0; k < 16; k++)
            fake_snap[0].e[k] = (struct k_wt_entry){ .pid = 500u + (lkl_u32)k, .age_tsc = 300ull * khz };
        for (k = 0; k < 3; k++)
            fake_snap[1].e[k] = (struct k_wt_entry){ .pid = 600u + (lkl_u32)k, .age_tsc = 300ull * khz };
        reset_ring();
        snap_calls = 0;
        ww.rq_cursor = 0;
        ww_runq(0);
        CHECK(snap_calls == 2 && snap_starts[0] == 0 && snap_starts[1] == 37 && ww.rq_cursor == 0);
        CHECK(nrec == 19 && strstr(ring, "tid=500 ") != NULL && strstr(ring, "tid=602 ") != NULL);
        ww.rq_cursor = 0;
        memset(fake_snap, 0, sizeof(fake_snap));
        snap_calls = 0;
    }
    /* heartbeat: every ten seconds, with the cumulative counters of the scan */
    emit_n = 0;
    reset_ring();
    memset(&fake_stats, 0, sizeof(fake_stats));
    fake_stats.scans = 77;
    fake_stats.passes = 3;
    fake_stats.armed_now = 12;
    fake_stats.max_age_ns = 31000000000ull;
    fake_stats.events = 5;
    fake_stats.deferred = 1;
    fake_stats.word_lost = 1; fake_stats.timer_late = 2; fake_stats.mutex_lost = 3; fake_stats.sem_owed = 4; fake_stats.sem_granted = 5;
    fake_stats.age_hist[0] = 4; fake_stats.age_hist[1] = 3; fake_stats.age_hist[2] = 2; fake_stats.age_hist[3] = 1; fake_stats.age_hist[4] = 6;
    fake_stats.oldest_age_ns = 123000000000ull; fake_stats.oldest_tid = 77; fake_stats.oldest_kind = 4; fake_stats.oldest_obj = 0xcafe;
    memcpy(fake_stats.oldest_name, "oldest_sleeper", 15);
    fake_stats.sleeper_events = 9;
    ww.beat_ns = t;
    t += 9000000000ull;
    tsc += 9000000000ull * 3600000ull / 1000000000ull * 1000ull;
    ww_tick(t, tsc);
    CHECK(nrec == 0);
    t += 1500000000ull;
    tsc += 1500000000ull * 3600000ull / 1000000000ull * 1000ull;
    ww_tick(t, tsc);
    CHECK(nrec == 3 && longest < 199);
    CHECK(strstr(ring, "ps5: wakewd ok scans=77 passes=3 armed=12 max_age_ms=31000 ev=5 deferred=1 word=1 timer=2 mutex=3 owed=4 granted=5\n") != NULL);
    CHECK(strstr(ring, "ps5: wakewd sleepers hist=4/3/2/1/6 oldest_ms=123000 tid=77 kind=4 obj=cafe name=oldest_sleeper ladder_ev=9\n") != NULL);
    CHECK(strstr(ring, "ps5: wakewd rq calls=") != NULL && strstr(ring, " over_seen=") != NULL);

    printf("core_wakewd_host: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
