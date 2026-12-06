/*
 * lkl_mw.h - missed-wake accounting (docs/PS5_MISSED_WAKE.md).
 *
 * Every event / IPC wait of the core that is bounded by a timeout is a WAIT SITE.  A site that ends by TIMEOUT and then finds the work its wake should have
 * delivered is a MISSED WAKE.  Per site this file counts: the waits, the ones that ended by timeout, the missed wakes, and the time they cost.  The counters are
 * monotonic, lock-free atomics in one static table (host_mw.c); the hooks are O(1), never sleep, never allocate, never print and are safe in any thread context
 * (a DEAD-unwinding thread included).  ps5_mw_stats_line() (core/target/ps5/ps5_mw_stats.c) prints the sites that timed out from the periodic stats hook.
 *
 * Two detections, no timeout is ever shortened or removed:
 *   - in the host wait itself (lkl_mw_wait_ms*): the sleep ended because its timer expired and, re-tested under the wait bucket, the word HAD moved: the producer
 *     stored the new value but the wake did not reach the sleeper (no wake, the wrong channel).  Counted as a timeout and a missed wake, delay = the time waited.
 *   - at the site (lkl_mw_found): the wait timed out with the word never moved, and the waiter's next pass found producer-driven work pending (a queue entry, a
 *     ring byte, a flag): the producer published without moving/waking the word.  delay = the time the timed-out wait slept (an upper bound: producers do not
 *     timestamp).  Time-driven work (a deadline reached, a periodic tick) is NOT producer-driven work and is never reported here.
 *
 * Contract (Ps5Core): lkl_mw_site / lkl_mw_wait_done / lkl_mw_missed / lkl_mw_snapshot.  Names are static strings (the table keeps the pointer).
 */
#ifndef LKL_MW_H
#define LKL_MW_H

#include "lkl_core_abi.h"
#include "lkl_target.h"

#define LKL_MW_SITES 64u

struct lkl_mw_stat {
    lkl_u64 waits;              /* every timed wait that returned */
    lkl_u64 timeouts;           /* ... of which the timer expired (the missed ones included) */
    lkl_u64 missed;             /* timeouts after which work was found pending that a wake should have delivered */
    lkl_u64 wait_ns;            /* sum of the time the waits slept */
    lkl_u64 missed_ns;          /* sum of the delays the missed wakes cost */
    lkl_u64 missed_max_ns;      /* the largest single delay */
    lkl_u64 missed_sig;         /* waits a SIGNAL ended while their condition was already true (the wake that should have ended them never came) */
    lkl_u64 sig_ns;             /* sum of the time those waits had slept */
    lkl_u64 sig_max_ns;         /* the largest single one */
    lkl_u64 pending_since_ns;   /* lkl_mw_now() of the oldest event of this (latency) site still waiting for its service, 0 = none (lkl_mw_pend_set / lkl_mw_pend_clear) */
    const char *name;
};

/* A stable id < LKL_MW_SITES for `name`.  Idempotent by pointer or by string; lock-free (CAS on the static table).  The last id is the shared overflow bucket
 * ("mw.overflow"): it answers when the table is full or name is NULL. */
unsigned lkl_mw_site(const char *name);
/* EVERY timed wait return: waited_ns slept, timed_out = the timer expired. */
void lkl_mw_wait_done(unsigned site, lkl_u64 waited_ns, int timed_out);
/* After a timeout the waiter FOUND WORK PENDING that a wake should have delivered.  delay_ns = how long the work had been pending if the site knows, else the
 * time waited. */
void lkl_mw_missed(unsigned site, lkl_u64 delay_ns);
/* A wait ENDED BY A SIGNAL (EINTR / ERESTART / PCATCH return, a kill) while its condition was already true: the producer published but its wake never reached the sleeper,
 * the signal did.  Counted apart from the timeout case (missed_sig).  delay_ns = the time the wait had slept. */
void lkl_mw_missed_sig(unsigned site, lkl_u64 delay_ns);
/* A LATENCY site: no wait with a timeout exists, an event (an irq raise, a completion) waits for its service and the delay between the two is measured instead.
 * waits++ and wait_ns += delay_ns; timeouts++ when delay_ns >= LKL_MW_LATE_NS (late); missed++ (+ missed_ns, missed_max_ns) when delay_ns >= LKL_MW_LOST_NS (so late that
 * the wake that should have served it was lost or starved: another event served it). */
#define LKL_MW_LATE_NS 5000000ull               /* 5 ms */
#define LKL_MW_LOST_NS 100000000ull             /* 100 ms */
void lkl_mw_latency(unsigned site, lkl_u64 delay_ns);
/* A latency site's live view: an event is waiting for its service since since_ns (lkl_mw_now()); the first call wins (the oldest is kept) until lkl_mw_pend_clear().  The periodic line shows
 * a site whose pending event is older than LKL_MW_LOST_NS: the stall while it happens, before any service ends it. */
void lkl_mw_pend_set(unsigned site, lkl_u64 since_ns);
void lkl_mw_pend_clear(unsigned site);
/* Monotonic ns for latency measurements outside the host layer (the dev layer): host_op_time(), 0 while no host layer exists. */
lkl_u64 lkl_mw_now(void);
/* The age of the oldest raise the lkl-irq thread has not dispatched yet (0 = none pending); lock-free, for the periodic dump (host_timer.c). */
lkl_u64 lkl_host_irq_oldest_pending_ns(void);
/* Copies the used sites (registration order; the overflow bucket last, only once it counted something) and returns how many.  Each site's fields are read in the
 * reverse of the order the hooks write them, so waits >= timeouts >= missed, missed_ns >= missed_max_ns and sig_ns >= sig_max_ns hold in one snapshot even while the hooks run. */
unsigned lkl_mw_snapshot(struct lkl_mw_stat *out, unsigned max);

/* ---- timed waits with accounting (host_wait.c) ---------------------------------------------------------------------------------------------------------
 * One struct lkl_mw_w per waiting loop (a local of the waiter; never shared).  The wait functions behave exactly like lkl_host_wait_ms / _teardown / _intr (same
 * return values, same DEAD and signal rules, same timeout) and additionally account the wait to w->site. */
struct lkl_mw_w {
    unsigned site;              /* lkl_mw_site() id */
    lkl_u32 val;                /* the word value the last timed-out wait slept on */
    lkl_u32 to;                 /* the last wait timed out with the word unmoved and nothing consumed it yet */
    lkl_u32 nomiss;             /* a catch-all site: no producer is known, never claim a missed wake */
    lkl_u64 to_ns;              /* ... and slept this long */
};

#define LKL_MW_W(site) { (site), 0, 0, 0, 0 }
#define LKL_MW_W_QUIET(site) { (site), 0, 0, 1, 0 }

int lkl_mw_wait_ms(struct lkl_mw_w *w, lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms);
int lkl_mw_wait_ms_teardown(struct lkl_mw_w *w, lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms);
int lkl_mw_wait_ms_intr(struct lkl_mw_w *w, lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms);

/* The waiter found producer-driven work pending.  If the wait right before timed out with the word unmoved, the producer published without moving or waking
 * the word: a missed wake.  A word that moved in the meantime is the ordinary publish-then-bump race (the wake is on its way) and is not counted. */
static inline void
lkl_mw_found(struct lkl_mw_w *w, const lkl_u32 *word)
{
    if (w->to) {
        w->to = 0;
        if (__atomic_load_n(word, __ATOMIC_ACQUIRE) == w->val)
            lkl_mw_missed(w->site, w->to_ns);
    }
}

/* Registers `name` once per call site and caches the id.  The cache is initialised data: RESET restores it together with the (zeroed) table. */
#define LKL_MW_SITE(name)                                                                                                       \
    ({                                                                                                                          \
        static unsigned lkl_mw_id_ = ~0u;                                                                                       \
        unsigned lkl_mw_v_ = __atomic_load_n(&lkl_mw_id_, __ATOMIC_RELAXED);                                                    \
        if (LKL_TARGET_PROF_MW && lkl_mw_v_ == ~0u) {                                                                           \
            lkl_mw_v_ = lkl_mw_site(name);                                                                                      \
            __atomic_store_n(&lkl_mw_id_, lkl_mw_v_, __ATOMIC_RELAXED);                                                         \
        }                                                                                                                       \
        LKL_TARGET_PROF_MW ? lkl_mw_v_ : LKL_MW_SITES - 1u;                                                                       \
    })

#endif /* LKL_MW_H */
