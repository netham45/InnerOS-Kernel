/*
 * lkl_wake_first.h - may a guest thread that goes to sleep now wake ahead of the guest threads that compute?
 *
 * Guest threads share one host priority, and equals never interrupt each other: a thread that was asleep waits until a computing one stops or its 4 ms turn ends, where Linux lets it run at once.  So a thread
 * that gives its CPU token back to sleep keeps a lend one level better than the computing threads.  The lend ends when it has a token again, before any user code.
 *
 * Threads that sleep often could so keep a computing one waiting for ever.  While the line of the computing threads is never seen empty, sleepers wake first for LKL_WAKE_FIRST_TSC at a time and then as
 * equals, at the end of that line, for LKL_WAKE_EQUAL_TSC: no thread waits much longer than the first span.  Simulation: tests/wake_first_sim.c.
 */
#ifndef LKL_WAKE_FIRST_H
#define LKL_WAKE_FIRST_H

#define LKL_WAKE_SEEN_TSC  (1ull << 20)         /* 0.7 ms at 1.6 GHz: how old "the line was empty" gets before it is written again */
#define LKL_WAKE_FIRST_TSC (3ull << 22)         /* 8 ms */
#define LKL_WAKE_EQUAL_TSC (1ull << 22)         /* 3 ms */

/* On a thread about to sleep.  `line`: a computing thread waits for a CPU at this moment (a hint).  `since`: when the line was last empty, or the last first span began; shared by all CPUs. */
static inline int
lkl_wake_first(unsigned long long *since, unsigned long long now, int line)
{
    const unsigned long long age = now - __atomic_load_n(since, __ATOMIC_RELAXED);

    if (age > (line ? LKL_WAKE_FIRST_TSC + LKL_WAKE_EQUAL_TSC : LKL_WAKE_SEEN_TSC)) {
        __atomic_store_n(since, now, __ATOMIC_RELAXED);
        return 1;
    }
    return !line || age <= LKL_WAKE_FIRST_TSC;
}

#endif
