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
};

struct lkl_mutex *
host_op_mutex_alloc(int recursive)
{
    struct lkl_mutex *m = host_obj_alloc(sizeof(*m), HOST_OBJ_MUTEX, 1);

    if (m != NULL)
        m->recursive = recursive != 0;
    return m;
}

void
host_op_mutex_free(struct lkl_mutex *m)
{
    host_obj_free(m);
}

static void
mutex_wait2(struct lkl_mutex *m, struct host_rec *r)
{
    struct host_wb *b = host_wb_for(m);

    host_wb_enter(b, r, m);
    if (H_LOAD(&m->state) == 2) {
        if (host_is_dead()) {
            host_wb_leave(b, r);
            host_dead_unwind();
        }
        if (LKL_TARGET_PROF_MW) {
            unsigned site = LKL_MW_SITE("host.mutex_wait");
            u64 t0 = host_op_time(), dt;
            int sig = host_wb_sleep_sig(b, m);

            dt = host_op_time() - t0;
            lkl_mw_wait_done(site, dt, 0);
            if (sig && H_LOAD(&m->state) == 0)      /* a signal ended the sleep and the mutex had been released already: the unlock's wake did not reach us */
                lkl_mw_missed_sig(site, dt);
        }
        else
            host_wb_sleep(b, m);
    }
    host_wb_leave(b, r);
    if (host_is_dead() && H_LOAD(&m->state) != 0)
        host_dead_unwind();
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
        struct host_rec *r = host_rec_self();

        /* c holds the observed value (1 or 2). */
        do {
            u32 one = 1;

            if (c == 2 || h_cas32(&m->state, &one, 2) || one == 2)
                mutex_wait2(m, r);
            c = 0;
        } while (!h_cas32(&m->state, &c, 2));
    }
    if (m->recursive) {
        H_STORE(&m->owner, self);
        m->depth = 1;
    }
}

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
