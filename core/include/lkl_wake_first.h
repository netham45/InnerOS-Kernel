/*
 * lkl_wake_first.h - may a guest thread that goes to sleep now wake ahead of the guest threads that compute?
 *
 * Guest threads share one host priority, and equals never interrupt each other: a thread that was asleep waits until a computing one stops or its 4 ms turn ends, where Linux lets it run at once.  So a thread
 * that gives its CPU token back to sleep, if it is one of those that load files (kernel/arch/lkl/kernel/threads.c lkl_wakes_first()), keeps a lend one level better than the computing threads.  The lend ends when it has a token again, before any user code.
 *
 * Only while a computing thread waits for the CPU, though: with CPUs to spare a woken thread runs soon anyway, and interrupting another one only costs.  Such threads run for a moment and sleep again, and
 * together they may take half of that CPU: LKL_WAKE_TSC / 2 of every LKL_WAKE_TSC.  From then on they wake as equals, at the end of the line.  Simulation: tests/wake_first_sim.c.
 */
#ifndef LKL_WAKE_FIRST_H
#define LKL_WAKE_FIRST_H

#define LKL_WAKE_TSC  (3ull << 22)              /* 8 ms at 1.6 GHz */

struct lkl_wake_line { unsigned long long from, used; };       /* one per CPU, as each has its own line; only its own CPU touches it */

/* On a thread about to sleep, which cannot leave this CPU now: is it to wake first?  `may`: it is one of those that may.  `ran`: how long it has been awake if it woke first, else 0.  `line`: a computing
 * thread waits for this CPU (a hint). */
static inline int
lkl_wake_first(struct lkl_wake_line *l, unsigned long long now, unsigned long long ran, int line, int may)
{
    if (!line || now - l->from > LKL_WAKE_TSC) {
        l->from = now;
        l->used = 0;
    }
    l->used += ran;
    return may && line && l->used <= LKL_WAKE_TSC / 2;
}

#endif
