/*
 * lkl_prof.h - test-blob event ring for latency profiling (LKL_CORE_TEST only; production blobs compile every hook away).
 *
 * lkl_prof(ev, who, arg) appends {rdtscp tsc, cpu (IA32_TSC_AUX), ev, who, arg} to one global ring while `on` is set (LKL_CTL_TEST_PROF start/stop/read,
 * lklctl test-prof).  Nothing prints, nothing locks: one relaxed fetch_add per event.  When the ring is full further events are dropped (no wrap): the
 * profile of one measured burst is read out afterwards and decoded off-line (scripts/lkl-wake-profile.py).
 *
 * The ring is a weak definition in this header so that every translation unit of the core and of the host tests can use the hooks without a new source
 * file in every test build list.
 */
#ifndef LKL_PROF_H
#define LKL_PROF_H

#if LKL_CORE_TEST

#define LKL_PROF_N 8192u

/* event numbers: 1-9 vec entry, 10-19 sem up, 20-29 sem down, 100+ the kernel's lkl_sched_profile_reason (host op sched_profile_event) */
#define LKL_PROF_SYS_ENTER   1u     /* who = ktask, arg = nr | (rsi << 16): lkl_dispatch entered (FreeBSD syscall entry done) */
#define LKL_PROF_LINUX_BEGIN 2u     /* who = ktask: about to call into Linux (ext_user syscall) */
#define LKL_PROF_LINUX_END   3u     /* who = ktask: Linux returned */
#define LKL_PROF_SYS_EXIT    4u     /* who = ktask, arg = nr | (result << 32): lkl_dispatch about to return to FreeBSD (then user mode) */
#define LKL_PROF_UP_BEGIN    10u    /* who = sem, arg = state word */
#define LKL_PROF_UP_WAKE0    11u    /* who = sem: about to wakeup() the head waiter */
#define LKL_PROF_UP_WAKE1    12u    /* who = sem: wakeup() returned */
#define LKL_PROF_UP_END      13u
#define LKL_PROF_DOWN_BEGIN  20u    /* who = sem, arg = state word */
#define LKL_PROF_DOWN_SLEEP  21u    /* who = sem: slow path, about to sleep */
#define LKL_PROF_DOWN_WOKE   22u    /* who = sem: back from the sleep (granted) */
#define LKL_PROF_DOWN_END    23u
#define LKL_PROF_SCHED_BASE  100u

struct lkl_prof_rec {
    unsigned long long tsc, who, arg;
    unsigned int cpu;
    unsigned short ev, pad;
};
struct lkl_prof_ring {
    unsigned int on, pad;
    unsigned long long idx;
    struct lkl_prof_rec rec[LKL_PROF_N];
};
__attribute__((weak)) struct lkl_prof_ring lkl_prof_ring;

/* The compiler's rdtscp builtin (TSC + IA32_TSC_AUX = the CPU number), not inline assembly: a local CPU instruction, no kernel interface. */
__attribute__((noinline)) static unsigned long long
lkl_prof_tsc(unsigned int *aux)
{
    return __builtin_ia32_rdtscp(aux);
}

static inline void
lkl_prof(unsigned int ev, unsigned long long who, unsigned long long arg)
{
    unsigned int aux;
    unsigned long long i, t;
    struct lkl_prof_rec *r;

    if (__builtin_expect(!__atomic_load_n(&lkl_prof_ring.on, __ATOMIC_RELAXED), 1))
        return;
    t = lkl_prof_tsc(&aux);
    i = __atomic_fetch_add(&lkl_prof_ring.idx, 1, __ATOMIC_RELAXED);
    if (i >= LKL_PROF_N)
        return;
    r = &lkl_prof_ring.rec[i];
    r->tsc = t;
    r->who = who;
    r->arg = arg;
    r->cpu = aux;
    r->ev = (unsigned short)ev;
}

#else
#define lkl_prof(ev, who, arg) ((void)0)
#endif

#endif /* LKL_PROF_H */
