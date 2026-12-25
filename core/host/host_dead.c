/*
 * host_dead.c - DEAD state, entry frames and the unwind (plan 5, containment).
 *
 * lkl_bug() and the panic host op never call FreeBSD panic().  They set DEAD
 * (first caller wins), wake every LKL sleeper (host_wake_dead_sleepers) and
 * unwind the calling thread to its innermost entry frame
 * (lkl_host_entry_run).  Sleepers wake, see DEAD and unwind the same way.
 * LKL kthreads have an entry frame in their trampoline (host_thread.c) and
 * finish with kthread_exit.  A thread with no unwind target cannot be
 * recovered: it parks forever and is counted (stats.nparked); unload is refused.
 *
 * Core-owned locks need no explicit force-release: host mutexes/semaphores are
 * words in LKL memory, waiters leave on DEAD, and RESET restores .data/.bss.
 */
#include "host_internal.h"
#include "lkl_mw.h"

extern void lkl_cpu_dead_mark(void (*unwind)(void));      /* kernel irq.c: publish DEAD + the unwind callback to the kernel's check points */
extern void lkl_cpu_dead_clear(void);
extern _Bool lkl_cpu_held_by_self(void);
#ifdef LKL_SMP
extern void lkl_cpu_dead_release(void);  /* close admission and retire the caller's token/control reservation, if any */
#endif

u32 host_dead_flag;
static u32 dead_reason;
static u64 dead_unwinds, dead_unwind_blocked;
static u32 park_word;
static u32 nparked;
#ifndef LKL_SMP
static u32 linux_stopped;               /* the sole token holder unwound (see dead_wait_linux_quiet) */
#endif
static u32 draining;                     /* a lkl_host_entry_drain is waiting: every leaving entry wakes it */
static u32 drain_gen;                    /* the word it sleeps on: moves with every entry that leaves while `draining` is set */

int
host_dead_init(void)
{
    /* A fresh core is never born DEAD: the previous life's state must not leak into this one.  fini clears it, but a DEAD raised while the host was down (a late
     * thread of the previous life), or a fini that stopped half-way, leaves the flag set, and every join / wait of the new core would then think the core is dead. */
    lkl_host_dead_clear();
    H_STORE(&dead_unwinds, 0);
    H_STORE(&dead_unwind_blocked, 0);
    return 0;
}

void
host_dead_fini(void)
{
    /* Parked threads (no unwind target) stay parked; the core refuses unload
     * while stats.nparked != 0. */
}

int
lkl_host_is_dead(void)
{
    return host_is_dead();
}

lkl_u32
lkl_host_dead_reason(void)
{
    return host_is_dead() ? H_LOAD(&dead_reason) : 0;
}

/*
 * The kernel's DEAD check points call this on any token holder. Returns only when the unwind is not allowed here.
 * Never prints and never allocates: it can run anywhere in Linux code, with spinlocks held.
 */
static void
dead_owner_unwind(void)
{
    struct host_rec *r = host_rec_find(host_curthread());
    int (*safe)(void) = host_ki != NULL ? host_ki->thread_unwind_safe : NULL;

    if (r == NULL || r->entry == NULL || r->unwind_inhibit != 0 || safe == NULL || !safe()) {
#ifndef LKL_SMP
        if (H_ADD(&dead_unwind_blocked, 1) == 0)       /* first refusal only: the snapshot counters read zeros once DEAD */
            lkl_host_log_write("lkl: dead unwind refused (no entry frame / lock held / critical section)\n", 73);
#else
        H_ADD(&dead_unwind_blocked, 1);
#endif
        return;
    }
#ifndef LKL_SMP
    if (H_ADD(&dead_unwinds, 1) == 0)
        lkl_host_log_write("lkl: dead unwind of the lease owner\n", 36);
#else
    H_ADD(&dead_unwinds, 1);
#endif
    host_dead_unwind();
}

void
lkl_host_unwind_inhibit(int delta)
{
    struct host_rec *r;

    if (host_cold())
        return;
    r = host_rec_self();
    if (r != NULL)
        r->unwind_inhibit += (u32)delta;
}

#ifdef LKL_HOST_TEST
/* tests: the calling thread's record is released with an inhibit count and a ctl budget set, then acquired again (the record of a finished thread is reused by the next
 * one): what the new owner sees.  0 = nothing leaked. */
unsigned
host_test_rec_reuse_leak(void)
{
    struct host_rec *r = host_rec_self();
    unsigned leaked;

    r->unwind_inhibit = 5;
    H_STORE(&r->ctl_budget_ms, 7);
    host_rec_release(r);
    r = host_rec_self();
    leaked = r->unwind_inhibit | H_LOAD(&r->ctl_budget_ms);
    return leaked;
}
#endif

#if LKL_CORE_TEST
void
lkl_host_test_critical(int enter)             /* test op only: a FreeBSD critical section around a spin, the thread_unwind_safe() refusal case */
{
    if (enter)
        HK(critical_enter)();
    else
        HK(critical_exit)();
}
#endif

void
lkl_host_dead_unwind_counts(lkl_u64 *unwinds, lkl_u64 *blocked)
{
    *unwinds = H_LOAD(&dead_unwinds);
    *blocked = H_LOAD(&dead_unwind_blocked);
}

void
lkl_host_dead_nounwind(lkl_u32 reason)
{
    u32 zero = 0;

    if (h_cas32(&host_dead_flag, &zero, 1)) {
        H_STORE(&dead_reason, reason);
        /* Publish Linux check points before waking hundreds of sleepers:
         * the DEAD wake walk must not postpone a token owner's unwind. */
        lkl_cpu_dead_mark(dead_owner_unwind);
        host_wake_dead_sleepers();
    }
}

void
lkl_host_dead_clear(void)
{
    H_STORE(&dead_reason, 0);
    H_STORE(&host_dead_flag, 0);
#ifndef LKL_SMP
    H_STORE(&linux_stopped, 0);
#endif
    lkl_cpu_dead_clear();
}

u32
host_nparked(void)
{
    return H_LOAD(&nparked);
}

void
host_unwind_to(struct host_rec *r, int val)
{
    struct lkl_host_entry *e = r->entry;

    host_hlocks_release_owned(r->td);           /* a thread unwound out of an hlock section must not leave the lock owned by a dying thread */
    host_longjmp(&e->jb, val);
}

/*
 * Linux structures can point into the stack of a thread unwinding on DEAD. Each SMP token holder stops and abandons its own token,
 * but nobody may unwind until all tokens are free and admission is closed. If any token cannot stop in time, keep the stack intact.
 * On UP the dying owner can skip the wait: no other host thread will run Linux while it retains the only token.
 */
int lkl_cpu_quiesce_try(void);                /* close admission; 0 once every token is free */
void lkl_cpu_quiesce_arm(void (*notify)(void));
#ifdef LKL_SMP
int lkl_cpu_quiesce_confirm(void);            /* verify under the admission lock without unwinding on DEAD */
#endif
#ifdef LKL_HOST_TEST
u32 host_test_dead_quiet_ms = 2000;           /* tests/core_host_ops_host.c shortens the bound */
#define DEAD_QUIET_MS host_test_dead_quiet_ms
#else
#define DEAD_QUIET_MS 2000u
#endif
/*
 * Event-driven wait for Linux to stop: the kernel calls quiet_notify() as tokens are freed during quiesce; the waiter
 * re-checks on every wake and otherwise sleeps in 50 ms timed slices that only bound the total wait (teardown-safe: DEAD does not interrupt them).
 * confirm (optional, run in the caller's frame) is the stricter check HALT takes under cpu.lock.  0, or -EBUSY when Linux did not stop in time.
 */
static u32 quiet_word;

static void
quiet_notify(void)
{
    H_ADD(&quiet_word, 1);
    host_wake_all(&quiet_word);
}

int
lkl_host_wait_linux_quiet(lkl_u32 timeout_ms, int (*confirm)(void *), void *carg, int *last)
{
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("host.linux_quiet"));
    lkl_u64 deadline = lkl_core_host_ops.time() + (lkl_u64)timeout_ms * 1000000ull;
    int r;

    lkl_cpu_quiesce_arm(quiet_notify);
    for (;;) {
        u32 seen = H_LOAD(&quiet_word);
        lkl_u64 now;
        lkl_u32 left;

        r = lkl_cpu_quiesce_try();
        if (r == 0)
            lkl_mw_found(&mw, &quiet_word);     /* Linux stopped after a timed-out slice and nothing moved the word: the kernel freed the lease without quiet_notify */
        if (r == 0 && confirm != NULL)
            r = confirm(carg);
        now = lkl_core_host_ops.time();
        if (r == 0 || now >= deadline)
            break;
        left = (lkl_u32)((deadline - now + 999999ull) / 1000000ull);
        (void)lkl_mw_wait_ms_teardown(&mw, &quiet_word, seen,
                                      left < 50 ? left : 50);
    }
    if (last != NULL)
        *last = r;
    return r == 0 ? 0 : -16;                  /* -EBUSY */
}

#ifdef LKL_SMP
static int
dead_quiet_confirm(void *unused)
{
    (void)unused;
    return lkl_cpu_quiesce_confirm();
}
#endif

static int
dead_wait_linux_quiet(void)
{
#ifdef LKL_SMP
    lkl_cpu_dead_release();             /* a caller between bind and unbind may have only a control reservation */
    return lkl_host_wait_linux_quiet(DEAD_QUIET_MS, dead_quiet_confirm, NULL, NULL);
#else
    if (lkl_cpu_held_by_self()) {
        H_STORE(&linux_stopped, 1);
        return 0;
    }
    if (!H_LOAD(&linux_stopped))
        (void)lkl_host_wait_linux_quiet(DEAD_QUIET_MS, NULL, NULL, NULL);
    return 0;
#endif
}

void
host_dead_unwind(void)
{
    struct host_rec *r = host_rec_find(host_curthread());
    struct host_wb *b;
    int quiet = dead_wait_linux_quiet();

    if (quiet == 0 && r != NULL && r->entry != NULL)
        host_unwind_to(r, LKL_HOST_ENTRY_DEAD);
    /* No safe unwind target, or a token has not stopped: retain the stack and park for good.
     * nparked prevents unload. Deliberately not woken by DEAD. */
    if (r != NULL)
        H_OR(&r->flags, HOST_REC_PARKED);            /* named in lkl_host_threads_dump */
    H_ADD(&nparked, 1);
    b = host_wb_for(&park_word);
    for (;;) {
        host_wb_enter(b, NULL, &park_word);
        host_wb_sleep(b, &park_word);
        host_wb_leave(b, NULL);
    }
}

void
lkl_host_dead(lkl_u32 reason)
{
    lkl_host_dead_nounwind(reason);
    host_dead_unwind();
    __builtin_unreachable();
}

/* The non-kthread entry frames currently open (endpoint / ctl threads inside LKL) are counted per thread: every system call opens and closes one, and one count
 * for all threads would bounce between the CPUs twice per call. */
static void
entries_add(struct host_rec *r, void *sum)
{
    *(u32 *)sum += H_LOAD(&r->open_entries);
}

lkl_u32
lkl_host_entries_open(void)
{
    u32 n = 0;

    host_rec_for_each(entries_add, &n);
    return n;
}

static void
entry_left(struct host_rec *r, int counted)
{
    /* The drainer counts the open entries again on every wake, so a leaving entry wakes it whatever the count falls to (waking only the last one out left a drain
     * with keep > 0, the caller inside its own entry, asleep until its 100 ms timed slice every time another entry left).  draining is set, and drain_gen read,
     * before the drainer counts: either it counts this decrement, or this entry sees the flag and moves the word it is about to sleep on. */
    if (counted) {
        (void)H_SUB(&r->open_entries, 1);
        if (H_LOAD(&draining)) {
            H_ADD(&drain_gen, 1);
            host_wake_all(&drain_gen);
        }
    }
}

int
lkl_host_entry_run(struct lkl_host_entry *e, void (*fn)(void *), void *arg)
{
    struct host_rec *volatile r = host_rec_self();
    void *td = host_curthread();
    int val;

    int counted;
#ifdef LKL_SMP
    void *saved_emuldata = NULL;
    int scoped;
#endif

    if (r == NULL)
        return LKL_HOST_ENTRY_DEAD;
    /* Entries of LKL kthreads are accounted by the thread layer; everything else (endpoint threads, ctl callers) is counted so
     * teardown can wait for the last of them to leave LKL before it frees host objects (lkl_host_entry_drain). */
    counted = (H_LOAD(&r->flags) & HOST_REC_KTHREAD) == 0;
    if (counted)
        H_ADD(&r->open_entries, 1);
    e->prev = r->entry;
#ifdef LKL_SMP
    scoped = counted && e->prev == NULL && r->endpoint_current == NULL;
    if (scoped) {
        saved_emuldata = *host_td_emuldata(td);
        *host_td_emuldata(td) = &r->current;
        host_current_shadow_set(r, &r->current);
    }
#endif
    val = host_setjmp(&e->jb);
    if (val == 0) {
        r->entry = e;
        e->onfault_prev = lkl_fault_arm(td);
        fn(arg);
    }
    /* Normal return and DEAD/EXIT restore the native caller before unpinning. */
    lkl_fault_restore(td, e->onfault_prev);
    r->entry = e->prev;
#ifdef LKL_SMP
    if (scoped) {
        r->current.ti = NULL;
        *host_td_emuldata(td) = saved_emuldata;
        host_current_shadow_set(r, NULL);
    }
#endif
    entry_left(r, counted);
    return val == 0 ? LKL_HOST_ENTRY_NORMAL : val;
}

/* Wait until at most `keep` counted entries are open (the caller's own, if it is inside one).  DEAD does not interrupt it:
 * DEAD is what makes the sleepers inside LKL unwind.  0, or LKL_EBUSY after timeout_ms.  One drainer at a time (it publishes `draining` for entry_left). */
int
lkl_host_entry_drain(lkl_u32 keep, lkl_u32 timeout_ms)
{
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("host.entry_drain"));
    lkl_u64 deadline;
    lkl_u32 gen;
    int rc = 0;

    /* INIT/PREPARE can drain before the host imports (including the clock)
     * exist. No entry may be open while the host layer is cold. */
    if (host_cold())
        return lkl_host_entries_open() <= keep ? 0 : LKL_EBUSY;
    deadline = lkl_core_host_ops.time() + (lkl_u64)timeout_ms * 1000000ull;

    H_STORE(&draining, 1);                      /* before the first count: either it has a leaver's decrement or its entry_left sees the flag */
    while (gen = H_LOAD(&drain_gen), lkl_host_entries_open() > keep) {
        lkl_u64 now = lkl_core_host_ops.time();
        lkl_u32 left = now < deadline ?
            (lkl_u32)((deadline - now + 999999ull) / 1000000ull) : 0;

        if (!left) {
            rc = LKL_EBUSY;
            break;
        }
        (void)lkl_mw_wait_ms_teardown(&mw, &drain_gen, gen,
                                      left < 100 ? left : 100);
    }
    H_STORE(&draining, 0);
    return rc;
}
