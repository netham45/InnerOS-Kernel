/*
 * host_timer.c - irq sources, the lkl-irq kthread, and lkl_host_operations
 * timer_* / time.
 *
 * Host callbacks must never take the CPU lease. These sources raise a
 * pending bit for lkl-irq. Don't run a timer callout in hardware interrupt
 * context: posting the host wait channel takes an MTX_DEF wait-bucket lock.
 *
 * Timer semantics follow posix-host.c's FreeBSD timer: one-shot, ns == 0
 * disarms, re-arming supersedes the previous deadline.  A callout instance
 * that was already running when a timer is re-armed or cancelled can still
 * raise one stale event; the Linux clock event handler tolerates that (the
 * user-space host has the same window). timer_free() drains the callout but
 * never waits for lkl-irq, which may be blocked on the caller's lease:
 * the last reference releases the timer.
 */
#include "host_internal.h"
#include "host_ops_decl.h"
#include "host_life.h"
#include "lkl_mw.h"
#include "lkl_ft.h"
#include "lkl_pf.h"
enum {
#define PF_KIND(name, id, desc) PF_##name = id,
#include "lkl_pf_kinds_net.h"
#undef PF_KIND
};

#define IRQ_STOP_BIT (1ull << 63)
#define IRQ_NSLOTS   63u
#define IRQ_PUMPS_MAX 64u

struct irq_slot {
    u32 inuse;                  /* 0 free, 1 allocated */
    u32 refs;                   /* owner ref + dispatch refs */
    u32 live;
    u32 pump;                 /* source owner: one pending bit in this pump */
    void (*fn)(void *);
    void *arg;
    void (*release)(void *);
};

static struct irq_slot irq_slots[IRQ_NSLOTS];
static u64 irq_pending[IRQ_PUMPS_MAX];
static u32 irq_pumps = 1;
static u32 g_ncallout;
static u64 irq_stamp[IRQ_NSLOTS];       /* time of the raise that set the source's pending bit */

/* The age of the oldest raise the lkl-irq thread has not taken yet, 0 when none is pending.  A lock-free diagnostic for the periodic dump: the thread sleeps untimed, so a lost wake
 * shows only as a pending bit that stays old. */
lkl_u64
lkl_host_irq_oldest_pending_ns(void)
{
    u64 w = 0, now, oldest = 0;
    for (u32 pump = 0; pump < H_LOAD(&irq_pumps); pump++)
        w |= H_LOAD(&irq_pending[pump]) & ~IRQ_STOP_BIT;

    if (!LKL_TARGET_PROF_MW || w == 0 || host_cold())
        return 0;
    now = host_op_time();
    while (w != 0) {
        u64 t = H_LOAD(&irq_stamp[__builtin_ctzll(w)]);

        w &= w - 1;
        if (t != 0 && now > t && now - t > oldest)
            oldest = now - t;
    }
    return oldest;
}

lkl_u64
lkl_mw_now(void)
{
    return (!LKL_TARGET_PROF_MW || host_cold()) ? 0 : host_op_time();
}

u32
host_ncallout(void)
{
    return H_LOAD(&g_ncallout);
}

u64
lkl_host_irq_pending(void)
{
    u64 pending = 0;

    for (u32 pump = 0; pump < H_LOAD(&irq_pumps); pump++)
        pending |= H_LOAD(&irq_pending[pump]) & ~IRQ_STOP_BIT;
    return pending;
}

int
lkl_host_irq_src_alloc(void (*fn)(void *), void *arg, void (*release)(void *))
{
    u32 i, zero;

    if (host_cold())
        return -LKL_ENOMEM;             /* no host layer: no lkl-irq thread to run it, and host_irq_init would drop the slot */

    for (i = 0; i < IRQ_NSLOTS; i++) {
        struct irq_slot *s = &irq_slots[i];

        zero = 0;
        if (!h_cas32(&s->inuse, &zero, 1))
            continue;
        s->fn = fn;
        s->arg = arg;
        s->release = release;
        /* Pump 0 is reserved for block and the last pump for network.
         * Unclassified devices (including GPU) use the remaining pumps. */
        u32 pumps = H_LOAD(&irq_pumps);
        s->pump = pumps > 2 ? 1 + i % (pumps - 2) : pumps - 1;
        H_STORE(&s->live, 1);
        H_STORE(&s->refs, 1);
        return (int)i;
    }
    return -LKL_ENOMEM;
}
void
lkl_host_irq_src_set_class(int src, int source_class)
{
    struct irq_slot *s;
    u32 pumps;

    if (src < 0 || (u32)src >= IRQ_NSLOTS)
        return;
    s = &irq_slots[src];
    pumps = H_LOAD(&irq_pumps);
    if (source_class == LKL_IRQ_SRC_BLOCK)
        s->pump = 0;
    else if (source_class == LKL_IRQ_SRC_NETWORK)
        s->pump = pumps - 1;
}

u32
lkl_host_irq_pump_count(void)
{
    return H_LOAD(&irq_pumps);
}

int
lkl_host_irq_configure(u32 ncpus)
{
    u32 i;

    if (ncpus == 0 || ncpus > IRQ_PUMPS_MAX)
        return LKL_EINVAL;
    for (i = H_LOAD(&irq_pumps); i < ncpus; i++) {
        if (!host_thread_create_named(host_irq_main, (void *)(unsigned long)i,
                                      "lkl-irq"))
            return LKL_ENOMEM;
        H_STORE(&irq_pumps, i + 1);
    }
    return 0;
}


static int
slot_get(struct irq_slot *s)
{
    u32 n = H_LOAD(&s->refs);

    while (n != 0)
        if (h_cas32(&s->refs, &n, n + 1))
            return 1;
    return 0;
}

static void
slot_put(struct irq_slot *s)
{
    void (*rel)(void *);
    void *arg;

    if (H_SUB(&s->refs, 1) != 1)
        return;
    rel = s->release;
    arg = s->arg;
    s->fn = NULL;
    s->arg = NULL;
    s->release = NULL;
    H_STORE(&s->inuse, 0);
    if (rel != NULL)
        rel(arg);
}

static void
irq_dispatch_one(void *p)
{
    struct irq_slot *s = p;

    if (H_LOAD(&s->live))
        s->fn(s->arg);
}

void
lkl_host_irq_src_free(int src)
{
    struct irq_slot *s;

    if (src < 0 || (u32)src >= IRQ_NSLOTS)
        return;
    s = &irq_slots[src];
    H_STORE(&s->live, 0);
    H_AND(&irq_pending[s->pump], ~(1ull << src));
    slot_put(s);
}

void
lkl_host_irq_raise(int src)
{
    if ((LKL_TARGET_PROF_MW || lkl_pf_active()) && src >= 0 &&
        (u32)src < IRQ_NSLOTS && !host_cold() &&
        !(H_LOAD(&irq_pending[irq_slots[src].pump]) & (1ull << src)))
        H_STORE(&irq_stamp[src], host_op_time());
    H_OR(&irq_pending[irq_slots[src].pump], 1ull << src);
    host_wake_all(&irq_pending[irq_slots[src].pump]);
}

/* One source's dispatch, in an entry frame of its own; the caller's reference goes with it. */
static void
irq_dispatch(struct irq_slot *s)
{
    struct lkl_host_entry e;
    lkl_u64 ft0 = lkl_ft_tsc();

    (void)lkl_host_entry_run(&e, irq_dispatch_one, s);
    LKL_FT_END("irq.dispatch", ft0);     /* function timers: entry frame included (irq.<src> sites carry the per-source split) */
    slot_put(s);
}

void
lkl_host_irq_run(int src)
{
    if (src >= 0 && (u32)src < IRQ_NSLOTS && slot_get(&irq_slots[src]))
        irq_dispatch(&irq_slots[src]);
}

void
host_irq_stop(void)
{
    for (u32 pump = 0; pump < H_LOAD(&irq_pumps); pump++) {
        H_OR(&irq_pending[pump], IRQ_STOP_BIT);
        host_wake_all(&irq_pending[pump]);
    }
}

int
host_irq_init(void)
{
    u32 i;

    for (i = 0; i < IRQ_NSLOTS; i++)
        irq_slots[i].inuse = 0;
    for (i = 0; i < IRQ_PUMPS_MAX; i++)
        H_STORE(&irq_pending[i], 0);
    H_STORE(&irq_pumps, 1);
    H_STORE(&g_ncallout, 0);
    return 0;
}

void
host_irq_fini(void)
{
}

/* lkl-irq kthread body: also the anchor that keeps kproc "lkl" alive.  It
 * survives DEAD (a fn that dies unwinds only its own inner entry frame); once
 * DEAD it drops events and idles until the stop request of lkl_host_fini(). */
void
host_irq_main(void *unused)
{
    u32 pump = (u32)(unsigned long)unused;
    u64 *pending = &irq_pending[pump];

    host_op_thread_detach();            /* never lingers for a join: fini waits on the counter */
    for (;;) {
        lkl_pf_thread_cpu_tick(LKL_PF_NATIVE_IRQ_PUMP);
        u64 w = H_XCHG(pending, 0);
        int stop = (w & IRQ_STOP_BIT) != 0;

        w &= ~IRQ_STOP_BIT;
        if (host_is_dead())
            w = 0;
        if (w == 0 && !stop) {
            struct host_wb *b = host_wb_for(pending);
            struct host_rec *wr = host_rec_find(host_curthread());     /* registered for the wake watchdog only: `waiting` stays unset, DEAD must not wake this thread */

            /* not DEAD-aware on purpose: dead or alive, sleep until an event or stop */
            host_wb_enter(b, NULL, pending);
            if (H_LOAD(pending) == 0) {
                host_wd_arm(b, wr, HOST_WD_K_WORD64, pending, 0, 0);
                host_wb_sleep(b, pending);
                host_wd_disarm(b, wr);
            }
            host_wb_leave(b, NULL);
            continue;
        }
        if (LKL_TARGET_PROF_MW && w != 0) {                   /* the delay of each source's raise to its dispatch: the thread sleeps untimed, so this is the only place a lost or starved wake shows */
            u64 now = host_op_time(), bits = w;
            unsigned site = LKL_MW_SITE("host.irq_pump");

            while (bits != 0) {
                u64 t = H_LOAD(&irq_stamp[__builtin_ctzll(bits)]);

                bits &= bits - 1;
                if (t != 0 && now >= t)
                    lkl_mw_latency(site, now - t);
            }
        }
        while (w != 0) {
            unsigned int b = (unsigned int)__builtin_ctzll(w);
            struct irq_slot *s = &irq_slots[b];

            w &= w - 1;
            if (!slot_get(s))
                continue;
            if (lkl_pf_active()) {
                u64 raised = H_LOAD(&irq_stamp[b]), now = lkl_pf_now_ns();

                if (raised && now >= raised && lkl_pf_on(raised))
                    lkl_pf_rec(PF_IRQ_PUMP, lkl_pf_btid(), raised, now,
                               b, now - raised, pump);
            }
            irq_dispatch(s);
            if (host_is_dead())
                break;
        }
        if (stop)
            return;
    }
}

/* ---- timers ------------------------------------------------------------------ */

unsigned long long host_op_time(void);     /* below: monotonic ns */

struct host_timer {
    void (*fn)(void);
    u32 armed;                  /* a callout is outstanding */
    u32 fired;                  /* callout fired, fn not yet run */
    int src;
    int slot;                   /* index in timer_tab and the tm_due/tm_pending shadows */
};
static u64 g_tm_set, g_tm_cb, g_tm_run;    /* arms / callout deliveries / fn runs (diagnostic) */
static u64 g_tm_created, g_tm_destroyed, g_tm_failed;      /* HL1 (host_life.h): timers allocated / freed / refused (no irq source or registry slot) */

void
lkl_host_timer_counts(lkl_u64 *set, lkl_u64 *callout, lkl_u64 *run)
{
    *set = H_LOAD(&g_tm_set);
    *callout = H_LOAD(&g_tm_cb);
    *run = H_LOAD(&g_tm_run);
}
/* Stall-diagnosis shadows, indexed by registry slot and updated by the timer's own paths.  host_timers_dump() reads ONLY these, never a
 * struct host_timer: the dump runs without the lease or any lock, and a timer can be freed (host_op_timer_free) while it runs. */
static u64 tm_due[32];                      /* host_op_time() the armed callout is due at; 0 = not armed */
static u32 tm_pending[32];                  /* callout fired, clockevent handler not yet run */
#define TIMER_HDR ((sizeof(struct host_timer) + 15ul) & ~15ul)
#define TIMER_CO(t) ((void *)((char *)(t) + TIMER_HDR))

#define NSEC_PER_SEC 1000000000ull
_Static_assert(HOST_MAX_TIMERS == 32u, "tm_due/tm_pending are sized 32");
#define HOST_MAX_DELTA_NS 2000000000000000000ull       /* ~63 years: sec stays below 2^31, so sec << 32 is a positive sbintime */

/* Registry so fini can cancel+free timers LKL never got to free (DEAD, HALT). */
static struct host_timer *timer_tab[HOST_MAX_TIMERS];

static void
timer_callout_cb(void *arg)                  /* callout softclock context */
{
    struct host_timer *t = arg;
    u32 one = 1;
    /* This is FreeBSD's shared softclock thread, not an LKL-owned worker.
     * Its per-thread CPU sample can include unrelated native callouts. */
    lkl_pf_thread_cpu_tick(LKL_PF_NATIVE_TIMER_SOFTCLOCK);

    H_ADD(&g_tm_cb, 1);
    /* `armed` only keeps the outstanding-callout count honest; it must NOT gate the delivery.  set_oneshot can re-arm while this callout
     * is already running: its own armed 0->1 CAS then lost to us, we clear `armed` here, and the NEW callout would find armed == 0 and
     * (as it used to) drop its event: Linux believes the clockevent programmed and no hrtimer ever fires again.  The callout that runs is
     * the one Linux programmed: always deliver (a stale or early event is harmless, a missing one is fatal). */
    if (h_cas32(&t->armed, &one, 0))
        H_SUB(&g_ncallout, 1);
    H_STORE(&t->fired, 1);
    H_STORE(&tm_pending[t->slot], 1);
    H_STORE(&tm_due[t->slot], 0);
    lkl_host_irq_raise(t->src);
}

static void
timer_irq_cb(void *arg)                      /* lkl-irq kthread: may take the lease */
{
    struct host_timer *t = arg;

    H_STORE(&tm_pending[t->slot], 0);
    if (H_XCHG(&t->fired, 0)) {
        H_ADD(&g_tm_run, 1);
        lkl_u64 ft0 = lkl_ft_tsc();

        t->fn();
        LKL_FT_END("irq.timer", ft0);
    }
}

static void
timer_release(void *arg)
{
    host_kfree(arg);
}

void *
host_op_timer_alloc(void (*fn)(void))
{
    struct host_timer *t;
    u32 i;

    t = host_kmalloc(TIMER_HDR + host_kabi->sizeof_callout, 1);
    if (t == NULL)
        return NULL;
    t->fn = fn;
    HK(callout_init)(TIMER_CO(t), 1);
    t->src = lkl_host_irq_src_alloc(timer_irq_cb, t, timer_release);
    if (t->src < 0) {
        H_ADD(&g_tm_failed, 1);
        host_kfree(t);
        return NULL;
    }
    for (i = 0; i < HOST_MAX_TIMERS; i++) {
        struct host_timer *none = NULL;

        t->slot = (int)i;
        if (__atomic_compare_exchange_n(&timer_tab[i], &none, t, 0, __ATOMIC_SEQ_CST,
                                        __ATOMIC_SEQ_CST)) {
            H_ADD(&g_tm_created, 1);
            return t;
        }
    }
    H_ADD(&g_tm_failed, 1);
    lkl_host_irq_src_free(t->src);          /* registry full: release frees t */
    return NULL;
}

static void
timer_cancel(struct host_timer *t)
{
    u32 one = 1;

    if (h_cas32(&t->armed, &one, 0)) {
        H_SUB(&g_ncallout, 1);
        (void)HK(callout_stop_safe)(TIMER_CO(t), 0, NULL);
    }
    H_STORE(&t->fired, 0);
    H_STORE(&tm_pending[t->slot], 0);
    H_STORE(&tm_due[t->slot], 0);
}

void
host_timer_life(lkl_u64 *created, lkl_u64 *destroyed, lkl_u64 *failed)
{
    *destroyed = H_LOAD(&g_tm_destroyed);
    *created = H_LOAD(&g_tm_created);
    *failed = H_LOAD(&g_tm_failed);
}

/* The guest's tick programming is the periodic path: at most one caller per LKL_TARGET_STATS_PERIOD_NS emits the target's counters-only ring line (never from a fault path; a tickless idle guest emits nothing). */
static u64 stats_due;

/* The trail (core/entry/trail.c): the 15 s stats line stops with a frozen or tickless guest, so the time it is overdue is the freeze detector.
 * 0 = the line was never due yet (no guest tick so far) or the period is off. */
lkl_u64
host_stats_due_ns(void)
{
    return LKL_TARGET_STATS_PERIOD_NS != 0 ? H_LOAD(&stats_due) : 0;
}

extern void ps5_panicdiag_poll(void) __attribute__((weak));   /* core/target/ps5_diag: TEMPORARY 10.60 panic diagnostic (absent elsewhere); one load per call until panicstr is set */
extern void ps5_gpuhang_poll(void) __attribute__((weak));     /* core/target/ps5_diag: 10.60 GPU hang capture (absent elsewhere); one load and a clock read per call, samples every 250 ms */

static void
host_periodic_stats(u64 now)
{
    u64 due = H_LOAD(&stats_due);

    if (ps5_panicdiag_poll)
        ps5_panicdiag_poll();
    if (ps5_gpuhang_poll)
        ps5_gpuhang_poll();

    if (now >= due && __atomic_compare_exchange_n(&stats_due, &due, now + LKL_TARGET_STATS_PERIOD_NS, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) && LKL_PROFILING)
        lkl_target_stats_line();
}

int
host_op_timer_set_oneshot(void *timer, unsigned long delta)
{
    struct host_timer *t = timer;
    u64 sec, frac, sbt, now;
    u32 zero = 0;

    if (delta == 0) {
        timer_cancel(t);
        return 0;
    }
    if (delta > HOST_MAX_DELTA_NS)      /* (sec << 32) must fit: Linux's "no timer pending" delta is ~KTIME_MAX and used to wrap to a random deadline */
        delta = HOST_MAX_DELTA_NS;
    sec = delta / NSEC_PER_SEC;
    frac = delta % NSEC_PER_SEC;
    sbt = (sec << 32) + (frac << 32) / NSEC_PER_SEC;
    if (h_cas32(&t->armed, &zero, 1))
        H_ADD(&g_ncallout, 1);
    H_STORE(&t->fired, 0);
    H_STORE(&tm_pending[t->slot], 0);
    now = host_op_time();
    H_STORE(&tm_due[t->slot], now + delta);
    H_ADD(&g_tm_set, 1);
    if (LKL_TARGET_STATS_PERIOD_NS != 0)
        host_periodic_stats(now);
    if (LKL_TARGET_BOOT_LEDGER)
        lkl_target_boot_ledger(now);
    (void)HK(callout_reset_sbt_on)(TIMER_CO(t), (lki_sbt)sbt, 0, timer_callout_cb, t, -1, 0);
    return 0;
}

static void
timer_destroy(struct host_timer *t)
{
    timer_cancel(t);
    (void)HK(callout_stop_safe)(TIMER_CO(t), 1 /* CS_DRAIN */, NULL);
    H_ADD(&g_tm_destroyed, 1);
    lkl_host_irq_src_free(t->src);          /* host_kfree via release */
}

void
host_op_timer_free(void *timer)
{
    struct host_timer *t = timer;
    u32 i;

    for (i = 0; i < HOST_MAX_TIMERS; i++) {
        struct host_timer *me = t;

        if (__atomic_compare_exchange_n(&timer_tab[i], &me, NULL, 0, __ATOMIC_SEQ_CST,
                                        __ATOMIC_SEQ_CST))
            break;
    }
    timer_destroy(t);
}

void
host_timers_free_all(void)
{
    u32 i;

    for (i = 0; i < HOST_MAX_TIMERS; i++) {
        struct host_timer *t = H_XCHG(&timer_tab[i], (struct host_timer *)0);

        if (t != NULL)
            timer_destroy(t);
    }
}

/* One ring line of timer state for stall diagnosis (called from lkl_host_threads_dump, SNAPF_THREADS only).  due_ms is the nearest armed
 * callout's deadline minus now (negative: overdue, i.e. the callout should already have fired); sets/cb/run are the arm, callout-delivery
 * and clockevent-handler counts.  Reads only the static per-slot shadows (tm_due/tm_pending), never a struct host_timer: no lease or lock is
 * held here, and a timer may be freed concurrently.  The destroy that follows an unpublish can clear the shadow of a slot a new timer has just
 * taken: one dump line may then under-report that timer, nothing else. */
void
host_timers_dump(void)
{
    u64 now = host_op_time(), best = 0;
    long long due_ms = 0;
    u32 i, armed = 0, fired = 0;

    for (i = 0; i < HOST_MAX_TIMERS; i++) {
        u64 d = H_LOAD(&tm_due[i]);

        fired += H_LOAD(&tm_pending[i]) != 0;
        if (d == 0)
            continue;
        armed++;
        if (best == 0 || d < best)
            best = d;
    }
    if (best != 0)
        due_ms = best >= now ? (long long)((best - now) / 1000000ull) : -(long long)((now - best) / 1000000ull);
    host_log_printf("core: timers armed=%u fired_pending=%u due_ms=%lld sets=%llu cb=%llu run=%llu\n", armed, fired, due_ms,
                    (unsigned long long)H_LOAD(&g_tm_set), (unsigned long long)H_LOAD(&g_tm_cb),
                    (unsigned long long)H_LOAD(&g_tm_run));
}

/* ---- time -------------------------------------------------------------------- */

struct host_timespec {
    long long tv_sec;
    long long tv_nsec;
};

unsigned long long
host_op_time(void)
{
    struct host_timespec ts;

    HK(nanouptime)(&ts);
    return (unsigned long long)ts.tv_sec * NSEC_PER_SEC + (unsigned long long)ts.tv_nsec;
}

/* The host's wall clock: the guest's boot wall time (read_persistent_clock64).  The guest's own clock is monotonic from there.
 *
 * The PS5 kernel's CLOCK_REALTIME (nanotime) is NOT the real time on every console (the one this runs on is 48 min fast).  Sony's kern_clock_gettime (kernel_1060.bin 0x6d5e60)
 * takes clock ids 0..21: 0 and 9 call nanotime, 16..19 are Sony's CLOCK_EXT_NETWORK / DEBUG_NETWORK / AD_NETWORK / RAW_NETWORK, answered by 0x978f40(type, ts): a stored offset
 * from the RTC + nanouptime, error 5 while nothing has set it.  Id 19 reads the external network clock with no permission check.  The guest takes that clock when the kernel
 * answers it with a calendar date; any error (never set, stock FreeBSD where 19 is invalid) or a nonsense value falls back to nanotime. */
#define HOST_CLOCK_NETWORK 19
#define HOST_WALL_MIN_SEC 1577836800ll          /* 2020-01-01: a calendar date, not an uptime or a zeroed base */
#define HOST_WALL_SET_MIN_SEC 1704067200ll      /* 2024-01-01: an older guest clock is never written to the console */

extern int lkl_target_network_clock_set(const long long ts[2]) __attribute__((weak));

static int
host_net_clock(struct host_timespec *net)
{
    return HK(kern_clock_gettime) &&
           HK(kern_clock_gettime)(host_curthread(), HOST_CLOCK_NETWORK, net) == 0 &&
           net->tv_sec >= HOST_WALL_MIN_SEC && net->tv_nsec >= 0 && net->tv_nsec < (long long)NSEC_PER_SEC;
}

/* The guest's clock was synchronised or set: store it in the network clock, unless that already reads within a second of it.
 *
 * Only the network clock is written.  It is what Sony's own clock_settime(16) stores (a registry offset from the RTC and a copy in memory): nothing is stepped, so no
 * timer or sleeping thread notices, and the next boot reads it back.  The system clock (id 0) is not touched: Sony's settime path tells no sleeper about a step, and a
 * thread with an absolute CLOCK_REALTIME deadline would oversleep a step backwards by its whole size.  nanouptime, the core's and the guest's monotonic base, does not move. */
void
host_op_set_wall_time(unsigned long long ns)
{
    struct host_timespec net;
    long long ts[2] = { (long long)(ns / NSEC_PER_SEC), (long long)(ns % NSEC_PER_SEC) };

    if (!lkl_target_network_clock_set || ts[0] < HOST_WALL_SET_MIN_SEC)
        return;
    if (host_net_clock(&net)) {
        long long ahead = (net.tv_sec - ts[0]) * (long long)NSEC_PER_SEC + (net.tv_nsec - ts[1]);

        if (ahead > -(long long)NSEC_PER_SEC && ahead < (long long)NSEC_PER_SEC)
            return;
    }
    lkl_target_network_clock_set(ts);
}

unsigned long long
host_op_wall_time(void)
{
    struct host_timespec ts, net;
    static int logged;

    HK(nanotime)(&ts);
    if (host_net_clock(&net)) {
        if (!H_XCHG(&logged, 1))
            host_log_printf("core: wall clock net=%lld.%09lld nanotime=%lld.%09lld nanotime_ahead_ms=%lld (guest boots on net)\n",
                            net.tv_sec, net.tv_nsec, ts.tv_sec, ts.tv_nsec,
                            (ts.tv_sec - net.tv_sec) * 1000ll + (ts.tv_nsec - net.tv_nsec) / 1000000ll);
        ts = net;
    } else if (!H_XCHG(&logged, 1)) {
        host_log_printf("core: wall clock no net clock; guest boots on nanotime=%lld.%09lld\n", ts.tv_sec, ts.tv_nsec);
    }
    return (unsigned long long)ts.tv_sec * NSEC_PER_SEC + (unsigned long long)ts.tv_nsec;
}
