/*
 * host_mutex.c - lkl_host_operations.mutex_*.
 *
 * DEVIATION FROM PLAN 5 (recorded in the K1 report): the plan's lock table
 * says "sx for host mutexes".  This mutex is instead the classic three-state
 * futex mutex (0 free, 1 locked, 2 locked + waiters) over the host_wait.c
 * wait buckets, because:
 *   - DEAD must wake every sleeper and force-release core-owned locks (plan 5
 *     failure containment 4).  A thread that longjmps out of LKL while holding
 *     an sx leaves it owned forever and sx_xunlock from another thread
 *     panics FreeBSD; this mutex is released implicitly (waiters see DEAD).
 *   - no `struct sx` layout/size dependence (kabi sizeof_sx) and no
 *     sx_xlock/WITNESS interaction with the callout/soupcall waker.
 * The lease is still sleepable and nothing spins.  If WITNESS lock-order
 * proofs on the lease are wanted later, only this file changes.
 *
 * The SMP token transition lock uses the same mutex with DEAD unwinding
 * disabled. Waiters on it need no DEAD registration: the holder never
 * waits for a Linux task, and unlock always wakes a contender.
 *
 * Recursive mutexes record the owner thread; non-recursive ones do not
 * (unlock-by-non-owner is not diagnosed: LKL already asserts balance, e.g.
 * "unbalanced put" in cpu_lease.inc).
 */
#include "host_internal.h"
#include "host_ops_decl.h"
#include "lkl_mw.h"

struct lkl_mutex {
    u32 state;                  /* 0 free, 1 locked, 2 locked with waiters */
    u32 recursive;
    void *owner;                /* recursive only */
    u32 depth;
#ifdef LKL_SMP
    int nounwind;
#endif
};

#if defined(LKL_PF) && LKL_PF
#include "lkl_pf.h"

extern u32 lkl_pf_host_gtid(void);
#define PF_KIND(name, id, desc) PF_##name = id,
enum {
#include "lkl_pf_kinds_wait.h"
};
#undef PF_KIND

struct pf_mutex_wait {
    u64 start;
    uintptr_t owner;
};

static inline void
pf_mutex_start(struct pf_mutex_wait *pf, const struct lkl_mutex *m, u64 now)
{
    if (!pf->start) {
        pf->start = now;
        /* The owner may have released by the time we observe it. Do not
         * dereference its native td, which we have no reference to.
         */
        pf->owner = (uintptr_t)H_LOAD(&m->owner);
    }
}

static inline void
pf_mutex_end(const struct pf_mutex_wait *pf, const struct lkl_mutex *m, u32 result)
{
    u64 now;
    u32 gtid;

    if (!pf->start)
        return;
    now = lkl_pf_now_ns();
    if (!now || (!lkl_pf_on(pf->start) && !lkl_pf_on(now)) ||
        !lkl_pf_current_target())
        return;
    gtid = lkl_pf_host_gtid();
    if (gtid)
        lkl_pf_rec(PF_HOST_MUTEX_WAIT, gtid, pf->start, now, (uintptr_t)m,
                   (u64)lkl_pf_btid() << 32 | result, pf->owner);
}
#define PF_MUTEX_DECL , struct pf_mutex_wait *pf
#define PF_MUTEX_ARG , &pf
#else
#define PF_MUTEX_DECL
#define PF_MUTEX_ARG
#endif

struct lkl_mutex *
host_op_mutex_alloc(int mode)
{
    struct lkl_mutex *m = host_obj_alloc(sizeof(*m), HOST_OBJ_MUTEX, 1);

    if (m != NULL) {
#ifdef LKL_SMP
        m->nounwind = mode == LKL_MUTEX_NOUNWIND;
        m->recursive = !m->nounwind && mode != 0;
#else
        m->recursive = mode != 0;
#endif
    }
    return m;
}

void
host_op_mutex_free(struct lkl_mutex *m)
{
    host_obj_free(m);
}

static void
mutex_wait2(struct lkl_mutex *m, struct host_rec *r PF_MUTEX_DECL)
{
    struct host_wb *b = host_wb_for(m);
    /* The CPU transition mutex waits with r == NULL (no DEAD registration); the watchdog still wants its sleep: arm the thread's own record if it has one (lock-free lookup, never created here). */
    struct host_rec *wr = r != NULL ? r : host_rec_find(host_curthread());

#ifdef LKL_SMP
    /* The CPU transition mutex cannot call back into unwinding its owner. */
    const int unwind = !m->nounwind;
#else
    const int unwind = 1;
#endif

    host_wb_enter(b, r, m);
    if (H_LOAD(&m->state) == 2) {
        if (unwind && host_is_dead()) {
            host_wb_leave(b, r);
#if defined(LKL_PF) && LKL_PF
            pf_mutex_end(pf, m, 1);
#endif
            host_dead_unwind();
        }
        host_wd_arm(b, wr, HOST_WD_K_MUTEX, m, 0, 0);
        if (LKL_TARGET_PROF_MW) {
            unsigned site = LKL_MW_SITE("host.mutex_wait");
            u64 t0 = host_op_time(), dt;
            int sig;

#if defined(LKL_PF) && LKL_PF
            pf_mutex_start(pf, m, t0);
#endif
            sig = host_wb_sleep_sig(b, m);

            dt = host_op_time() - t0;
            lkl_mw_wait_done(site, dt, 0);
            if (sig && H_LOAD(&m->state) == 0)      /* a signal ended the sleep and the mutex had been released already: the unlock's wake did not reach us */
                lkl_mw_missed_sig(site, dt);
        }
        else {
#if defined(LKL_PF) && LKL_PF
            if (!pf->start)
                pf_mutex_start(pf, m, lkl_pf_now_ns());
#endif
            host_wb_sleep(b, m);
        }
    }
    if (r == NULL)
        host_wd_disarm(b, wr);          /* host_wb_leave() disarms only a registered `r` */
    host_wb_leave(b, r);
    if (unwind && host_is_dead() && H_LOAD(&m->state) != 0) {
#if defined(LKL_PF) && LKL_PF
        pf_mutex_end(pf, m, 1);
#endif
        host_dead_unwind();
    }
}

/* Under the wait bucket of `m`, for a waiter registered on it (so `m` is alive). */
void
host_mutex_wd_peek(struct lkl_mutex *m, u32 *state, void **owner)
{
    *state = H_LOAD(&m->state);
    *owner = H_LOAD(&m->owner);
}

void
host_op_mutex_lock(struct lkl_mutex *m)
{
    u32 c = 0;
    void *self = NULL;

    if (m->recursive) {
        self = host_curthread();
        if (H_LOAD(&m->owner) == self) {
            m->depth++;
            return;
        }
    }
    if (!h_cas32(&m->state, &c, 1)) {
        struct host_rec *r;
#if defined(LKL_PF) && LKL_PF
        struct pf_mutex_wait pf;

        pf.start = 0;
        pf.owner = 0;
#endif

#ifdef LKL_SMP
        r = m->nounwind ? NULL : host_rec_self();
#else
        r = host_rec_self();
#endif

        /* c holds the observed value (1 or 2). */
        do {
            u32 one = 1;

            if (c == 2 || h_cas32(&m->state, &one, 2) || one == 2)
                mutex_wait2(m, r PF_MUTEX_ARG);
            c = 0;
        } while (!h_cas32(&m->state, &c, 2));
#if defined(LKL_PF) && LKL_PF
        pf_mutex_end(&pf, m, 0);
#endif
    }
    if (m->recursive) {
        H_STORE(&m->owner, self);
        m->depth = 1;
    }
}

#ifdef LKL_SMP
int
host_op_mutex_trylock(struct lkl_mutex *m)
{
    u32 c = 0;
    void *self = m->recursive ? host_curthread() : NULL;

    if (self != NULL && H_LOAD(&m->owner) == self) {
        m->depth++;
        return 1;
    }
    if (!h_cas32(&m->state, &c, 1))
        return 0;
    if (m->recursive) {
        H_STORE(&m->owner, self);
        m->depth = 1;
    }
    return 1;
}
#endif

void
host_op_mutex_unlock(struct lkl_mutex *m)
{
    if (m->recursive) {
        if (--m->depth != 0)
            return;
        H_STORE(&m->owner, (void *)0);
    }
    if (H_SUB(&m->state, 1) != 1) {
        H_STORE(&m->state, 0);
        host_wake_one(m);
    }
}
