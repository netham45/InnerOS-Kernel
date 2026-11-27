/*
 * Host test of kernel/arch/lkl/kernel/ext_user/uaccess_fair.h: the REAL helpers compiled against an rwsem simulator and a cooperative single-CPU
 * scheduler, reproducing the slot3 livelock (a futex_wait_setup-shaped retry loop holding the only CPU while a writer is queued on mmap_lock).
 *
 * rwsem rules reproduced from kernel/locking/rwsem.c (6.12): trylock fails when any of WRITER_LOCKED|WAITERS|HANDOFF|READFAIL is set
 * (RWSEM_READ_FAILED_MASK); a blocking reader STEALS the lock unless it is write-held or in HANDOFF (no sleep, even with waiters queued); the last
 * reader's unlock wakes the front waiter (RUNNABLE, it does not get the lock); rwsem_try_write_lock() lets any woken writer take a FREE lock (not only
 * the first waiter), so a write-lock "barrier" steals too.  A runnable writer needs the CPU: it runs only when the lease holder sleeps (blocks in
 * mmap_read_lock).  count: bit0 WRITER_LOCKED (sim_wbit: moved by the layout mutant), bit1 WAITERS, bit2 HANDOFF, bits 8+ readers, top bit READFAIL.
 * Build with -DCONFIG_SMP=1 (or PREEMPT/PREEMPT_DYNAMIC/PREEMPT_RT/PER_VMA_LOCK) must FAIL to compile: the build-time mutants (see the .py).
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#define READ_ONCE(x) (*(volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v) (*(volatile __typeof__(x) *)&(x) = (v))
#define EFAULT 14
#define EINVAL 22
#define NULL ((void *)0)
typedef unsigned long long u64;

#ifndef CONFIG_SMP
#define CONFIG_SMP 0
#endif
#ifndef CONFIG_PREEMPT
#define CONFIG_PREEMPT 0
#endif
#ifndef CONFIG_PREEMPT_DYNAMIC
#define CONFIG_PREEMPT_DYNAMIC 0
#endif
#ifndef CONFIG_PREEMPT_RT
#define CONFIG_PREEMPT_RT 0
#endif
#ifndef CONFIG_PER_VMA_LOCK
#define CONFIG_PER_VMA_LOCK 0
#endif
#define IS_ENABLED(x) (x)
#define BUILD_BUG_ON(c) _Static_assert(!(c), "BUILD_BUG_ON: " #c)

static struct { unsigned long nvcsw, nivcsw; } g_current, *current = &g_current;

static long sim_wbit = 1;                  /* the layout the simulated rwsem really uses (mutant: moved) */
#define W_LOCKED sim_wbit
#define W_WAITERS 2L
#define W_HANDOFF 4L
#define READER 0x100L
#define READFAIL (1L << 62)
#define READERS_MASK (~0xffL & ~READFAIL)

struct mm_struct {
    struct { long count; } mmap_lock;
    bool waiter_runnable;                  /* the queued writer was woken by an unlock and only needs the CPU */
    bool writer_sleeps_holding_lock;       /* after taking the lock it sleeps once before releasing (I/O) */
    int writer_state;                      /* 0 queued, 1 holds the lock asleep, 2 done */
    bool page_present;                     /* the writer's operation makes the page present (the retry then succeeds) */
    bool other_reader;                     /* another task holds one read lock and releases it when we sleep */
    bool owner_is_me;                      /* the write holder is the CALLING task (same-task case) */
};
#define atomic_long_read(p) (*(volatile long *)(p))

static int g_blocked, g_locks, g_unlocks;
static bool g_deadlock;
static struct mm_struct init_mm;

static void others_run(struct mm_struct *mm)                    /* the lease holder slept: every other task runs */
{
    if (mm->other_reader) {
        mm->other_reader = false;
        mm->mmap_lock.count -= READER;
        if (!(mm->mmap_lock.count & READERS_MASK) && (mm->mmap_lock.count & W_WAITERS))
            mm->waiter_runnable = true;
    }
    if (mm->writer_state == 2 || !mm->waiter_runnable)
        return;
    if (mm->writer_state == 0) {
        if (mm->mmap_lock.count & (W_LOCKED | READERS_MASK))
            return;                                              /* lock busy: sleeps again */
        mm->mmap_lock.count = W_LOCKED;                          /* dequeued, WAITERS/HANDOFF cleared (singular list) */
        mm->writer_state = 1;
        if (mm->writer_sleeps_holding_lock)
            return;
    }
    mm->page_present = true;
    mm->mmap_lock.count = 0;
    mm->writer_state = 2;
}

/* ---- the kernel names uaccess_fair.h uses ---- */
static bool mmap_read_trylock(struct mm_struct *mm)
{
    if (mm->mmap_lock.count & (W_LOCKED | W_WAITERS | W_HANDOFF | READFAIL))   /* RWSEM_READ_FAILED_MASK */
        return false;
    mm->mmap_lock.count += READER;
    g_locks++;
    return true;
}
static void mmap_read_lock(struct mm_struct *mm)
{
    for (int spin = 0; mm->mmap_lock.count & (W_LOCKED | W_HANDOFF); spin++) {   /* write-held or HANDOFF: no steal, really blocks */
        if (mm->owner_is_me && (mm->mmap_lock.count & W_LOCKED)) { g_deadlock = true; return; }   /* would block on itself for ever */
        g_blocked++;
        others_run(mm);
        if (spin > 1000) { g_deadlock = true; return; }
    }
    mm->mmap_lock.count += READER;                               /* free or only waiters queued: STEAL, no sleep */
    g_locks++;
}
static void mmap_read_unlock(struct mm_struct *mm)
{
    mm->mmap_lock.count -= READER;
    g_unlocks++;
    if (!(mm->mmap_lock.count & READERS_MASK) && (mm->mmap_lock.count & W_WAITERS))
        mm->waiter_runnable = true;                              /* rwsem_wake(): the front waiter becomes runnable */
}
static void mmap_write_lock(struct mm_struct *mm)                /* rwsem_try_write_lock: a FREE lock is taken at once even past queued waiters */
{
    while (mm->mmap_lock.count & (W_LOCKED | READERS_MASK)) { g_blocked++; others_run(mm); }
    mm->mmap_lock.count |= W_LOCKED;
}
static void mmap_write_unlock(struct mm_struct *mm)
{
    mm->mmap_lock.count &= ~W_LOCKED;
    if (mm->mmap_lock.count & W_WAITERS)
        mm->waiter_runnable = true;
}

#include "../kernel/arch/lkl/kernel/ext_user/uaccess_fair.h"

/* The caller shape (futex_wait_setup / generic_perform_write): atomic access = (atomic lock step, page present?); on failure a sleeping fault-in
 * (a cache hit: no lock of its own, only the barrier) and retry.  `new_atomic`: the v16.1 lock step, else v16.0's bare trylock.  Returns the iteration
 * that succeeded, or -1 after `limit` iterations (livelock). */
typedef void (*barrier_fn)(struct mm_struct *, struct mm_struct **);
static int retry_loop(struct mm_struct *mm, struct mm_struct **slot, int limit, bool new_atomic, barrier_fn barrier)
{
    for (int i = 1; i <= limit; i++) {
        bool locked = false, ok = false;
        unsigned long stamp = 0;

        if (new_atomic) {
            if (lkl_ext_user_atomic_lock(mm, &locked, &stamp) == 0) {
                ok = mm->page_present;
                lkl_ext_user_atomic_unlock(mm, locked, stamp);
                if (ok) return i;
            }
        } else if (mmap_read_trylock(mm)) {
            ok = mm->page_present;
            mmap_read_unlock(mm);
            if (ok) return i;
        }
        lkl_ext_user_note_atomic_miss(slot, mm);
        barrier(mm, slot);
        if (g_deadlock) return -2;
    }
    return -1;
}

static void barrier_v160(struct mm_struct *mm, struct mm_struct **slot)   /* v16.0: read lock + unlock (a steal against a queued writer: a no-op) */
{
    if (likely(READ_ONCE(*slot) != mm)) return;
    WRITE_ONCE(*slot, NULL);
    mmap_read_lock(mm);
    mmap_read_unlock(mm);
}
static void barrier_writelock(struct mm_struct *mm, struct mm_struct **slot)   /* the write-lock idea: steals a free lock past the queued writer too */
{
    if (likely(READ_ONCE(*slot) != mm)) return;
    WRITE_ONCE(*slot, NULL);
    mmap_write_lock(mm);
    mmap_write_unlock(mm);
}
static void barrier_new(struct mm_struct *mm, struct mm_struct **slot) { lkl_ext_user_atomic_miss_barrier_task(mm, slot); }

static int g_failed, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { g_failed++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static void setup(struct mm_struct *mm, long count, bool woken, bool sleeps_holding)
{
    memset(mm, 0, sizeof(*mm));
    mm->mmap_lock.count = count;
    mm->waiter_runnable = woken;
    mm->writer_sleeps_holding_lock = sleeps_holding;
    g_blocked = g_locks = g_unlocks = 0;
    g_deadlock = false;
}

int main(void)
{
    struct mm_struct mm, mm_b;
    struct mm_struct *slot = NULL;
    int r;
    const int LIMIT = 100000;

    lkl_ext_user_lockless_ok = true;                              /* as after a passing boot self-test */

    /* 1. the slot3 state: a writer (mprotect) queued behind an earlier reader, woken, waiting for the CPU; the lock itself is free (count 0x2) */
    for (int variant = 0; variant < 2; variant++) {
        bool woken = variant == 0;                                /* variant 1: still asleep (woken by the barrier's own unlock) */
        const char *what = woken ? "woken writer" : "asleep writer";

        setup(&mm, W_WAITERS, woken, false); mm.page_present = true; slot = NULL;
        r = retry_loop(&mm, &slot, LIMIT, false, barrier_v160);
        CHECK(r == -1);
        printf("v16.0 (trylock + read-lock barrier), %s: %s\n", what, r == -1 ? "LIVELOCK (the bug reproduced)" : "completed");

        setup(&mm, W_WAITERS, woken, false); mm.page_present = true; slot = NULL;
        r = retry_loop(&mm, &slot, LIMIT, false, barrier_writelock);
        CHECK(r == -1);                                           /* a write-lock barrier steals a free lock too: no help */
        printf("write-lock barrier,                  %s: %s\n", what, r == -1 ? "LIVELOCK (a woken writer steals a free lock: not a barrier)" : "completed");

        setup(&mm, W_WAITERS, woken, false); mm.page_present = true; slot = NULL;
        g_current.nvcsw = g_current.nivcsw = 0; lkl_ext_user_lockless_maps = lkl_ext_user_lockless_violations = 0;
        r = retry_loop(&mm, &slot, LIMIT, true, barrier_new);
        CHECK(r == 1 && slot == NULL && g_blocked == 0);          /* v16.1: the atomic access proceeds lockless past the merely queued writer */
        CHECK(mm.mmap_lock.count == W_WAITERS);                   /* and leaves the lock exactly as it was (no reader count leaked) */
        CHECK(g_locks == g_unlocks && lkl_ext_user_lockless_maps == 1 && lkl_ext_user_lockless_violations == 0);
        printf("v16.1 (lockless atomic when not write-held), %s: completed at iteration %d, no sleep, lock untouched\n", what, r);
    }

    /* 2. the writer takes the lock and sleeps holding it (I/O): the atomic access must FAIL, the barrier's read lock blocks behind the holder and the
     * lease is handed on; the retry then succeeds */
    setup(&mm, W_LOCKED, true, true); mm.writer_state = 1; slot = NULL;
    r = retry_loop(&mm, &slot, LIMIT, true, barrier_new);
    CHECK(r == 2);                                                /* iteration 1: write-held -> EFAULT; barrier blocks; iteration 2 ok */
    CHECK(g_blocked >= 1 && mm.writer_state == 2 && g_locks == g_unlocks);
    printf("v16.1, writer asleep holding the lock: completed at iteration %d after %d blocked wait(s)\n", r, g_blocked);

    /* 3. readers hold the lock and a writer waits (count readers+WAITERS): trylock fails, not write-held -> lockless, lock untouched */
    setup(&mm, W_WAITERS | READER * 2, false, false); mm.page_present = true; slot = NULL;
    r = retry_loop(&mm, &slot, LIMIT, true, barrier_new);
    CHECK(r == 1 && mm.mmap_lock.count == (W_WAITERS | READER * 2) && g_locks == g_unlocks);

    /* 4. uncontended: trylock succeeds, the helper reports locked and the caller releases it; no barrier cost, no lockless window */
    setup(&mm, 0, false, false); mm.page_present = true; slot = NULL;
    lkl_ext_user_lockless_maps = 0;
    r = retry_loop(&mm, &slot, LIMIT, true, barrier_new);
    CHECK(r == 1 && mm.mmap_lock.count == 0 && g_blocked == 0 && lkl_ext_user_lockless_maps == 0);
    {
        bool locked = false;
        unsigned long stamp = 0;

        setup(&mm, 0, false, false);
        CHECK(lkl_ext_user_atomic_lock(&mm, &locked, &stamp) == 0 && locked && mm.mmap_lock.count == READER);
        lkl_ext_user_atomic_unlock(&mm, locked, stamp);
        CHECK(mm.mmap_lock.count == 0);
        setup(&mm, W_LOCKED, false, false);
        CHECK(lkl_ext_user_atomic_lock(&mm, &locked, &stamp) == -EFAULT);
    }

    /* 5a. munmap downgrade in progress: one reader (the downgraded writer), WRITER bit clear, a second writer queued: lockless, no sleep */
    {
        bool locked = true;
        unsigned long stamp = 0;

        setup(&mm, READER | W_WAITERS, false, false);
        CHECK(lkl_ext_user_atomic_lock(&mm, &locked, &stamp) == 0 && !locked && g_blocked == 0 && mm.mmap_lock.count == (READER | W_WAITERS));
        lkl_ext_user_atomic_unlock(&mm, locked, stamp);
        CHECK(mm.mmap_lock.count == (READER | W_WAITERS) && g_unlocks == 0);
    }

    /* 5b. HANDOFF set by a starved writer while another task holds a read lock: the atomic access runs lockless, but the page it needs is only made
     * present by that writer: the barrier's blocking read lock MUST sleep (no steal past HANDOFF), the other reader leaves, the writer runs, the
     * retried atomic access succeeds: the starvation case does not livelock */
    setup(&mm, READER | W_WAITERS | W_HANDOFF, false, false); mm.other_reader = true; slot = NULL;
    mm.waiter_runnable = true;                                    /* the writer is queued and will run once the reader is gone */
    r = retry_loop(&mm, &slot, LIMIT, true, barrier_new);
    CHECK(r == 2 && g_blocked >= 1 && mm.writer_state == 2 && !g_deadlock && g_locks == g_unlocks);
    printf("v16.1, HANDOFF writer behind another reader: completed at iteration %d after %d blocked wait(s)\n", r, g_blocked);

    /* 5c. READFAIL top bit set, no writer: lockless proceeds */
    {
        bool locked = true;
        unsigned long stamp = 0;

        setup(&mm, READFAIL, false, false);
        CHECK(lkl_ext_user_atomic_lock(&mm, &locked, &stamp) == 0 && !locked);
    }

    /* 5d. same-task write-held (PRE-EXISTING, change deliberately if the barrier ever learns to skip an owned lock): the task itself holds the write
     * lock; the atomic access fails with -EFAULT, and with the miss recorded the barrier's mmap_read_lock would block on itself.  v16.0 does the same
     * (Linux's own fault path too: a caller must not take a user access with mmap_lock held for write). */
    setup(&mm, W_LOCKED, false, false); mm.owner_is_me = true; slot = NULL;
    r = retry_loop(&mm, &slot, 10, true, barrier_new);
    CHECK(r == -2 && g_deadlock);

    /* 5e. per-mm key: a miss on mm A, then a sleeping access on mm B takes no lock on B; a sleeping access on A takes one cycle and clears the key */
    setup(&mm, 0, false, false); setup(&mm_b, 0, false, false);
    slot = NULL;
    lkl_ext_user_note_atomic_miss(&slot, &mm);
    lkl_ext_user_atomic_miss_barrier_task(&mm_b, &slot);
    CHECK(slot == &mm && g_locks == 0);
    lkl_ext_user_atomic_miss_barrier_task(&mm, &slot);
    CHECK(slot == NULL && g_locks == 1 && g_unlocks == 1);
    lkl_ext_user_atomic_miss_barrier_task(&mm, &slot);            /* clear key: no lock round trip */
    CHECK(g_locks == 1);
    {
        /* a stale key on a task that now holds ANOTHER mm read-locked under a HANDOFF writer must not self-block: it is never consulted for mm B */
        struct mm_struct *task_slot = &mm;                        /* stale: mm A */

        setup(&mm_b, READER | W_WAITERS | W_HANDOFF, false, false);
        lkl_ext_user_atomic_miss_barrier_task(&mm_b, &task_slot);
        CHECK(g_blocked == 0 && !g_deadlock && g_locks == 0);
    }

    /* 5f. canary: a lockless window with a context switch inside counts a violation; without one it stays 0; a locked map never counts */
    {
        bool locked = true;
        unsigned long stamp = 0;

        lkl_ext_user_lockless_maps = lkl_ext_user_lockless_violations = 0;
        g_current.nvcsw = 10; g_current.nivcsw = 3;
        setup(&mm, W_WAITERS, false, false);
        CHECK(lkl_ext_user_atomic_lock(&mm, &locked, &stamp) == 0 && !locked);
        lkl_ext_user_atomic_unlock(&mm, locked, stamp);
        CHECK(lkl_ext_user_lockless_violations == 0 && lkl_ext_user_lockless_maps == 1);
        CHECK(lkl_ext_user_atomic_lock(&mm, &locked, &stamp) == 0 && !locked);
        g_current.nvcsw++;                                        /* a schedule() that switched, inside the window */
        lkl_ext_user_atomic_unlock(&mm, locked, stamp);
        CHECK(lkl_ext_user_lockless_violations == 1);
        CHECK(lkl_ext_user_atomic_lock(&mm, &locked, &stamp) == 0 && !locked);
        g_current.nivcsw++;                                       /* involuntary too */
        lkl_ext_user_atomic_unlock(&mm, locked, stamp);
        CHECK(lkl_ext_user_lockless_violations == 2);
        setup(&mm, 0, false, false);
        CHECK(lkl_ext_user_atomic_lock(&mm, &locked, &stamp) == 0 && locked);
        g_current.nvcsw++;                                        /* a locked map may sleep: no count */
        lkl_ext_user_atomic_unlock(&mm, locked, stamp);
        CHECK(lkl_ext_user_lockless_violations == 2);
    }

    /* 5g. boot self-test: passes on the real layout and enables the lockless branch; fails (and keeps it off, the atomic access then fails as v16.0
     * did) when the simulated layout moved the writer bit */
    lkl_ext_user_lockless_ok = false;
    setup(&init_mm, 0, false, false);
    CHECK(lkl_ext_user_rwsem_selftest(&init_mm) == 0 && lkl_ext_user_lockless_ok && init_mm.mmap_lock.count == 0);
    sim_wbit = 0x8;                                               /* mutant: RWSEM_WRITER_LOCKED moved */
    setup(&init_mm, 0, false, false);
    CHECK(lkl_ext_user_rwsem_selftest(&init_mm) == -EINVAL && !lkl_ext_user_lockless_ok);
    {
        bool locked = true;
        unsigned long stamp = 0;

        setup(&mm, W_WAITERS, false, false);
        CHECK(lkl_ext_user_atomic_lock(&mm, &locked, &stamp) == -EFAULT);   /* not validated: v16.0 behaviour */
    }
    sim_wbit = 1;
    setup(&init_mm, 0, false, false);
    CHECK(lkl_ext_user_rwsem_selftest(&init_mm) == 0 && lkl_ext_user_lockless_ok);
    setup(&init_mm, W_WAITERS, false, false);                     /* a lock left in a state that is not idle fails the test too */
    CHECK(lkl_ext_user_rwsem_selftest(&init_mm) == -EINVAL && !lkl_ext_user_lockless_ok);

    /* 5h. lock/unlock balance over every non-write-held state and error-shaped use (map fails after the lock decision) */
    lkl_ext_user_lockless_ok = true;
    {
        long states[] = { 0, W_WAITERS, READER, READER | W_WAITERS, READER | W_HANDOFF | W_WAITERS, READFAIL, READER * 3 | W_WAITERS };

        for (unsigned i = 0; i < sizeof(states) / sizeof(states[0]); i++) {
            bool locked = true;
            unsigned long stamp = 0;

            setup(&mm, states[i], false, false);
            CHECK(lkl_ext_user_atomic_lock(&mm, &locked, &stamp) == 0);
            lkl_ext_user_atomic_unlock(&mm, locked, stamp);         /* the error path: no VMA / vma_allows false */
            CHECK(mm.mmap_lock.count == states[i] && g_locks == g_unlocks);
        }
    }

    printf("{\"test\":\"uaccess_fair_host\",\"checks\":%d,\"failures\":%d}\n", g_checks, g_failed);
    return g_failed != 0;
}
