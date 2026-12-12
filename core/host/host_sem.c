/*
 * host_sem.c - lkl_host_operations.sem_*: the counting semaphore, strictly FIFO.
 *
 * Why FIFO: FreeBSD's wakeup_one() wakes the HIGHEST-PRIORITY sleeper of a channel (sleepq_signal, ties in FIFO order), and the ~10 endpoint threads
 * sleeping on the CPU lease semaphore have different ULE timeshare priorities.  A sleeper of a worse priority starved for seconds while the lease cycled
 * through the better ones (3-21 s stalls measured by fixtures/wake_stress.c on 14.4; with all threads at one fixed priority: no stall).  The wake order
 * must therefore not depend on FreeBSD priorities at all (same behaviour on 11.4, 14.4 and the PS5, no priority API): the semaphore keeps its own queue.
 *
 * Protocol.  `state` keeps the word of the old design: bits 0-31 available units, bits 32-63 the registered (queued) waiters.
 *   - down fast path: take a unit only when there are NO queued waiters (state < WAITER and count > 0), one CAS; a newcomer never overtakes a waiter.
 *   - down slow path (under the sem's wait bucket mutex L): take a unit if still possible, else append this thread's record to the tail of the FIFO,
 *     register (state += WAITER), run the dispatcher (a unit may already be there), then sleep on the record's OWN channel (&r->granted) until
 *     a releaser has handed it a unit.  The interlock of the sleep is L, as everywhere in host_wait.c.
 *   - up: state += 1 (one RMW); when it saw registered waiters it takes L and runs the dispatcher.
 *   - dispatcher (under L): while the queue is not empty and a unit exists, take the unit AND the head's registration in one CAS
 *     (state -= 1 + WAITER), pop the head, set head->granted and wakeup() exactly that record's channel.  The unit is handed over, not published: it can
 *     not be taken by anybody else in between.
 *   - DEAD: a queued sleeper that wakes and finds host_is_dead() and no grant removes itself from the queue (state -= WAITER) and unwinds.  A grant
 *     that raced with it is honoured (the waiter returns holding the unit, exactly as the old design took an available unit), so no unit is lost and
 *     nothing has to be passed on.
 *   - a PCATCH sleep that is interrupted by a signal keeps its queue position: the wait is simply resumed (core/vec posts the signal).
 *
 * Nothing spins: the only loops are CAS retries after another thread changed the word, and sleeps.  up() sleeps for at most one MTX_DEF acquisition and
 * is legal from callout context.  Unlike the lock-free design, a slow-path up() reads the queue after its RMW: a semaphore that is freed by the woken
 * waiter itself (completion semaphores such as net_sock's `done`, one up per sem) is safe, because the woken waiter can only return after the
 * releaser dropped L; a semaphore with several releasers must outlive all of them (as every LKL semaphore does).
 *
 * Handoff costs a context switch per contended release (a convoy), the price of strict order; the old design let the releaser win the race again.
 */
#include "host_internal.h"
#include "lkl_prof.h"
#include "host_ops_decl.h"
#include "lkl_mw.h"
#include "lkl_ft.h"

#if defined(LKL_PF) && LKL_PF
#include "lkl_pf.h"

#define PF_KIND(name, id, desc) PF_##name = id,
enum {
#include "lkl_pf_kinds_wait.h"
};
#undef PF_KIND

int host_wb_sleep_sem_sig(struct host_wb *b, const void *chan);
#else
#define host_wb_sleep_sem_sig host_wb_sleep_sig
#endif

struct lkl_sem {
    u64 state;
    struct host_rec *qhead, *qtail;     /* FIFO of waiters, under the wait bucket of the sem */
    u64 wd_last_up_tsc;                 /* wake watchdog: TSC / thread of the latest up() (written before the unit is published, relaxed) */
    void *wd_last_up_td;
    u32 wd_ups;                         /* ups since alloc (atomic add) */
#if defined(LKL_PF) && LKL_PF
    unsigned long long *pf_post_ns;      /* guest scheduler semaphore */
    int pf_token;                        /* native token queue, not a task semaphore */
#endif
};

#if defined(LKL_PF) && LKL_PF
void
host_op_pf_sem_bind(struct lkl_sem *s, unsigned long long *post_ns)
{
    /* The creating guest sets the role before publishing the semaphore. */
    s->pf_post_ns = post_ns;
    s->pf_token = post_ns == NULL;
}

static inline void
pf_sem_post(const struct lkl_sem *s)
{
    unsigned long long *cell = s->pf_post_ns;
    unsigned long long old;

    /* Write before the unit can be consumed, but do not rearm a completed
     * wait if another notification races it.
     */
    if (cell && (old = H_LOAD(cell)) != 0)
        (void)__atomic_compare_exchange_n(cell, &old, lkl_pf_now_ns(), 0,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}
#endif

#define SEM_COUNT_MASK 0xffffffffull
#define SEM_WAITER     (1ull << 32)

struct lkl_sem *
host_op_sem_alloc(int count)
{
    struct lkl_sem *s;

    if (count < 0)
        return NULL;
    s = host_obj_alloc(sizeof(*s), HOST_OBJ_SEM, 0);
    if (s == NULL)
        return NULL;
    s->state = (u64)(unsigned int)count;
    s->qhead = s->qtail = NULL;
    s->wd_last_up_tsc = 0;
    s->wd_last_up_td = NULL;
    s->wd_ups = 0;
#if defined(LKL_PF) && LKL_PF
    s->pf_post_ns = NULL;
    s->pf_token = 0;
#endif
    return s;
}

void
host_op_sem_free(struct lkl_sem *s)
{
    host_obj_free(s);
}

static void
sem_enqueue(struct lkl_sem *s, struct host_rec *r)
{
    r->wnext = NULL;
    r->wprev = s->qtail;
    if (s->qtail != NULL)
        s->qtail->wnext = r;
    else
        s->qhead = r;
    s->qtail = r;
}

static void
sem_dequeue(struct lkl_sem *s, struct host_rec *r)
{
    if (r->wprev != NULL)
        r->wprev->wnext = r->wnext;
    else
        s->qhead = r->wnext;
    if (r->wnext != NULL)
        r->wnext->wprev = r->wprev;
    else
        s->qtail = r->wprev;
    r->wnext = r->wprev = NULL;
}

/* Under the wait bucket of `s`: hand the available units to the queued waiters, head first. */
static void
sem_dispatch(struct lkl_sem *s)
{
    while (s->qhead != NULL) {
        u64 state = H_LOAD(&s->state);
        struct host_rec *h;

        if ((state & SEM_COUNT_MASK) == 0)
            return;
        if (!h_cas64(&s->state, &state, state - 1 - SEM_WAITER))
            continue;                   /* only an up() can have changed it (count grew): look again */
        h = s->qhead;
        sem_dequeue(s, h);
        H_STORE(&h->wd_grant_tsc, host_tsc() | 1u);     /* before `granted`: a granted record always carries its grant time (watchdog SEM_GRANTED) */
        H_STORE(&h->wd_wake_tsc, host_tsc() | 1u);
        H_STORE(&h->wd_wake_td, host_curthread());
        H_STORE(&h->wd_wake_n, h->wd_wake_n + 1);
        H_STORE(&h->granted, 1);
#if defined(LKL_PF) && LKL_PF
        if (s->pf_token && H_LOAD(&h->pf_target)) {
            u64 now = lkl_pf_now_ns();

            lkl_pf_rec(PF_SEM_GRANT, H_LOAD(&h->tid), now, now,
                       (uintptr_t)s, lkl_pf_btid(), 0);
        }
#endif
        lkl_prof(LKL_PROF_UP_WAKE0, (u64)(unsigned long)s, state);
        if (LKL_TARGET_PROF_SEMUP) {
            const lkl_u64 t0 = lkl_ft_tsc();

            host_wb_wakeup_chan(&h->granted);
            LKL_FT_END("host.sem_wakeup", t0);      /* the wakeup(9) call alone: the host's wake of a queued sem_down (the lease hand-off's wake primitive) */
        } else {
            host_wb_wakeup_chan(&h->granted);
        }
        lkl_prof(LKL_PROF_UP_WAKE1, (u64)(unsigned long)s, 0);
    }
}

/* Wake watchdog: who posted last, and when.  Written BEFORE the unit is published (the semaphore may be freed the moment a consumer sees the unit), relaxed: a
 * diagnostic that costs one rdtsc and three plain stores on the lock-free up. */
static inline void
sem_stamp_up(struct lkl_sem *s)
{
    __atomic_store_n(&s->wd_last_up_tsc, host_tsc() | 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&s->wd_last_up_td, host_curthread(), __ATOMIC_RELAXED);
    __atomic_fetch_add(&s->wd_ups, 1, __ATOMIC_RELAXED);
}

/* Under the wait bucket of `s`, for a waiter registered on it (so `s` is alive): its state, whether anybody is queued, and the latest up(). */
void
host_sem_wd_peek(struct lkl_sem *s, u64 *state, int *queued, u64 *last_up_tsc, void **last_up_td, u32 *ups)
{
    *state = H_LOAD(&s->state);
    *queued = s->qhead != NULL;
    *last_up_tsc = __atomic_load_n(&s->wd_last_up_tsc, __ATOMIC_RELAXED);
    *last_up_td = __atomic_load_n(&s->wd_last_up_td, __ATOMIC_RELAXED);
    *ups = __atomic_load_n(&s->wd_ups, __ATOMIC_RELAXED);
}

/* The unit published by an up() can be consumed - and the semaphore freed by the consumer: the endpoint `done` pattern, sem_free right after sem_down
 * returns - while the up() is still running, so an up() may only touch `s` after publishing it while it holds the bucket lock it took BEFORE publishing:
 * every consumer of a queued semaphore needs that lock (a waiter leaves its sleep through it, a new waiter enters through it).  With nobody queued the
 * increment is a CAS and nothing of `s` is read afterwards.  (Found by TSAN: the former `H_ADD; if waiter: lock; dispatch` read s->qhead from a late
 * dispatch after the waiter's own dispatch had taken the unit and the waiter had freed the semaphore - a use-after-free read, and the CAS in
 * sem_dispatch a write, on freed or recycled memory.) */
void
host_op_sem_up(struct lkl_sem *s)
{
    struct host_wb *b;
    u64 old;
    u64 state = H_LOAD(&s->state);

    sem_stamp_up(s);

    lkl_prof(LKL_PROF_UP_BEGIN, (u64)(unsigned long)s, state);
    while (state < SEM_WAITER) {                    /* nobody queued: lock-free, `s` is not touched after the CAS */
        if (__builtin_expect((state & SEM_COUNT_MASK) == SEM_COUNT_MASK, 0))
            lkl_host_dead(LKL_HOST_DEAD_INTERNAL);
#if defined(LKL_PF) && LKL_PF
        pf_sem_post(s);
#endif
        if (h_cas64(&s->state, &state, state + 1))
            return;
    }
    {
        const lkl_u64 t0 = LKL_TARGET_PROF_SEMUP ? lkl_ft_tsc() : 0;

        b = host_wb_for(s);
        host_wb_lock(b);
#if defined(LKL_PF) && LKL_PF
        pf_sem_post(s);
#endif
        old = H_ADD(&s->state, 1);
        if (__builtin_expect((old & SEM_COUNT_MASK) == SEM_COUNT_MASK, 0))
            lkl_host_dead(LKL_HOST_DEAD_INTERNAL);
        if (old >= SEM_WAITER)
            sem_dispatch(s);
        host_wb_unlock(b);                          /* `s` may already be freed: only the local `b` is used */
        if (LKL_TARGET_PROF_SEMUP && old >= SEM_WAITER)
            LKL_FT_END("host.sem_up_queued", t0);   /* a whole up() that handed a unit to a queued waiter (bucket lock + dispatch + wakeup) */
    }
    lkl_prof(LKL_PROF_UP_END, 0, 0);
}

/* Take one unit if available and nobody is queued; 1 on success. */
static inline int
sem_try_fast(struct lkl_sem *s, u64 *state)
{
    while (*state < SEM_WAITER && *state != 0)
        if (h_cas64(&s->state, state, *state - 1))
            return 1;
    return 0;
}

static void
host_sem_down(struct lkl_sem *s, void (*cancel)(void))
{
    u64 state = H_LOAD(&s->state);
    struct host_wb *b;
    struct host_rec *r;
    u64 t0 = 0;
    unsigned site = ~0u;

    lkl_prof(LKL_PROF_DOWN_BEGIN, (u64)(unsigned long)s, state);
    if (sem_try_fast(s, &state))
        return;
    b = host_wb_for(s);
    r = host_rec_self();
    host_wb_enter(b, r, s);             /* L held; r->waiting = s (the DEAD walker's key) */
    H_STORE(&r->wchan, &r->granted);    /* set under L before any sleep: the DEAD walker reads it under L */
    state = H_LOAD(&s->state);
    if (sem_try_fast(s, &state)) {
        H_STORE(&r->wchan, NULL);
        host_wb_leave(b, r);
        return;
    }
#if defined(LKL_PF) && LKL_PF
    /* Classify on the waiting thread itself, while its endpoint and ktask
     * are live. The releaser must never dereference a foreign td/ktask. */
    H_STORE(&r->pf_target, s->pf_token && lkl_pf_active() &&
            lkl_pf_current_target());
#endif
    H_STORE(&r->granted, 0);
    sem_enqueue(s, r);
    H_ADD(&s->state, SEM_WAITER);
    sem_dispatch(s);                    /* a unit may have been added before we registered; we may be the head */
    if (!H_LOAD(&r->granted))
        host_wd_arm(b, r, HOST_WD_K_SEM, s, 0, 0);
    if (LKL_TARGET_PROF_MW && !H_LOAD(&r->granted)) {
        site = LKL_MW_SITE("host.sem_down");
        t0 = host_op_time();
    }
    while (!H_LOAD(&r->granted)) {
        int sig;

        if (host_is_dead()) {
            sem_dequeue(s, r);
            H_SUB(&s->state, SEM_WAITER);
            H_STORE(&r->wchan, NULL);
            host_wb_leave(b, r);
            /* The waiter and bucket lock are gone. DEAD skips TLS
             * destructors, so retire higher-level admission here. */
            if (cancel != NULL)
                cancel();
            host_dead_unwind();
        }
        lkl_prof(LKL_PROF_DOWN_SLEEP, (u64)(unsigned long)s, 0);
        sig = host_wb_sleep_sem_sig(b, &r->granted);
        lkl_prof(LKL_PROF_DOWN_WOKE, (u64)(unsigned long)s, 0);
        if (site != ~0u && sig && H_LOAD(&r->granted))         /* a signal ended the sleep and the unit had already been handed over: the grant's wakeup did not reach us */
            lkl_mw_missed_sig(site, host_op_time() - t0);
    }
    if (site != ~0u)
        lkl_mw_wait_done(site, host_op_time() - t0, 0);
    H_STORE(&r->granted, 0);
    H_STORE(&r->wd_grant_tsc, 0);
    H_STORE(&r->wchan, NULL);
    host_wb_leave(b, r);
    lkl_prof(LKL_PROF_DOWN_END, (u64)(unsigned long)s, 0);
}

#ifdef LKL_SMP
/* Report a failed wait only after unlinking from the host FIFO. */
int
host_op_sem_down_carrier(struct lkl_sem *s, enum lkl_carrier_wait mode)
{
    u64 state = H_LOAD(&s->state);
    struct host_rec *r;
    struct host_wb *b;
    int granted;

    if (sem_try_fast(s, &state))
        return 1;
    b = host_wb_for(s);
    r = host_rec_self();
    host_wb_enter(b, r, s);
    H_STORE(&r->wchan, &r->granted);
    H_STORE(&r->granted, 0);
    sem_enqueue(s, r);
    H_ADD(&s->state, SEM_WAITER);
    sem_dispatch(s);
    if (!H_LOAD(&r->granted))
        host_wd_arm(b, r, HOST_WD_K_SEM, s, 0, 0);
    if (mode == LKL_CARRIER_SLICE) {
        if (!H_LOAD(&r->granted))
            host_wb_sleep_slice(b, &r->granted);
    } else {
        while (!H_LOAD(&r->granted) &&
               (mode == LKL_CARRIER_GRANT || !host_is_dead()))
            host_wb_sleep_chan(b, &r->granted);
    }
    granted = H_LOAD(&r->granted);
    if (granted) {
        H_STORE(&r->granted, 0);
        H_STORE(&r->wd_grant_tsc, 0);
    } else {
        sem_dequeue(s, r);
        H_SUB(&s->state, SEM_WAITER);
    }
    H_STORE(&r->wchan, NULL);
    host_wb_leave(b, r);
    return granted;
}
#endif

void
host_op_sem_down(struct lkl_sem *s)
{
    host_sem_down(s, NULL);
}

void
host_op_sem_down_cleanup(struct lkl_sem *s, void (*cancel)(void))
{
    host_sem_down(s, cancel);
}
