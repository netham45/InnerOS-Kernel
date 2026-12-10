/*
 * host_wait.c - the one place the host layer sleeps.
 *
 * Replaces UMTX_OP_WAIT_UINT_PRIVATE / UMTX_OP_WAKE_PRIVATE of the user-space
 * host (host/freebsd/lkl_host_sem.h).  A hash of NBUCKET MTX_DEF mutexes
 * serves as the check-and-sleep interlock:
 *
 *   waiter:  lock(bucket); if (still must wait) _sleep(chan, bucket); unlock
 *   waker :  <publish the state change>; lock(bucket); wakeup(chan); unlock
 *
 * The waiter tests its condition with the bucket held, and _sleep() releases
 * the bucket atomically with going to sleep, while the waker publishes first
 * and takes the bucket before wakeup(): either the waiter's test sees the
 * published state, or the waker's wakeup() finds the waiter asleep.  No lost
 * wakeup, no spinning, no sleepqueue import.  The waker side only needs a
 * default mutex, so it is legal from callout and soupcall context.
 *
 * Sleeps carry no priority change (plan 5, Scheduling).  Whether a sleep is
 * interruptible (PCATCH) is core/vec's decision per thread (host_wb_sleep).
 *
 * DEAD: every sleeper records its channel in its thread record before
 * sleeping.  host_wake_dead_sleepers() walks the records and wakeup()s each
 * recorded channel; the sleeper sees host_is_dead() on resume and unwinds.
 */
#include "host_internal.h"
#include "host_ops_decl.h"
#include "lkl_mw.h"

#if defined(LKL_PF) && LKL_PF
#include "lkl_pf.h"

extern u32 lkl_pf_host_gtid(void);
#define PF_KIND(name, id, desc) PF_##name = id,
enum {
#include "lkl_pf_kinds_wait.h"
};
#undef PF_KIND

static inline void
pf_host_wait_span(u32 kind, u64 start, const void *obj, u32 result, u64 detail)
{
    u64 now;
    u32 gtid;

    if (!start)
        return;
    now = lkl_pf_now_ns();
    if (!now || (!lkl_pf_on(start) && !lkl_pf_on(now)) ||
        !lkl_pf_current_target())
        return;
    gtid = lkl_pf_host_gtid();
    if (gtid)
        lkl_pf_rec(kind, gtid, start, now, (uintptr_t)obj,
                   (u64)lkl_pf_btid() << 32 | result, detail);
}

/* Observe an owner without dereferencing its unpinned thread pointer.
 * This interval includes adaptive spinning if BSD never slept.
 */
static inline void
pf_bsd_lock(void *lockword, const char *site)
{
    const uintptr_t owner = H_LOAD((const uintptr_t *)lockword) & ~(uintptr_t)7;
    u64 start = owner && owner != (uintptr_t)host_curthread() ? lkl_pf_now_ns() : 0;

    HK(mtx_lock_flags_)(lockword, 0, site, 0);
    pf_host_wait_span(PF_HOST_BSD_MUTEX, start, lockword, 0, owner);
}

/* Stack-owned registrations, protected by the existing BSD sleep bucket.
 * A non-target producer is still relevant if it wakes a target waiter.
 */
struct pf_wb_wait {
    const void *chan;
    struct pf_wb_wait *next, **prev;
};

static inline void
pf_wb_wait_link(struct pf_wb_wait *w, struct pf_wb_wait **head, const void *chan)
{
    w->chan = chan;
    w->next = *head;
    w->prev = head;
    if (w->next)
        w->next->prev = &w->next;
    *head = w;
}

static inline void
pf_wb_wait_unlink(struct pf_wb_wait *w)
{
    *w->prev = w->next;
    if (w->next)
        w->next->prev = w->prev;
}

static inline void
pf_wait_wake(const struct pf_wb_wait *waiters, const void *chan, unsigned mode)
{
    u64 now;
    u32 gtid, btid;

    if (!waiters || !lkl_pf_active())
        return;
    while (waiters && waiters->chan != chan)
        waiters = waiters->next;
    if (!waiters)
        return;
    now = lkl_pf_now_ns();
    gtid = lkl_pf_host_gtid();
    btid = lkl_pf_btid();
    lkl_pf_rec(PF_HOST_WAIT_WAKE, gtid ? gtid : btid, now, now,
               (uintptr_t)chan, btid, (u64)(gtid != 0) << 32 | mode);
}

#define PF_WORD_DECLARE u64 pf_word_start = 0
#define PF_WORD_START(t) do { if (!pf_word_start) pf_word_start = (t); } while (0)
#define PF_WORD_END(result) pf_host_wait_span(PF_HOST_WORD_WAIT, pf_word_start, word, (result), val)
#define WB_PF_DECL , int profile
#define WB_PF_ARG(track) , (track)
#else
#define pf_bsd_lock(lockword, site) HK(mtx_lock_flags_)((lockword), 0, (site), 0)
#define PF_WORD_DECLARE
#define PF_WORD_START(t) do {} while (0)
#define PF_WORD_END(result) do {} while (0)
#define WB_PF_DECL
#define WB_PF_ARG(track)
#endif

#define NBUCKET 256u

struct host_wb {
    char *mtx;                  /* struct mtx storage (sizeof_mtx bytes) */
#if defined(LKL_PF) && LKL_PF
    struct pf_wb_wait *pf_waiters;
#endif
};

static struct host_wb wb_tab[NBUCKET];
static char *wb_mem;
static unsigned long wb_stride;
static u32 wb_nwaiters;

static inline void *
wb_lockword(struct host_wb *b)
{
    return b->mtx + host_kabi->mtx_mtx_lock;
}

int
host_wait_init(void)
{
    unsigned int i;
    char *mem;

    wb_stride = (host_kabi->sizeof_mtx + 63ul) & ~63ul;
    mem = host_kmalloc(wb_stride * NBUCKET, 1);
    if (mem == NULL)
        return LKL_ENOMEM;
    for (i = 0; i < NBUCKET; i++) {
        wb_tab[i].mtx = mem + wb_stride * i;
        HK(mtx_init)(wb_lockword(&wb_tab[i]), "lklwait", "lklwait", 0);   /* MTX_DEF; lock-word pointer */
    }
    H_STORE(&wb_nwaiters, 0);
    H_STORE(&wb_mem, mem);              /* published last: host_wake_* test it to tell "no host layer yet" from "no sleepers" */
    return 0;
}

void
host_wait_fini(void)
{
    unsigned int i;
    char *mem = H_LOAD(&wb_mem);

    if (mem == NULL)
        return;
    H_STORE(&wb_mem, NULL);             /* wakes after this point find no layer and return */
    for (i = 0; i < NBUCKET; i++)
        HK(mtx_destroy_)(wb_lockword(&wb_tab[i]));
    host_kfree(mem);
}

struct host_wb *
host_wb_for(const void *chan)
{
    u64 h = ((u64)(unsigned long)chan >> 4) * 0x9E3779B97F4A7C15ull;

    return &wb_tab[h >> 56];
}

void
host_wb_lock(struct host_wb *b)
{
    pf_bsd_lock(wb_lockword(b), "lkl-wait");
}

void
host_wb_unlock(struct host_wb *b)
{
    HK(mtx_unlock_flags_)(wb_lockword(b), 0, "lkl-wait", 0);
}

void
host_wb_enter(struct host_wb *b, struct host_rec *r, const void *chan)
{
    host_wb_lock(b);
    /* Publish the channel BEFORE the caller tests host_is_dead(): either the
     * test sees DEAD, or host_wake_dead_sleepers() sees the channel (Dekker). */
    if (r != NULL)
        H_STORE(&r->waiting, chan);
}

void
host_wb_leave(struct host_wb *b, struct host_rec *r)
{
    if (r != NULL)
        H_STORE(&r->waiting, (const void *)0);
    host_wb_unlock(b);
}

/*
 * Endpoint threads (Linux tasks running user code) sleep interruptibly while
 * Linux may still deliver a signal to them: core/vec decides (PCATCH only for an
 * endpoint thread inside an entry frame that is not already killed and has no
 * other signal pending, else 0 = the plain non-interruptible, priority-neutral
 * sleep).  An interrupted sleep returns EINTR/ERESTART with the bucket held;
 * the bucket is dropped around lkl_vec_sleep_interrupted() (it posts to the
 * lkl-sig kthread, and sem_up takes a bucket mutex) and re-taken.  Every caller
 * re-tests its condition under the bucket after this returns, so the window is
 * harmless.
 */
/* sbt != 0: relative timeout in sbintime (2^-32 s).  Returns WB_SLEPT (woken, or a spurious wake), WB_EXPIRED (the timeout expired: EWOULDBLOCK) or WB_SIGNALLED (a signal ended the
 * sleep; lkl_vec_sleep_interrupted() has run and the bucket is held again). */
#define WB_SLEPT     0
#define WB_EXPIRED   1
#define WB_SIGNALLED 2
static int
wb_sleep(struct host_wb *b, const void *chan, long long sbt WB_PF_DECL)
{
    int err;
#if defined(LKL_PF) && LKL_PF
    struct pf_wb_wait pf_wait;
    int target = profile && lkl_pf_current_target();
    u64 pf_start = 0;
#endif

    H_ADD(&wb_nwaiters, 1);
    /* lock_object is the first member of struct mtx on 11.4 and 14.4. */
#if defined(LKL_PF) && LKL_PF
    if (target) {
        pf_wb_wait_link(&pf_wait, &b->pf_waiters, chan);
        pf_start = lkl_pf_now_ns();
    }
#endif
    err = HK(_sleep)(chan, b->mtx, lkl_vec_sleep_priority(), "lklwait", sbt, 0, 0);
    H_SUB(&wb_nwaiters, 1);
#if defined(LKL_PF) && LKL_PF
    if (target) {
        pf_wb_wait_unlink(&pf_wait);
        pf_host_wait_span(PF_HOST_SLEEP, pf_start, chan, (u32)err, (uintptr_t)b->mtx);
    }
#endif
    if (err == 35)                      /* EWOULDBLOCK == EAGAIN on 11.4 and 14.4: the timeout expired */
        return WB_EXPIRED;
    if (err != 0) {
        host_wb_unlock(b);
        lkl_vec_sleep_interrupted();
        host_wb_lock(b);
        return WB_SIGNALLED;
    }
    return WB_SLEPT;
}

void
host_wb_sleep(struct host_wb *b, const void *chan)
{
    (void)wb_sleep(b, chan, 0 WB_PF_ARG(1));
}

void
host_wb_sleep_chan(struct host_wb *b, const void *chan)
{
    (void)wb_sleep(b, chan, 0 WB_PF_ARG(0));
}

/* host_wb_sleep_chan that tells whether a signal ended the sleep (missed-wake accounting of the untimed waits: host_sem.c, host_mutex.c). */
int
host_wb_sleep_sig(struct host_wb *b, const void *chan)
{
    return wb_sleep(b, chan, 0 WB_PF_ARG(1)) == WB_SIGNALLED;
}

#if defined(LKL_PF) && LKL_PF
/* Scheduler and token semaphore waits already have packed wait records. */
int host_wb_sleep_sem_sig(struct host_wb *b, const void *chan);
int
host_wb_sleep_sem_sig(struct host_wb *b, const void *chan)
{
    return wb_sleep(b, chan, 0 WB_PF_ARG(0)) == WB_SIGNALLED;
}
#endif

#ifdef LKL_SMP
void
host_wb_sleep_slice(struct host_wb *b, const void *chan)
{
    (void)wb_sleep(b, chan, (1LL << 32) / 20 WB_PF_ARG(0)); /* 50 ms */
}
#endif

void
host_wb_wakeup_chan(const void *chan)
{
    HK(wakeup)(chan);
}

void
host_wake_one(const void *chan)
{
    struct host_wb *b;

    if (H_LOAD(&wb_mem) == NULL)        /* no host layer (never initialised, or torn down): no sleeper can exist, and host_ki/host_kabi may be NULL */
        return;
    b = host_wb_for(chan);

    host_wb_lock(b);
#if defined(LKL_PF) && LKL_PF
    pf_wait_wake(b->pf_waiters, chan, 0);
#endif
    HK(wakeup_one)(chan);
    host_wb_unlock(b);
}

void
host_wake_all(const void *chan)
{
    struct host_wb *b;

    if (H_LOAD(&wb_mem) == NULL)        /* see host_wake_one */
        return;
    b = host_wb_for(chan);

    host_wb_lock(b);
#if defined(LKL_PF) && LKL_PF
    pf_wait_wake(b->pf_waiters, chan, 1);
#endif
    HK(wakeup)(chan);
    host_wb_unlock(b);
}

/*
 * Non-unwinding lock (BSD MTX_DEF) for short critical sections that call nothing and never sleep.  host_op_mutex_lock is the LKL-facing lock: under
 * DEAD a contended acquire unwinds its caller, which is right for Linux code but wrong here: the holder of a three-instruction section always lets
 * go, and a caller unwound out of its free/registration loses its teardown accounting.  Never use it across a call that can sleep or unwind.
 */
#define HLOCK_MAX 64u
static void *hl_reg[HLOCK_MAX];         /* every live hlock, so an unwinding thread can give back the ones it owns (host_hlocks_release_owned) */

void *
lkl_host_hlock_alloc(void)
{
    char *l;
    unsigned i;

    if (host_cold())
        return NULL;
    l = host_kmalloc(host_kabi->sizeof_mtx, 1);

    if (l != NULL) {
        HK(mtx_init)(l + host_kabi->mtx_mtx_lock, "lklhlock", "lklhlock", 0);
        for (i = 0; i < HLOCK_MAX; i++) {
            void *none = NULL;

            if (__atomic_compare_exchange_n(&hl_reg[i], &none, l, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                break;
        }
    }
    return l;
}

void
lkl_host_hlock_free(void *l)
{
    unsigned i;

    if (l == NULL)
        return;
    for (i = 0; i < HLOCK_MAX; i++) {
        void *me = l;

        if (__atomic_compare_exchange_n(&hl_reg[i], &me, NULL, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            break;
    }
    HK(mtx_destroy_)((char *)l + host_kabi->mtx_mtx_lock);
    host_kfree(l);
}

/*
 * The calling thread is being unwound (DEAD, a fault caught by the pad, an exit) and abandons its frames.  A non-unwinding hlock it owns would stay owned by a
 * thread that is about to exit: the next contender then reads a zombie owner in turnstile_wait -> propagate_priority and panics FreeBSD (14.4 K5 network-package,
 * kgdb: owner = a zombie thread, td_blocked NULL).  Give every hlock it owns back.  The data the section protected may be half updated; the core is DEAD or
 * dying then, and a FreeBSD kernel that survives is worth more than the registry's consistency.  Lock-free: the table is fixed, the owner test reads the lock word.
 */
void
host_hlocks_release_owned(void *td)
{
    unsigned i;

    if (host_cold() || td == NULL)
        return;
    for (i = 0; i < HLOCK_MAX; i++) {
        char *l = __atomic_load_n(&hl_reg[i], __ATOMIC_SEQ_CST);
        unsigned long w;

        if (l == NULL)
            continue;
        w = __atomic_load_n((unsigned long *)(l + host_kabi->mtx_mtx_lock),
                            __ATOMIC_ACQUIRE);
        if ((w & ~7ul) == (unsigned long)td)                /* MTX_RECURSED|MTX_CONTESTED|MTX_DESTROYED are the low bits of the lock word */
            HK(mtx_unlock_flags_)(l + host_kabi->mtx_mtx_lock, 0, "lkl-hlock", 0);
    }
}

void
lkl_host_hlock_lock(void *l)
{
    pf_bsd_lock((char *)l + host_kabi->mtx_mtx_lock, "lkl-hlock");
}

void
lkl_host_hlock_unlock(void *l)
{
    HK(mtx_unlock_flags_)((char *)l + host_kabi->mtx_mtx_lock, 0, "lkl-hlock", 0);
}

u32
host_nwaiters(void)
{
    return H_LOAD(&wb_nwaiters);
}

int
host_wait_ne(u32 *word, u32 val)
{
    struct host_wb *b = host_wb_for(word);
    struct host_rec *r = host_rec_self();
    PF_WORD_DECLARE;

    for (;;) {
        host_wb_enter(b, r, word);
        if (H_LOAD(word) != val) {
            host_wb_leave(b, r);
            PF_WORD_END(0);
            return 0;
        }
        if (host_is_dead()) {
            host_wb_leave(b, r);
            PF_WORD_END(1);
            return 1;
        }
        PF_WORD_START(lkl_pf_now_ns());
        host_wb_sleep(b, word);
        host_wb_leave(b, r);
    }
}

int
host_wait_ne64(u64 *word, u64 val)
{
    struct host_wb *b = host_wb_for(word);
    struct host_rec *r = host_rec_self();
    PF_WORD_DECLARE;

    for (;;) {
        host_wb_enter(b, r, word);
        if (H_LOAD(word) != val) {
            host_wb_leave(b, r);
            PF_WORD_END(0);
            return 0;
        }
        if (host_is_dead()) {
            host_wb_leave(b, r);
            PF_WORD_END(1);
            return 1;
        }
        PF_WORD_START(lkl_pf_now_ns());
        host_wb_sleep(b, word);
        host_wb_leave(b, r);
    }
}

/* Missed-wake accounting of one wait (lkl_mw.h).  `how`: how the LAST sleep of the wait ended, WB_EXPIRED (its timer) or WB_SIGNALLED (a signal).  A wait that returns "changed"
 * right after its own timer expired found a word the producer had moved without the wake reaching the sleeper (no wake, or the wrong channel): a missed wake, delay = what the
 * wait slept; right after a signal ended the sleep: the same, counted as missed_sig.  A plain "timed out" return is remembered in *w for the waiter's own work check
 * (lkl_mw_found).  ret 3 (lkl_host_wait_ms_intr: a signal ended the wait) with the word already moved is a missed_sig as well.  w == NULL: not accounted. */
static int
mw_end(struct lkl_mw_w *w, u64 t0, int ret, int how, u32 val, const u32 *word)
{
    u64 now, dt;

    if (w == NULL)
        return ret;
    now = host_op_time();
    dt = now > t0 ? now - t0 : 0;
    w->to = 0;
    if (ret == 2) {
        lkl_mw_wait_done(w->site, dt, 1);
        w->to = 1;
        w->val = val;
        w->to_ns = dt;
    } else if (ret == 0 && how == WB_EXPIRED) {
        lkl_mw_wait_done(w->site, dt, 1);
        if (!w->nomiss)
            lkl_mw_missed(w->site, dt);
    } else {
        lkl_mw_wait_done(w->site, dt, 0);
        if (!w->nomiss && ((ret == 0 && how == WB_SIGNALLED) || (ret == 3 && H_LOAD(word) != val)))
            lkl_mw_missed_sig(w->site, dt);
    }
    return ret;
}

/* Like host_wait_ne with a timeout (ns).  0: *word != val; 1: DEAD; 2: timed out (the word still equals val).
 * ignore_dead: teardown waits (HALT/RESET run with the core already DEAD-flagged and must still be able to sleep): DEAD
 * neither interrupts the wait nor makes it return 1.  w: the accounting of this wait (NULL = none). */
static int
wait_ne_timed(u32 *word, u32 val, u64 timeout_ns, int ignore_dead, struct lkl_mw_w *w)
{
    struct host_wb *b;
    struct host_rec *r;
    u64 t0, deadline;
    int how = WB_SLEPT;
    PF_WORD_DECLARE;

    if (host_cold())                    /* no host layer: nothing can wake this wait.  0 changed, 1 (DEAD-like) for a plain wait, 2 for a teardown wait */
        return H_LOAD(word) != val ? 0 : (ignore_dead ? 2 : 1);
    b = host_wb_for(word);
    r = host_rec_self();
    t0 = host_op_time();
    deadline = t0 + timeout_ns;

    for (;;) {
        u64 now, left;
        long long sbt;

        host_wb_enter(b, r, word);
        if (H_LOAD(word) != val) {
            host_wb_leave(b, r);
            PF_WORD_END(0);
            return mw_end(w, t0, 0, how, val, word);
        }
        if (!ignore_dead && host_is_dead()) {
            host_wb_leave(b, r);
            PF_WORD_END(1);
            return mw_end(w, t0, 1, WB_SLEPT, val, word);
        }
        now = host_op_time();
        if (now >= deadline) {
            host_wb_leave(b, r);
            PF_WORD_END(2);
            return mw_end(w, t0, 2, WB_SLEPT, val, word);
        }
        left = deadline - now;
        if (left > (1ull << 40))                        /* ~18 min per sleep is plenty; the loop re-arms */
            left = 1ull << 40;
        /* ns -> sbintime (2^-32 s): left * 2^32 / 1e9, at least one unit */
        sbt = (long long)(((left / 1000000000u) << 32) + (((left % 1000000000u) << 32) / 1000000000u));
        if (sbt == 0)
            sbt = 1;
        PF_WORD_START(now);
        how = wb_sleep(b, word, sbt WB_PF_ARG(1));
        host_wb_leave(b, r);                            /* the loop re-tests the word and the deadline */
    }
}

int
host_wait_ne_timed(u32 *word, u32 val, u64 timeout_ns)
{
    return wait_ne_timed(word, val, timeout_ns, 0, NULL);
}

/* DEAD-agnostic: teardown joins must really wait (a DEAD core wakes its threads so they unwind; the joiner waits for that). */
int
host_wait_ne_timed_teardown(u32 *word, u32 val, u64 timeout_ns)
{
    return wait_ne_timed(word, val, timeout_ns, 1, NULL);
}

static void
wake_rec(struct host_rec *r, void *unused)
{
    const void *chan = H_LOAD(&r->waiting);

    (void)unused;
    if (chan != NULL) {
        /* r->wchan (set by the sleeper under this bucket before it sleeps) is the channel it really waits on: the sem FIFO sleeps on its own record. */
        struct host_wb *b = host_wb_for(chan);
        const void *target;

        host_wb_lock(b);
        target = H_LOAD(&r->wchan);
        if (target == NULL)
            target = chan;
#if defined(LKL_PF) && LKL_PF
        pf_wait_wake(b->pf_waiters, target, 2);
#endif
        HK(wakeup)(target);
        host_wb_unlock(b);
    }
}

void
host_wake_dead_sleepers(void)
{
    host_rec_for_each(wake_rec, NULL);
}

/* ---- public wrappers (lkl_host.h) -------------------------------------------------- */

/* Interruptible wait for CONTROL threads (lklctl ops waiting for the CPU lease): like lkl_host_wait_ms but the sleep is PCATCH whatever thread it
 * is, and a signal ends it: 3.  0: *word != val; 1: DEAD; 2: timed out.  No lkl_vec_sleep_interrupted(): a control thread is not an endpoint.
 * w: the accounting of this wait (NULL = none). */
static int
wait_ms_intr(struct lkl_mw_w *w, lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms)
{
    struct host_wb *b;
    struct host_rec *r;
    u64 t0, deadline;
    int how = WB_SLEPT;
    PF_WORD_DECLARE;

    if (host_cold())                    /* no host layer (see host_cold): nothing can wake this wait, so it must not start */
        return H_LOAD(word) != val ? 0 : 1;
    b = host_wb_for(word);
    r = host_rec_find(host_curthread());
    t0 = host_op_time();
    deadline = t0 + (u64)timeout_ms * 1000000ull;

    for (;;) {
        u64 now, left;
        long long sbt;
        int err;
#if defined(LKL_PF) && LKL_PF
        struct pf_wb_wait pf_wait;
        int target;
#endif

        host_wb_enter(b, r, word);
        if (H_LOAD(word) != val) {
            host_wb_leave(b, r);
            PF_WORD_END(0);
            return mw_end(w, t0, 0, how, val, word);
        }
        if (host_is_dead()) {
            host_wb_leave(b, r);
            PF_WORD_END(1);
            return mw_end(w, t0, 1, WB_SLEPT, val, word);
        }
        now = host_op_time();
        if (now >= deadline) {
            host_wb_leave(b, r);
            PF_WORD_END(2);
            return mw_end(w, t0, 2, WB_SLEPT, val, word);
        }
        left = deadline - now;
        if (left > (1ull << 40))
            left = 1ull << 40;
        sbt = (long long)(((left / 1000000000u) << 32) + (((left % 1000000000u) << 32) / 1000000000u));
        if (sbt == 0)
            sbt = 1;
        H_ADD(&wb_nwaiters, 1);
        PF_WORD_START(now);
#if defined(LKL_PF) && LKL_PF
        target = lkl_pf_current_target();
        if (target)
            pf_wb_wait_link(&pf_wait, &b->pf_waiters, word);
#endif
        err = HK(_sleep)(word, b->mtx, (int)host_kabi->k_PCATCH, "lklwait", sbt, 0, 0);
        H_SUB(&wb_nwaiters, 1);
#if defined(LKL_PF) && LKL_PF
        if (target) {
            pf_wb_wait_unlink(&pf_wait);
            pf_host_wait_span(PF_HOST_SLEEP, now, word, (u32)err, (uintptr_t)b->mtx);
        }
#endif
        host_wb_leave(b, r);
        if (err == 4 || err == -1) {    /* EINTR / ERESTART: a signal is pending for this thread */
            PF_WORD_END(3);
            return mw_end(w, t0, 3, WB_SLEPT, val, word);
        }
        how = err == 35 ? WB_EXPIRED : WB_SLEPT;        /* EWOULDBLOCK: the timer expired */
    }
}

int
lkl_host_wait_ms_intr(lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms)
{
    struct lkl_mw_w w = LKL_MW_W_QUIET(LKL_MW_SITE("host.wait_ms_intr"));

    return wait_ms_intr(LKL_TARGET_PROF_MW ? &w : NULL, word, val, timeout_ms);
}

int
lkl_mw_wait_ms_intr(struct lkl_mw_w *w, lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms)
{
    return wait_ms_intr(LKL_TARGET_PROF_MW ? w : NULL, word, val, timeout_ms);
}

void
lkl_host_ctl_budget_set(lkl_u32 ms)
{
    struct host_rec *r = host_cold() ? NULL : host_rec_self();

    if (r != NULL)
        H_STORE(&r->ctl_budget_ms, ms);
}

lkl_u32
lkl_host_ctl_budget(void)
{
    struct host_rec *r = host_cold() ? NULL : host_rec_find(host_curthread());      /* lock-free: called from the lease slow path of any thread */

    return r != NULL ? H_LOAD(&r->ctl_budget_ms) : 0;
}

/* The plain waits account into one catch-all site each (lkl_mw.h: LKL_MW_W_QUIET): a caller that does not name its site still shows its waits and timeouts, but
 * no producer is known, so no missed wake is claimed for it.  Named sites use lkl_mw_wait_ms* below. */
int
lkl_host_wait_ms(lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms)
{
    struct lkl_mw_w w = LKL_MW_W_QUIET(LKL_MW_SITE("host.wait_ms"));

    return wait_ne_timed(word, val, (u64)timeout_ms * 1000000ull, 0, LKL_TARGET_PROF_MW ? &w : NULL);
}

int
lkl_host_wait_ms_teardown(lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms)
{
    struct lkl_mw_w w = LKL_MW_W_QUIET(LKL_MW_SITE("host.wait_ms_teardown"));

    return wait_ne_timed(word, val, (u64)timeout_ms * 1000000ull, 1, LKL_TARGET_PROF_MW ? &w : NULL);
}

int
lkl_mw_wait_ms(struct lkl_mw_w *w, lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms)
{
    return wait_ne_timed(word, val, (u64)timeout_ms * 1000000ull, 0, LKL_TARGET_PROF_MW ? w : NULL);
}

int
lkl_mw_wait_ms_teardown(struct lkl_mw_w *w, lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms)
{
    return wait_ne_timed(word, val, (u64)timeout_ms * 1000000ull, 1, LKL_TARGET_PROF_MW ? w : NULL);
}

void
lkl_host_wake(const void *word)
{
    host_wake_all(word);
}

void
lkl_host_wake_one(const void *word)
{
    host_wake_one(word);
}
