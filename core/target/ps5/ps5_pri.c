/*
 * ps5_pri.c - thread priority on the PS5 (docs/PS5_LEASE_HOLDER_PREEMPTION.md section 5).
 *
 * 1. Snapshot (always on in the profiling blob, read-only): native scheduler
 *    fields of live LKL threads and sampled lease owners, resolved through
 *    the host record's native TID and pinned with tdfind/PROC_LOCK for the
 *    entire read. Retired threads are omitted.
 *
 * 2. Policy (default off, -DLKL_PRI_ELEVATE=<prio>, e.g. 400; the PS5 user scale is 256 best .. 767, default 700; lower is better) through Sony's own entries, the caller holding
 *    thread_lock(td): lkl_host_pri_hook applies
 *      LKL_PRI_ROLE_KTHREAD  every LKL kthread once at its start: sched_prio (raw 0x6d0610; td_base_pri + td_priority).  A kthread is created by kproc_create from the global proc0
 *                            thread (kthread_add copies the creator's priority through sched_fork_thread), so it starts at proc0's priority, not the BOOT caller's;
 *      LKL_PRI_ROLE_ENTRY    the endpoint thread at every syscall / fault entry that runs Linux: sched_lend_prio (raw 0x6d03a0: the borrowing flag + td_priority, td_base_pri untouched, the
 *                            entry the turnstiles use) - "lend while holding";
 *      LKL_PRI_ROLE_LEAVE    after the entry frame returned (every path, DEAD / EXIT unwinds included): sched_unlend_prio(td, 0x3ff) (raw 0x6d1480: clears the flag, td_priority back to the
 *                            base) so sched_userret finds an unborrowed thread at td_user_pri and has nothing to reset.  Only when ENTRY lent (the caller's flag), never for a thread the
 *                            kernel was already lending to (td_flags bit 0 set: counted `borrowed`).
 *    A thread already at or better than <prio> is left alone; a thread whose 0x5a8 word is negative (sched_prio / sched_lend_prio would cap it at 255) is refused and counted; the three
 *    functions are bound from the firmware table WITHOUT reading kernel text.  Cycles per ENTRY and per LEAVE are measured (`ps5: pri entry|leave`).
 */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_target.h"
#include "ps5_pri.h"
#include "ps5_fw.h"
#include "lkl_vec.h"
#include "lkl_wake_first.h"

extern struct lkl_ktask *vec_ktask_of(void *td);      /* core/vec/vec_dispatch.c: the registered endpoint record of a td, NULL for any other thread */
extern int vec_ktask_registered(void *td); /* requires native PROC_LOCK; no ktask dereference */

#ifndef LKL_PRI_ELEVATE
#define LKL_PRI_ELEVATE 0
#endif
/* -DLKL_PRI_CLAMP=<prio> (default 0 = off, mutually exclusive with LKL_PRI_ELEVATE): a guest ENDPOINT thread entering Linux whose priority is BETTER than <prio> (the K/L/M rings show ~85 endpoint-class
 * threads at 255, the best user priority, next to the compositor/gpud workers at 700) is set back to <prio> through Sony's own entries (sched_user_prio, then sched_prio, thread locked): the guest must
 * never outrank the host threads that serve it.  Use a value WORSE than 700 (e.g. 720) so a guest thread can not even tie with gpud / the compositor (FIFO class: no time slice among equals).  Threads the
 * kernel lends to (turnstile) and threads with the 0x5a8 cap are left alone and counted.  docs/PS5_LEASE_HOLDER_PREEMPTION.md section 8. */
#ifndef LKL_PRI_CLAMP
#define LKL_PRI_CLAMP 0
#endif
/* -DLKL_PRI_BORN=1 (default OFF): where do the 255-priority endpoint threads come from?  The proc layer's creation observer (lkl_host_born_hook) records, for every new guest thread, the CREATING thread's (base,user)
 * priority, the new thread's tuple right after it took its fields (copy for a clone thread, fork1 for a process main thread) and again after the scheduler was told (sched_fork_thread), as a bounded lock-free histogram
 * printed with the pri dump: `ps5: pri born path=fork1|thr creator=B/U t0=B/U t1=B/U n=`.  Plain td u16 reads only (the same ones the snapshot makes); the hook sets nothing and calls nothing. */
/* -DLKL_PRI_GUEST=<prio> (default 0 = off): every NEW guest endpoint thread (fork1 child or clone thread) is born at <prio> unless it is already worse: at the creation observer's stage 1, after sched_fork_thread and
 * before sched_add (the child is on no run queue and visible to nobody), td_base_pri / td_priority / td_user_pri / td_base_user_pri are stored directly (plain u16 stores into a thread nobody else can see: no
 * scheduler call, no lock).  Use a value WORSE than the default 700 (740): a guest thread can then neither outrank nor tie with Sony's default-priority threads, the compositor, gpud or the core's own workers (kthreads at
 * 68) however long it spins.  A thread whose 0x5a8 word is negative (sched_prio would cap it at 255) is left alone and counted.  docs/PS5_GUEST_PRIORITY.md. */
#ifndef LKL_PRI_GUEST
#define LKL_PRI_GUEST 0
#endif
/* -DLKL_PRI_GUEST_RR=1 (default 0 = off; needs LKL_PRI_GUEST): every new guest endpoint thread that is born in the realtime FIFO class (td_pri_class 0xa = 2 | 8, what every guest thread inherits) is born in the realtime
 * ROUND-ROBIN class (2) instead.  Sony's scheduler (docs/PS5_SCHEDULER_RE.md section 3: sched_clock 0x6d1bf4 `test al,8; jne return`) never accounts a time slice to a FIFO thread: equal-priority FIFO threads never rotate, so
 * 16 CPU-bound guest threads at one priority on 2-3 CPUs keep their CPUs for ever and any other guest thread at that priority (the lease holder, the thread that wants the lease) is runnable-never-running.  A class-2
 * thread rotates every four statistical ticks (4 ms nominal) and is appended to the tail of its priority list.  The priority is untouched (740: inside the accepted realtime range 256..767), the class is a plain u16 store into
 * the unborn child at the same stage as the priority stores (no scheduler call, no lock).  Timeshare (class 3) is NOT used: it recomputes td_priority from the interactivity score.  docs/PS5_GUEST_PRIORITY.md. */
#ifndef LKL_PRI_GUEST_RR
#define LKL_PRI_GUEST_RR 0
#endif
#if LKL_PRI_GUEST_RR != 0 && LKL_PRI_GUEST == 0
#error "LKL_PRI_GUEST_RR needs LKL_PRI_GUEST"
#endif
/* -DLKL_PRI_RESCUE=<prio> (default 0 = off, needs imports; excludes LKL_PRI_ELEVATE / LKL_PRI_CLAMP): the lease holder that stays runnable-but-not-running (class Q at the sampler) for LKL_PRI_RESCUE_TICKS consecutive 20 ms
 * ticks is lent <prio> (the kernel's own sched_lend_prio, thread locked, only while its td_state still says runnable) so it gets a CPU over the guest threads (at LKL_PRI_GUEST, worse than <prio>); the holder ends the lend
 * itself (sched_unlend_prio) when it leaves the entry that holds the lease.  Rare by construction: the common entry costs a compare. */
#ifndef LKL_PRI_RESCUE
#define LKL_PRI_RESCUE 0
#endif
/* -DLKL_PRI_CEILING=<prio> (default 0 = off, needs imports; excludes LKL_PRI_ELEVATE / LKL_PRI_CLAMP, combines with LKL_PRI_RESCUE): a guest thread lends ITSELF <prio> (the kernel's sched_lend_prio, thread locked,
 * on its own td only) right before it sleeps on a lease hand-off semaphore inside the core (lkl_core_host_ops.sleep_pri, called by the kernel's lkl_cpu_get slow path, __switch_to and the task bind wait), so
 * the thread that is handed the lease while it sleeps wakes ahead of the guest threads (at LKL_PRI_GUEST, worse than <prio>).  The lend ends at the entry's LEAVE (vec_dispatch calls it on every path that returns,
 * DEAD / EXIT unwinds included, when kt->pri_slept is set); a lend still set at the next entry is ended there and counted `leaked`.  A thread only ever unlends itself.  docs/PS5_LEASE_PRIORITY_CEILING.md. */
#ifndef LKL_PRI_CEILING
#define LKL_PRI_CEILING 0
#endif
#if LKL_PRI_CEILING != 0 && (LKL_PRI_ELEVATE != 0 || LKL_PRI_CLAMP != 0)
#error "LKL_PRI_CEILING is mutually exclusive with LKL_PRI_ELEVATE and LKL_PRI_CLAMP"
#endif
/* -DLKL_PRI_HALT_BOOST=<prio> (default 0 = off, needs imports; excludes LKL_PRI_ELEVATE / LKL_PRI_CLAMP, combines with the others): HALT-time boost.  When HALT / DEAD kills the guest (proc_dead_sweep: SIGKILL of every live
 * endpoint process, process lock held) every thread of the process must RUN to die (a sleeping one is woken, a runnable one needs a CPU, a thread in user mode gets its AST).  A guest thread runnable-but-not-running at
 * the guest priority behind CPU-bound guest threads never gets that CPU (FIFO class: no rotation), the drain returns EBUSY for ever and the exiting controller waits (R20i: the compositor stayed in process_exit).  The
 * hook is called with the process's FIRST thread under the process lock; every thread of the process (the td_plist chain, at most PS5_HALT_BOOST_MAX) whose priority is worse than <prio> is lent <prio> (the kernel's
 * own sched_lend_prio, thread locked, caps/kernel-lent threads left alone) and is never unlent: it is being killed.  <prio> is the real-time level (680, LKL_PRI_REALTIME), in the user range and better than every
 * guest priority.  docs/PS5_GUEST_PRIORITY.md. */
#ifndef LKL_PRI_HALT_BOOST
#define LKL_PRI_HALT_BOOST 0
#endif
#if LKL_PRI_HALT_BOOST != 0 && (LKL_PRI_ELEVATE != 0 || LKL_PRI_CLAMP != 0)
#error "LKL_PRI_HALT_BOOST is mutually exclusive with LKL_PRI_ELEVATE and LKL_PRI_CLAMP"
#endif
#if LKL_PRI_HALT_BOOST != 0 && (LKL_PRI_HALT_BOOST < 256 || LKL_PRI_HALT_BOOST > 710)
#error "LKL_PRI_HALT_BOOST must be in the user range (256..) and better than the guests (711..)"
#endif
#ifndef LKL_PRI_RESCUE_TICKS
#define LKL_PRI_RESCUE_TICKS 5u
#endif
#if LKL_PRI_RESCUE != 0 && (LKL_PRI_ELEVATE != 0 || LKL_PRI_CLAMP != 0)
#error "LKL_PRI_RESCUE is mutually exclusive with LKL_PRI_ELEVATE and LKL_PRI_CLAMP"
#endif
/* The real-time level of the core (user ruling, 18 Dec: real-time is 680).  Everything of ours that needs real-time runs at it: the timer / IRQ pump, the other core kthreads (which carry the lease token while they run
 * Linux), a guest endpoint lent the lease ceiling while it holds the token (-DLKL_PRI_CEILING=680), the halt boost (-DLKL_PRI_HALT_BOOST=680) and the rescue.  The guests stay below it: their Linux real-time priorities
 * map to 719..711, nice to 720..759, SCHED_IDLE 765 (ps5_guest_prio); the pf threads sit at 767.  Nothing of ours is ever in the kernel range (below 256). */
#define LKL_PRI_REALTIME 680
/* Core kthreads and the kernel priority range (DEFAULT ON; -DLKL_PRI_KTHREAD=<prio> moves them, -DLKL_PRI_KTHREAD=0 restores the kernel default, only for A/B runs).
 * None of our threads may sit in the kernel priority range.  Every LKL kthread is created by kproc_kthread_add into the one kproc "lkl", whose first thread kproc_create made from the global proc0 thread: Sony's
 * kproc_create does sched_prio(td, 0x44) = 68 (kern_kthread.c; PVM, in the kernel range 64..103 of this scale, user 256..767) and kthread_add copies the creator's priority, class 10 (realtime FIFO: no slice,
 * docs/PS5_SCHEDULER_RE.md section 3), so every one of ours was born at 68 like Sony's own 47 kproc_create'd kernel threads (SceGcWatchdog, SceIccThermal, ...), and sched_rt preempts only for a STRICTLY better
 * priority (section 4): a CPU-bound guest-carrying kthread (kcompactd0, kswapd, rcu on `lkl-task`) kept its CPU against Sony's own 68 kernel threads.  At the start of every kthread (LKL_PRI_ROLE_KTHREAD, sched_prio
 * under the thread lock, as ps5_pf_priority does) the PS5 policy moves it to LKL_PRI_REALTIME (680): the IRQ pump and the workers alike (a kthread is never lent the ceiling, so its own priority is the real-time one while
 * it holds the token).  680 is worse than Sony's 68 kernel threads, which therefore preempt ours, and better than every guest.  The pf threads go on to 767 themselves (ps5_pf_priority).  Cost, said plainly:
 * 680 is better than Sony's default user priority 700 (SceShellUI, the compositor, gpud), so a CPU-bound token holder can still keep its CPU against them.  ELEVATE and CLAMP (experiments) set the kthreads
 * themselves and switch this off.  docs/PS5_GUEST_PRIORITY.md, section "Core kthreads out of the kernel priority range". */
#ifndef LKL_PRI_KTHREAD
#if LKL_PRI_ELEVATE != 0 || LKL_PRI_CLAMP != 0
#define LKL_PRI_KTHREAD 0
#else
#define LKL_PRI_KTHREAD LKL_PRI_REALTIME
#endif
#endif
#if LKL_PRI_KTHREAD != 0 && (LKL_PRI_ELEVATE != 0 || LKL_PRI_CLAMP != 0)
#error "LKL_PRI_KTHREAD is mutually exclusive with LKL_PRI_ELEVATE and LKL_PRI_CLAMP"
#endif
#if LKL_PRI_KTHREAD != 0 && (LKL_PRI_KTHREAD < 256 || LKL_PRI_KTHREAD > 710)
#error "LKL_PRI_KTHREAD must be in the user range (256..), never the kernel range, and better than the guests (711..)"
#endif
#ifndef LKL_PRI_BORN
#define LKL_PRI_BORN 0
#endif
/* -DLKL_PRI_EPT_NAMES=1 (default OFF): up to 32 `ps5: pri ept1 tid= name= ...` lines per snapshot naming the endpoint-class threads that are not at the default priority 700 (td fields only). */
#ifndef LKL_PRI_EPT_NAMES
#define LKL_PRI_EPT_NAMES 0
#endif
#if LKL_PRI_ELEVATE != 0 && LKL_PRI_CLAMP != 0
#error "LKL_PRI_ELEVATE and LKL_PRI_CLAMP are mutually exclusive"
#endif

#ifndef NULL
#define NULL ((void *)0)
#endif
#define LU(x) ((unsigned long long)(x))
#define NAME_MAX_SHOWN 15

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

#include "ps5_cpu.inc"                          /* PS5 BOOT affinity: cpu_bind_text / cpu_dump */

static const struct lkl_kimports *ki;
static void (*sched_prio_fn)(void *td, unsigned prio);
static void (*sched_lend_fn)(void *td, unsigned prio);
static void (*sched_unlend_fn)(void *td, unsigned prio);
static void (*sched_user_fn)(void *td, unsigned prio);
#ifdef PS5_PRI_HOST
void (*ps5_pri_sched_override)(void *td, unsigned prio);
void (*ps5_pri_lend_override)(void *td, unsigned prio);
void (*ps5_pri_unlend_override)(void *td, unsigned prio);
void (*ps5_pri_user_override)(void *td, unsigned prio);
int (*ps5_pri_stopped_override)(void);
void (*ps5_pri_resched_override)(void *td);
int (*ps5_pri_admit_override)(void *td, int cpu, unsigned cpu_byte, int *flag);
unsigned char *ps5_pri_runq_override;
const volatile unsigned long long *ps5_pri_runq_lock_override;
const volatile int *ps5_pri_stats_override;
int (*ps5_pri_curcpu_override)(void);
#endif
static const char *state = "off";               /* off, armed, sig-mismatch, no-imports */
#define PS5_PRI_UNCHANGED (-1)                  /* kern_yield's PRI_UNCHANGED */

static struct {
    unsigned long long n[2], cyc[2], max[2], better[2], refused[2];
    unsigned long long borrowed;                /* an entry whose thread the kernel was already lending to (turnstile): left alone */
    unsigned long long leave_n, leave_cyc, leave_max;
} el;

void
ps5_pri_read(void *td, struct ps5_pri *o)
{
    const volatile unsigned char *b = (const volatile unsigned char *)td;

    o->pri = *(const volatile unsigned short *)(b + PS5_TD_PRIORITY);
    o->base = *(const volatile unsigned short *)(b + PS5_TD_BASE_PRI);
    o->cls = *(const volatile unsigned short *)(b + PS5_TD_PRI_CLASS);
    o->user = *(const volatile unsigned short *)(b + PS5_TD_USER_PRI);
    o->flag = *(const volatile int *)(b + PS5_TD_FLAG5A8);
}

#if LKL_PRI_ELEVATE != 0 || LKL_PRI_CLAMP != 0 || LKL_PRI_RESCUE != 0 || LKL_PRI_CEILING != 0 || LKL_PRI_HALT_BOOST != 0 || LKL_PRI_GUEST != 0 || LKL_PRI_KTHREAD != 0 || LKL_TARGET_PF
/* The unlock word of thread_lock(td): td_lock (offset 0, read NOW: sched_prio / lend may have switched the thread lock) + mtx_mtx_lock.  Passing the mutex itself unlocks the wrong word. */
static void *
td_lockword(void *td)
{
    return (void *)((unsigned char *)*(void *volatile *)td + PS5_MTX_LOCK_OFF);
}
#endif

#if LKL_TARGET_PF
static unsigned pf_priority_disabled;

static int pf_priority_failed(void)
{
    if (!__atomic_exchange_n(&pf_priority_disabled, 1, __ATOMIC_RELAXED))
        lkl_printf("pf core disabled reason=priority\n");
    return 0;
}
int
ps5_pf_priority(const char *role, unsigned priority)
{
    void *td = lkl_host_curthread();
    struct ps5_pri p;
    /* 767 is Sony's lowest realtime priority, below the guest's 740:
     * reject any PF caller that would outrank a guest endpoint. */
    if (priority != 767u)
        return pf_priority_failed();

    if (td == NULL || sched_prio_fn == NULL || ki == NULL ||
        !ps5_fw(PS5_FW_PS5_FUNC_SCHED_PRIO))
        return pf_priority_failed();
    ki->thread_lock_flags_(td, 0, "lkl-pf", 0);
    ps5_pri_read(td, &p);
    if (p.flag >= 0 && p.pri != priority &&
        !(*(const volatile unsigned *)((const char *)td + PS5_TD_FLAGS) &
          ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT)))
        sched_prio_fn(td, priority);
    ps5_pri_read(td, &p);
    ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl-pf", 0);
    if (p.pri != priority)
        return pf_priority_failed();
    lkl_printf("ps5: pf %s priority=%u base=%u class=%u requested=%u\n",
               role, p.pri, p.base, p.cls, priority);
    return 1;
}
#endif

#if LKL_PRI_ELEVATE != 0 || LKL_PRI_CLAMP != 0 || LKL_PRI_RESCUE != 0 || LKL_PRI_CEILING != 0 || LKL_PRI_HALT_BOOST != 0 || LKL_PRI_KTHREAD != 0
static void __attribute__((unused))
max_cyc(unsigned long long *m, unsigned long long dt)
{
    unsigned long long o = __atomic_load_n(m, __ATOMIC_RELAXED);

    while (dt > o && !__atomic_compare_exchange_n(m, &o, dt, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}

#if LKL_PRI_CLAMP != 0
static struct { unsigned long long n, refused, borrowed; } cl;

static int
pri_hook(void *td, int role)
{
    struct ps5_pri p;

    if (role != LKL_PRI_ROLE_ENTRY)                         /* kthreads and LEAVE: nothing to do (no lend is ever started) */
        return 0;
    ps5_pri_read(td, &p);
    if (p.base >= (unsigned)LKL_PRI_CLAMP && p.user >= (unsigned)LKL_PRI_CLAMP && p.pri >= (unsigned)LKL_PRI_CLAMP)
        return 0;                                           /* already as bad as the clamp (or worse): the common case after the first entry */
    if ((int)p.flag < 0) {                                  /* sched_prio would cap this thread at 255: it cannot be worsened */
        __atomic_fetch_add(&cl.refused, 1, __ATOMIC_RELAXED);
        return 0;
    }
    if (*(const volatile unsigned *)((const volatile unsigned char *)td + PS5_TD_FLAGS) & ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT)) { /* the kernel lends to this thread right now: not ours to change */
        __atomic_fetch_add(&cl.borrowed, 1, __ATOMIC_RELAXED);
        return 0;
    }
    ki->thread_lock_flags_(td, 0, "lkl", 0);
    sched_user_fn(td, (unsigned)LKL_PRI_CLAMP);             /* td_user_pri / td_base_user_pri: what sched_userret restores at every return to user mode */
    sched_prio_fn(td, (unsigned)LKL_PRI_CLAMP);             /* td_base_pri + td_priority now */
    ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);
    __atomic_fetch_add(&cl.n, 1, __ATOMIC_RELAXED);
    return 0;
}
#elif LKL_PRI_RESCUE != 0 || LKL_PRI_CEILING != 0 || LKL_PRI_HALT_BOOST != 0 || LKL_PRI_KTHREAD != 0
#if LKL_PRI_RESCUE != 0
#ifdef LKL_SMP
static void *volatile rescued[LKL_BOOT_MAX_CPUS];

static int rescue_slot(void *td)
{
    for (unsigned cpu = 0; cpu < LKL_BOOT_MAX_CPUS; cpu++)
        if (__atomic_load_n(&rescued[cpu], __ATOMIC_ACQUIRE) == td)
            return (int)cpu;
    return -1;
}
#else
static void *volatile rescued;                              /* the holder the sampler lent a priority (it ends the lend at its LEAVE) */
#endif
static struct { unsigned long long lent, ended, better, refused, borrowed, running, busy, stale; } rs;

#endif
#if LKL_PRI_CEILING != 0
/* sleep_pri sites: 1 cpu.sem lease wait, 2 __switch_to sched_sem wait, 3 bind wait (a lend BEFORE a sleep in which the thread may be made the lease owner); 6 = the token was just ACQUIRED, by any route
 * (kernel lkl_cpu_enter: the lease taken free, after a sleep, by a try-get, borrowed, or as a carrier): the holder runs at the ceiling for the whole hold, ended at the entry's LEAVE like the sleep lends. */
#define PS5_PRI_SITE_ACQUIRED 6
#define PS5_PRI_SITE_RELEASED 7         /* the token was just RELEASED (kernel lkl_cpu_release): the thread's own lend ends and its priority is the one its mapping gives it */
#define PS5_PRI_SITE_BLOCKED 8          /* released to sleep by a thread that is to wake first (kernel lkl_wakes_first): its lend goes down to LKL_PRI_WAKE instead of ending, if lkl_wake_first() lets it */
#define PS5_PRI_SITE_SLEEPS 9           /* released to sleep by any other thread */
#define PRI_SLEPT_LENT 4u               /* kt->pri_slept: the thread lent itself a priority ... */
#define PRI_SLEPT_WAKE 8u               /* ... which is LKL_PRI_WAKE: it sleeps, or has just woken and has no token yet */
static void ceiling_end(void *td, int leaked, int sleeps);
/* Always on (two rdtsc per locked decision, nothing on the lock-free exits): TSC cycles of the thread-locked part of every acquire / sleep decision (`lock`: lock, read, lend or not, unlock) and of every lend's end (`end`:
 * lock, unlend, unlock), count / sum / max.  `ps5: pri ceiling cycles` prices the per-syscall lend churn (the lend and its end are one pair per syscall entry of a guest endpoint). */
/* All counters are per host CPU: every call into Linux adds to about ten of them, from every CPU at once, and lines they share would cost the calls more than the lend does. */
static struct pri_counts {
    struct { unsigned long long sleeps, acquired, lent, ended, leaked, better, refused, borrowed, foreign, over, relent, leak_site[4]; } ce;
    struct { unsigned long long lock_n, lock_cyc, lock_max, end_n, end_cyc, end_max; } cec;
    /* the unlend.  hit / queued: the cheap path kept the thread, with nothing / only equal or worse priorities queued for the CPU.  yield: releases (cheap or stock) that left the
     * reschedule flag set.  gyield: guest sched_yield calls that gave the CPU away. */
    struct { unsigned long long calls, hit, queued, plain, yield, gyield, fb_stopped, fb_state, fb_smt, fb_stats, fb_capped, fb_band, fb_locked, fb_better, fb_admit; } ucs;
} __attribute__((aligned(64))) pri_counts[LKL_BOOT_MAX_CPUS];

static int
pri_curcpu(void)
{
    unsigned cpu;

#ifdef PS5_PRI_HOST
    return ps5_pri_curcpu_override != NULL ? ps5_pri_curcpu_override() : 0;
#endif
    __asm__ volatile("movl %%gs:(%1), %0" : "=r"(cpu) : "r"((unsigned long)ps5_fw(PS5_FW_KABI_OFFSET_PCPU_PC_CPUID)));
    return (int)cpu;
}
#define PRI_COUNT(f) pri_counts[(unsigned)pri_curcpu() % LKL_BOOT_MAX_CPUS].f
#define PRI_ADD(f, v) __atomic_fetch_add(&PRI_COUNT(f), (v), __ATOMIC_RELAXED)

static unsigned long long
pri_count_all(unsigned long off, int max)
{
    unsigned long long all = 0, v;
    unsigned cpu;

    for (cpu = 0; cpu < LKL_BOOT_MAX_CPUS; cpu++) {
        v = __atomic_load_n((const unsigned long long *)((const char *)&pri_counts[cpu] + off), __ATOMIC_RELAXED);
        all = max ? (v > all ? v : all) : all + v;
    }
    return all;
}
#define PRI_SUM(f) pri_count_all(__builtin_offsetof(struct pri_counts, f), 0)
#define PRI_MAX(f) pri_count_all(__builtin_offsetof(struct pri_counts, f), 1)
/* The first leaks, WHO they were (tid + comm + site): the next entry of a thread found its own lend still set.  Written by the leaking thread (slot claimed with an atomic add), printed by the stats snapshot. */
#define CE_LEAKS 6
static struct { int tid; unsigned char site, ok; char name[16]; } ce_leak[CE_LEAKS];
static unsigned long long ce_leak_n;

/* lkl_core_host_ops.sleep_pri: on the sleeping thread itself, before sem_down.  Lends the thread's own td; nothing else is touched. */
static void
ceiling_sleep(int site)
{
    void *td = lkl_host_curthread();
    struct lkl_ktask *kt;
    struct ps5_pri p;
#ifdef LKL_SMP
    int relent = 0;
    unsigned long long t0;
#endif

    if (site >= PS5_PRI_SITE_RELEASED) {
        if (td != NULL)
            ceiling_end(td, 0, site == PS5_PRI_SITE_RELEASED ? 0 : site);   /* returns without a lock for a thread that is not lent: every non-endpoint thread, every release after a LEAVE */
        return;
    }
#ifdef LKL_SMP
    if (site == PS5_PRI_SITE_ACQUIRED) {
        /* The token was just acquired (kernel lkl_cpu_enter: every acquisition, a sleep for it or not): the holder runs at the ceiling while it holds it.  This is the hot path of
         * the lease, so the common outcomes leave without a lock, a counter or a host call: not a guest endpoint (kthread, carrier, ctl, any other thread), or lent in this entry and still at the ceiling.
         * A thread lent in this entry whose priority is worse than the ceiling again lost its lend to the kernel (turnstile_unpend of a contested kernel mutex it owned calls sched_unlend_prio, which puts the
         * priority back to base while the thread still holds the token: a nice-19 holder at 759 behind the 740 threads, the 04:43 hang): it takes the locked path below and is lent again.  So does a thread
         * that slept with the wake lend: from here on it is a holder. */
        if (td == NULL)
            return;
        kt = vec_ktask_of(td);
        if (kt == NULL)
            return;
        if (__atomic_load_n(&kt->pri_slept, __ATOMIC_RELAXED)) {
            if (!(__atomic_load_n(&kt->pri_slept, __ATOMIC_RELAXED) & 4u) ||
                *(const volatile unsigned short *)((const volatile char *)td + PS5_TD_PRIORITY) <= (unsigned short)LKL_PRI_CEILING)
                return;
            relent = 1;
        } else {
            PRI_ADD(ce.acquired, 1);
        }
    } else {
        PRI_ADD(ce.sleeps, 1);
        if (td == NULL)
            return;
        kt = vec_ktask_of(td);
        if (kt == NULL) {
            PRI_ADD(ce.foreign, 1);
            return;
        }
    }
#else
    PRI_ADD(ce.sleeps, 1);
    if (td == NULL)
        return;
#endif
    /* Redundant by construction, decided without the thread lock: a thread whose own priority is already the ceiling or better (one the kernel lent a better priority, the halt boost) is not lent and has nothing to
     * end.  A lock-free read of its own priority; a kernel unlend that makes it worse a moment later is caught by the next acquisition (a thread that was not lent here has pri_slept 0) or the relent path above.
     * (Compiled out with the rescue, whose `borrowed` accounting needs the lock.)  A re-acquire inside a hold the lend already covers left without a lock above (pri_slept & 4 and still at the ceiling). */
#if LKL_PRI_RESCUE == 0
#ifdef LKL_SMP
    if (!relent)
#endif
    if (*(const volatile unsigned short *)((const volatile char *)td + PS5_TD_PRIORITY) <= (unsigned short)LKL_PRI_CEILING) {
        PRI_ADD(ce.better, 1);
        return;
    }
#endif
#ifdef LKL_SMP
    /* The sampler may lend to a different token's holder concurrently.
     * Inspect and publish the lend under the same native thread lock. */
    t0 = (unsigned long long)__builtin_ia32_rdtsc();
    ki->thread_lock_flags_(td, 0, "lkl", 0);
#endif
#if defined(LKL_SMP) && LKL_PRI_RESCUE != 0
    if (rescue_slot(td) >= 0) {
        PRI_ADD(ce.borrowed, 1);
        goto unlock;
    }
#endif
    ps5_pri_read(td, &p);
#ifdef LKL_SMP
    if (relent) {
        if (__atomic_load_n(&kt->pri_slept, __ATOMIC_RELAXED) && !((unsigned)p.flag >> 31) && p.pri > (unsigned)LKL_PRI_CEILING) {
            sched_lend_fn(td, (unsigned)LKL_PRI_CEILING);            /* kt->pri_slept is already set: the one LEAVE / release still ends exactly one lend */
            if (__atomic_load_n(&kt->pri_slept, __ATOMIC_RELAXED) & PRI_SLEPT_WAKE) {
                __atomic_store_n(&kt->pri_slept, PRI_SLEPT_LENT, __ATOMIC_RELEASE);
                kt->pri_woke = t0;
            } else
                PRI_ADD(ce.relent, 1);
        }
        goto unlock;
    }
    if (__atomic_load_n(&kt->pri_slept, __ATOMIC_RELAXED)) {
        PRI_ADD(ce.better, 1);
        goto unlock;
    }
#endif
    if ((unsigned)p.flag >> 31) {                           /* sched_lend_prio would cap it at 255: never over-boost */
        PRI_ADD(ce.refused, 1);
#ifdef LKL_SMP
        goto unlock;
#else
        return;
#endif
    }
    if (p.pri <= (unsigned)LKL_PRI_CEILING) {               /* already as good (a kthread at 68, a thread the rescue lent): nothing to end later */
        PRI_ADD(ce.better, 1);
#ifdef LKL_SMP
        goto unlock;
#else
        return;
#endif
    }
    if (*(const volatile unsigned *)((const volatile unsigned char *)td + PS5_TD_FLAGS) & ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT)) {
        /* The kernel lends to it right now, but a priority worse than the ceiling (a 740 waiter on a kernel mutex it owns: sched_lend_prio gave it 740).  The kernel's lend ends when it releases that mutex and
         * the thread falls back to base (759 for nice 19) while it still holds the token, so this is NOT a reason to skip: the ceiling is strictly better and replaces it; the entry's end ends it. */
        PRI_ADD(ce.over, 1);
    }
#ifndef LKL_SMP
    kt = vec_ktask_of(td);
    if (kt == NULL) {                                       /* not an endpoint thread: no LEAVE would ever end a lend */
        PRI_ADD(ce.foreign, 1);
        return;
    }
    ki->thread_lock_flags_(td, 0, "lkl", 0);
#endif
    sched_lend_fn(td, (unsigned)LKL_PRI_CEILING);
#ifndef LKL_SMP
    ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);
#endif
    __atomic_store_n(&kt->pri_slept, (unsigned)(site >= 1 && site <= 3 ? site : 0) | 4u, __ATOMIC_RELEASE);   /* bit 2 = lent; low bits = the sleep site (1 cpu.sem, 2 switch, 3 bind) */
    PRI_ADD(ce.lent, 1);
#ifdef LKL_SMP
unlock:
    ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);
    {
        const unsigned long long dt = (unsigned long long)__builtin_ia32_rdtsc() - t0;

        PRI_ADD(cec.lock_n, 1);
        PRI_ADD(cec.lock_cyc, dt);
        max_cyc(&PRI_COUNT(cec.lock_max), dt);
    }
#endif
}
#ifdef LKL_SMP
/*
 * Cheap unlend (docs/PS5_UNLEND_CHEAP.md).  sched_unlend_prio(td, NONE) of the CURRENT thread lowers its priority and so takes the kernel's whole resched tail: sched_thread_priority sets
 * TDF_NEEDRESCHED and runs sched_resched, which takes the thread lock again, the global runq lock, stores the per-CPU cached priority, peeks the best queued thread of this CPU and asks the
 * SMT admission check.  The tail leaves TDF_NEEDRESCHED set even when it keeps the thread, so the return to user mode switched it out anyway and put it at the TAIL of its priority: every
 * lease release was also a sched_yield.
 *
 * The cheap path makes the same stores and takes the same decision, and does not set that flag.  It needs the run queue lock only when the answer can be "switch": a free lock word read after
 * a full fence, then no strictly better priority in the CPU's run queue bitmaps, and the admission check's yes, keep the thread.  Anything else calls sched_resched itself (the kernel's own
 * decision under the lock: a preemption is taken at our unlock), or, before anything was changed, the stock sched_unlend_prio.
 *
 * Ordering against an enqueue: it holds the run queue lock from its insert until it has chosen a CPU to interrupt.  We store the lowered priority, fence, read the lock word.  Free: every
 * enqueue that finished is in the bitmaps we read next, and every later one takes the lock after our fence, so it sees the new priority and interrupts this CPU.  Held: the kernel decides.
 *
 * A request we did not make is never cleared, because this path clears nothing: a slice expiry, an affinity change or a priority change set the flag under this thread lock and it stays.
 * Equal priorities rotate by the clock's slice.  A FIFO thread has no slice, so with an equal queued it keeps the request and yields as before.
 * Kill switch: `ps5_unlend=0` in the guest command line (recipe cmdline.extra) is the stock path, yield included; default 1.  UNPROVEN on the console.
 */
/* The accesses of the protocol with a concurrent enqueue.  The host model redefines them to delay the stores and to run the other CPU between any two of them. */
#ifndef PS5_RQ_FENCE
#define PS5_RQ_STORE8(p, v)  (*(volatile unsigned char *)(p) = (v))
#define PS5_RQ_STORE16(p, v) (*(volatile unsigned short *)(p) = (v))
#define PS5_RQ_LOAD64(p)     (*(const volatile unsigned long long *)(p))
#define PS5_RQ_FENCE()       __atomic_thread_fence(__ATOMIC_SEQ_CST)
#endif
extern unsigned long lkl_core_user_option(const char *key, unsigned long dflt) LKL_HIDDEN;
__attribute__((weak)) unsigned long lkl_core_user_option(const char *key, unsigned long dflt) { (void)key; return dflt; }   /* the core's boot.c overrides it; host tests use this default */
__attribute__((weak)) int (*lkl_host_td_sched_read)(void *td, struct lkl_host_td_sched *out);                   /* core/host/host.c owns these two hooks (the blob); the host tests that include this file */
__attribute__((weak)) int (*lkl_host_rq_cpu_read)(unsigned cpu, unsigned pri, struct lkl_host_rq_cpu *out);     /* without host.c get these (zero) ones: the strong definition wins whenever both are linked */
#define UNLEND_UNSET 0xffffu
static unsigned unlend_mode = UNLEND_UNSET;
static int (*sched_stopped_fn)(void);
static void (*sched_resched_fn)(void *td);
static int (*sched_admit_fn)(void *td, int cpu, unsigned cpu_byte, int *flag);
static unsigned char *runq_base;
static const volatile unsigned long long *runq_lock;       /* the lock word of the global run queue mutex */
static const volatile int *stats_flag;
static void (*kern_yield_fn)(int prio);

/* The word of the CPU's run queue bitmap (`blk`: its summary word) that holds priority `pri`: one bit per priority queued for that CPU. */
static unsigned long long
runq_word(const volatile unsigned char *blk, unsigned pri)
{
    return PS5_RQ_LOAD64(blk + ps5_fw(PS5_FW_PS5_OFF_RUNQ_BITS) + sizeof(unsigned long long) * (pri >> ps5_fw(PS5_FW_PS5_CONST_RUNQ_BITS_SHIFT)));
}

/* The bit of `pri` in that word. */
static unsigned long long
runq_bit(unsigned pri)
{
    return 1ull << (pri & ((1u << ps5_fw(PS5_FW_PS5_CONST_RUNQ_BITS_SHIFT)) - 1u));
}

/* After the fence: every enqueue that had the run queue lock before it is in the bitmaps, or not when its holder is still at it.  The kernel's own tail would take the lock, so wait for the
 * holder as it does, but without joining the queue for the lock: free, or in other hands (that enqueue started after our fence and sees the new priority), is enough.  The holder never waits
 * for a thread lock (the kernel takes the two in our order).  0: the same holder for the whole wait. */
#ifndef PS5_RQ_WAIT
#define PS5_RQ_WAIT 32u
#endif
static int
runq_settled(void)
{
    const unsigned long long owner = ~(unsigned long long)ps5_fw(PS5_FW_PS5_CONST_MTX_FLAGMASK);
    const unsigned long long first = PS5_RQ_LOAD64(runq_lock) & owner;
    unsigned n;

    if (first == 0)
        return 1;
    for (n = 0; n < PS5_RQ_WAIT; n++) {
        __builtin_ia32_pause();
        if ((PS5_RQ_LOAD64(runq_lock) & owner) != first)
            return 1;
    }
    return 0;
}

/* td is the current thread with its thread lock held.  Returns 1 when the unlend is done, 0 when nothing was changed and the caller must call sched_unlend_fn. */
static int
unlend_cheap(void *td)
{
    unsigned char *t = td;
    unsigned short pri, base, np;
    unsigned flags, mode = __atomic_load_n(&unlend_mode, __ATOMIC_RELAXED);
    const volatile unsigned char *blk;
    unsigned long long summary = 0;
    int cpu, flag = 0;

    if (mode == UNLEND_UNSET) {
        mode = (unsigned)lkl_core_user_option("ps5_unlend", 1);
        __atomic_store_n(&unlend_mode, mode, __ATOMIC_RELAXED);
    }
    if (mode == 0 || sched_resched_fn == NULL || runq_base == NULL)
        return 0;
    PRI_ADD(ucs.calls, 1);
    if (sched_stopped_fn()) {
        PRI_ADD(ucs.fb_stopped, 1);
        return 0;
    }
    if (*(const volatile unsigned *)(t + PS5_TD_STATE) != ps5_fw(PS5_FW_HELPERS_THREAD_RUNNING_STATE)) {
        PRI_ADD(ucs.fb_state, 1);
        return 0;
    }
    if (t[ps5_fw(PS5_FW_PS5_OFF_TD_SMT_BYTE)] & ps5_fw(PS5_FW_PS5_CONST_TD_SMT_BIT)) {
        PRI_ADD(ucs.fb_smt, 1);
        return 0;
    }
    if (*stats_flag != 0) {
        PRI_ADD(ucs.fb_stats, 1);
        return 0;
    }
    if (*(const volatile int *)(t + PS5_TD_FLAG5A8) < 0) {          /* a capped thread: sched_unlend_prio clamps its priority */
        PRI_ADD(ucs.fb_capped, 1);
        return 0;
    }
    /* sched_unlend_prio(td, NONE): the unlend target is td_user_pri in the timeshare band, td_base_pri otherwise */
    base = *(const volatile unsigned short *)(t + PS5_TD_BASE_PRI);
    if ((base & ~(ps5_fw(PS5_FW_PS5_CONST_PRI_BAND_SIZE) - 1u)) == ps5_fw(PS5_FW_PS5_CONST_PRI_BAND_BASE))
        base = *(const volatile unsigned short *)(t + PS5_TD_USER_PRI);
    np = base;
    if (np >= (unsigned short)PS5_PRI_UNLEND_NONE) {               /* the lend branch of sched_unlend_prio, never ours */
        PRI_ADD(ucs.fb_band, 1);
        return 0;
    }
    flags = *(const volatile unsigned *)(t + PS5_TD_FLAGS);
    *(volatile unsigned *)(t + PS5_TD_FLAGS) = flags & ~(unsigned)ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT);
    /* sched_thread_priority(td, np) */
    pri = *(const volatile unsigned short *)(t + PS5_TD_PRIORITY);
    if (pri == np || pri > np) {                                    /* equal: nothing; numerically lower: a raise is the plain store */
        if (pri != np)
            *(volatile unsigned short *)(t + PS5_TD_PRIORITY) = np;
        PRI_ADD(ucs.plain, 1);
        return 1;
    }
    *(volatile unsigned short *)(t + PS5_TD_PRIORITY) = np;
    /* sched_resched(td) for the current thread: its stores, then its decision */
    cpu = pri_curcpu();
    PS5_RQ_STORE8(runq_base + ps5_fw(PS5_FW_PS5_OFF_RUNQ_PENDING) + (unsigned)cpu, 0);
    PS5_RQ_STORE16(runq_base + ps5_fw(PS5_FW_PS5_OFF_RUNQ_CACHED_PRIO) + (unsigned long)cpu * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CACHED_STRIDE), np);
    PS5_RQ_FENCE();
    blk = runq_base + (unsigned long)cpu * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE);
    if (!runq_settled()) {                                          /* an enqueue may be half done */
        PRI_ADD(ucs.fb_locked, 1);
        sched_resched_fn(td);
    } else if ((summary = PS5_RQ_LOAD64(blk)) != 0 &&
               ((summary & ((1ull << (np >> ps5_fw(PS5_FW_PS5_CONST_RUNQ_BITS_SHIFT))) - 1u)) != 0 || (runq_word(blk, np) & (runq_bit(np) - 1u)) != 0)) {
        PRI_ADD(ucs.fb_better, 1);
        sched_resched_fn(td);                                   /* something better is queued: the kernel preempts, if it may run here */
    } else if (!sched_admit_fn(td, cpu, t[ps5_fw(PS5_FW_PS5_OFF_TD_RUNQ_CPU)], &flag)) {
        PRI_ADD(ucs.fb_admit, 1);
        sched_resched_fn(td);                                   /* the admission check says this CPU may not keep the thread: the tail switches away */
    } else {
        t[ps5_fw(PS5_FW_PS5_OFF_TD_SCHED_BITS)] = (unsigned char)((t[ps5_fw(PS5_FW_PS5_OFF_TD_SCHED_BITS)] & ps5_fw(PS5_FW_PS5_CONST_TD_SCHED_BITS_KEEP)) |
                                                                   ((flag != 0) << ps5_fw(PS5_FW_PS5_CONST_TD_SCHED_BITS_SHIFT)));
        __atomic_fetch_add(summary != 0 ? &PRI_COUNT(ucs.queued) : &PRI_COUNT(ucs.hit), 1, __ATOMIC_RELAXED);
    }
    /* A FIFO thread (no slice) with an equal queued: the yield at the return to user mode is its only rotation. */
    if ((*(const volatile unsigned short *)(t + PS5_TD_PRI_CLASS) & (PS5_CLASS_RT_FIFO ^ PS5_CLASS_RT_RR)) != 0 && (runq_word(blk, np) & runq_bit(np)) != 0)
        t[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)] |= (unsigned char)ps5_fw(PS5_FW_PS5_CONST_TD_NR_BIT);
    return 1;
}

/* The guest's own sched_yield (LKL_PRI_ROLE_YIELD, the lend over): a release never yields, so give the CPU to a thread of an equal or better priority queued for it, as Linux does.  The queue
 * read is a hint (a thread being queued right now is found by the next call); with nothing queued the call costs these loads. */
static void
guest_yield(void *td)
{
    const volatile unsigned char *blk;
    unsigned long long summary;
    unsigned pri;

    if (runq_base == NULL || kern_yield_fn == NULL)
        return;
    blk = runq_base + (unsigned long)pri_curcpu() * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE);
    summary = PS5_RQ_LOAD64(blk);
    if (summary == 0)
        return;
    pri = *(const volatile unsigned short *)((const volatile unsigned char *)td + PS5_TD_PRIORITY);
    if ((summary & ((1ull << (pri >> ps5_fw(PS5_FW_PS5_CONST_RUNQ_BITS_SHIFT))) - 1u)) == 0 && (runq_word(blk, pri) & ((runq_bit(pri) << 1) - 1u)) == 0)
        return;
    PRI_ADD(ucs.gyield, 1);
    kern_yield_fn(PS5_PRI_UNCHANGED);                       /* mi_switch(SW_VOL): to the tail of its priority */
}
/* LKL_PRI_ROLE_QUEUED: is a thread that may hold a guest lock (from a token holder's 680 to the end of the realtime band) in line for this CPU?  A hint, a few loads. */
static int
guest_queued(void)
{
    const unsigned shift = ps5_fw(PS5_FW_PS5_CONST_RUNQ_BITS_SHIFT);
    const unsigned long long words = (1ull << (ps5_fw(PS5_FW_PS5_CONST_PRI_BAND_BASE) >> shift)) - (1ull << (LKL_PRI_CEILING >> shift));

    return runq_base != NULL && (PS5_RQ_LOAD64(runq_base + (unsigned long)pri_curcpu() * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE)) & words) != 0;
}
#include "ps5_rqprobe.inc"                      /* lkl_host_td_sched_read / lkl_host_rq_cpu_read for the stranded-endpoint watch (installed by ps5_pri_bind) */

#if LKL_PRI_GUEST != 0
/* Better than every computing guest thread, worse than the guests' real-time band (719..711) and Sony's 700. */
#define LKL_PRI_WAKE (LKL_PRI_GUEST - 1)
#if LKL_PRI_WAKE <= 719
#error "LKL_PRI_GUEST leaves no level between the guests' real-time threads and their normal ones"
#endif
static struct { struct lkl_wake_line l; } __attribute__((aligned(64))) wake_line[LKL_BOOT_MAX_CPUS];
static unsigned wake_mode = UNLEND_UNSET;

/* The current thread, its thread lock held, released its token and is about to sleep.  1: it sleeps lent to LKL_PRI_WAKE.  Only a thread at the plain guest priority that still has the holder's lend: real-time
 * guests are better than this level, niced ones wait their turn.  The priority is stored without the kernel's reschedule tail (unlend_cheap): the switch a moment later chooses from the whole queue anyway, and a
 * sleep that ends at once goes on to lend the holder's priority again.  Kill switch: `ps5_wake_first=0` in the guest command line. */
static int
wake_lend(unsigned char *t, struct lkl_ktask *kt, int may)
{
    const unsigned long long now = __builtin_ia32_rdtsc(), ran = kt->pri_woke != 0 ? now - kt->pri_woke : 0;
    const volatile unsigned char *blk;
    unsigned here;

    if (!may && ran == 0)
        return 0;
    kt->pri_woke = 0;
    if (__atomic_load_n(&wake_mode, __ATOMIC_RELAXED) == UNLEND_UNSET)
        __atomic_store_n(&wake_mode, (unsigned)lkl_core_user_option("ps5_wake_first", 1), __ATOMIC_RELAXED);
    if (__atomic_load_n(&wake_mode, __ATOMIC_RELAXED) == 0 || runq_base == NULL ||
        *(const volatile unsigned short *)(t + PS5_TD_PRIORITY) != LKL_PRI_CEILING || *(const volatile unsigned short *)(t + PS5_TD_BASE_PRI) != LKL_PRI_GUEST)
        return 0;
    here = (unsigned)pri_curcpu();
    blk = runq_base + (unsigned long)here * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE);
    if (!lkl_wake_first(&wake_line[here % LKL_BOOT_MAX_CPUS].l, now, ran, (runq_word(blk, LKL_PRI_GUEST) & runq_bit(LKL_PRI_GUEST)) != 0, may))
        return 0;
    *(volatile unsigned short *)(t + PS5_TD_PRIORITY) = LKL_PRI_WAKE;
    return 1;
}
#else
static int wake_lend(unsigned char *t, struct lkl_ktask *kt, int may) { (void)t; (void)kt; (void)may; return 0; }
#endif
#endif

/* LEAVE (end of the entry), LEAK (start of the next one) or a release of the token: the thread ends its own self-lend, or lowers it when it `sleeps` (the site) and is to wake first. */
static void
ceiling_end(void *td, int leaked, int sleeps)
{
    struct lkl_ktask *kt;

    if (td != lkl_host_curthread())
        return;
    kt = vec_ktask_of(td);

    if (kt == NULL || !__atomic_load_n(&kt->pri_slept, __ATOMIC_ACQUIRE))
        return;
    {
#ifdef LKL_SMP
        const unsigned long long t0 = (unsigned long long)__builtin_ia32_rdtsc();
#endif
        const unsigned site = __atomic_load_n(&kt->pri_slept, __ATOMIC_ACQUIRE) & 3u;

        ki->thread_lock_flags_(td, 0, "lkl", 0);
#ifdef LKL_SMP
        if (sleeps && wake_lend(td, kt, sleeps == PS5_PRI_SITE_BLOCKED)) {
            __atomic_store_n(&kt->pri_slept, PRI_SLEPT_LENT | PRI_SLEPT_WAKE, __ATOMIC_RELEASE);
            ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);
            return;
        }
        if (*(const volatile unsigned short *)((const volatile char *)td + PS5_TD_PRIORITY) == LKL_PRI_CEILING || (__atomic_load_n(&kt->pri_slept, __ATOMIC_RELAXED) & PRI_SLEPT_WAKE))
            if (!unlend_cheap(td))
                sched_unlend_fn(td, PS5_PRI_UNLEND_NONE);
        /* The flag the release leaves (ours, the stock path's, or the clock's): the return to user mode switches the thread out on it.  The entry's last release decides (vec_handle counts it). */
        kt->pri_yield = (((const volatile unsigned char *)td)[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)] & ps5_fw(PS5_FW_PS5_CONST_TD_NR_BIT)) != 0;
        if (kt->pri_yield)
            PRI_ADD(ucs.yield, 1);
        __atomic_store_n(&kt->pri_slept, 0u, __ATOMIC_RELEASE);
        ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);
        {
            const unsigned long long dt = (unsigned long long)__builtin_ia32_rdtsc() - t0;

            PRI_ADD(cec.end_n, 1);
            PRI_ADD(cec.end_cyc, dt);
            max_cyc(&PRI_COUNT(cec.end_max), dt);
        }
#else
        sched_unlend_fn(td, (unsigned)PS5_PRI_UNLEND_NONE);
        ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);
        __atomic_store_n(&kt->pri_slept, 0u, __ATOMIC_RELEASE);
#endif
        __atomic_fetch_add(leaked ? &PRI_COUNT(ce.leaked) : &PRI_COUNT(ce.ended), 1, __ATOMIC_RELAXED);
        if (leaked) {
            unsigned long long slot = __atomic_fetch_add(&ce_leak_n, 1, __ATOMIC_RELAXED);

            PRI_ADD(ce.leak_site[site], 1);
            if (slot < CE_LEAKS) {
                const volatile char *nm = (const volatile char *)td + PS5_TD_NAME;
                unsigned k;

                for (k = 0; k < 15u && nm[k] != 0; k++)
                    ce_leak[slot].name[k] = nm[k] >= 32 && nm[k] < 127 ? nm[k] : '?';
                ce_leak[slot].name[k] = 0;
                ce_leak[slot].site = (unsigned char)site;
                ce_leak[slot].tid = *(const volatile int *)((const volatile unsigned char *)td + PS5_TD_TID);
                __atomic_store_n(&ce_leak[slot].ok, 1, __ATOMIC_RELEASE);                               /* last: the slot is complete */
            }
        }
    }
}

static void
ceiling_leaks_print(const char *tag)
{
    unsigned k;

    for (k = 0; k < CE_LEAKS; k++) {
        if (__atomic_load_n(&ce_leak[k].ok, __ATOMIC_ACQUIRE))
            lkl_printf("ps5: pri %sleak #%u tid=%d name=%s site=%u\n", tag, k + 1u, ce_leak[k].tid, ce_leak[k].name, (unsigned)ce_leak[k].site);
    }
}

static void
ceiling_cycles_print(const char *tag)
{
    const unsigned long long ln = PRI_SUM(cec.lock_n), en = PRI_SUM(cec.end_n);

    lkl_printf("ps5: pri %sceiling cycles lock_n=%llu lock_avg=%llu lock_max=%llu end_n=%llu end_avg=%llu end_max=%llu\n", tag, LU(ln), LU(ln ? PRI_SUM(cec.lock_cyc) / ln : 0),
               LU(PRI_MAX(cec.lock_max)), LU(en), LU(en ? PRI_SUM(cec.end_cyc) / en : 0), LU(PRI_MAX(cec.end_max)));
#ifdef LKL_SMP
    {
        const unsigned long long queued = PRI_SUM(ucs.queued);

        lkl_printf("ps5: pri %sunlend mode=%u calls=%llu hit=%llu queued=%llu plain=%llu yield=%llu gyield=%llu\n", tag, __atomic_load_n(&unlend_mode, __ATOMIC_RELAXED),
                   LU(PRI_SUM(ucs.calls)), LU(PRI_SUM(ucs.hit) + queued), LU(queued), LU(PRI_SUM(ucs.plain)),
                   LU(PRI_SUM(ucs.yield)), LU(PRI_SUM(ucs.gyield)));
    }
    lkl_printf("ps5: pri %sunlend fallback stopped=%llu state=%llu smt=%llu stats=%llu capped=%llu band=%llu locked=%llu better=%llu admit=%llu\n", tag, LU(PRI_SUM(ucs.fb_stopped)),
               LU(PRI_SUM(ucs.fb_state)), LU(PRI_SUM(ucs.fb_smt)), LU(PRI_SUM(ucs.fb_stats)),
               LU(PRI_SUM(ucs.fb_capped)), LU(PRI_SUM(ucs.fb_band)), LU(PRI_SUM(ucs.fb_locked)),
               LU(PRI_SUM(ucs.fb_better)), LU(PRI_SUM(ucs.fb_admit)));
#endif
}
#endif

#if LKL_PRI_HALT_BOOST != 0
static struct { unsigned long long procs, threads, lent, better, refused, borrowed, bounded; } hb;

/* LKL_PRI_ROLE_DYING: `first` = the first thread of a process HALT / DEAD is about to SIGKILL, the process lock held by the caller (the thread list cannot change under it).  Every thread of the process that is worse
 * than the boost priority is lent it (own thread lock per thread; the lock order process lock -> thread lock is the kernel's own, tdsignal takes the same locks) and stays lent: it is being killed. */
static void
halt_boost(void *first)
{
    void *td = first;
    unsigned n = 0;

    __atomic_fetch_add(&hb.procs, 1, __ATOMIC_RELAXED);
    while (td != NULL && n < PS5_HALT_BOOST_MAX) {
        struct ps5_pri p;

        n++;
#ifdef LKL_SMP
        ki->thread_lock_flags_(td, 0, "lkl", 0);
#endif
        ps5_pri_read(td, &p);
        if ((unsigned)p.flag >> 31) {                       /* sched_lend_prio would cap it at 255: never over-boost */
            __atomic_fetch_add(&hb.refused, 1, __ATOMIC_RELAXED);
        } else if (p.pri <= (unsigned)LKL_PRI_HALT_BOOST) { /* already as good (or better): it can run */
            __atomic_fetch_add(&hb.better, 1, __ATOMIC_RELAXED);
        } else if (*(const volatile unsigned *)((const volatile unsigned char *)td + PS5_TD_FLAGS) & ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT)) { /* the kernel lends to it already */
            __atomic_fetch_add(&hb.borrowed, 1, __ATOMIC_RELAXED);
        } else {
#ifndef LKL_SMP
            ki->thread_lock_flags_(td, 0, "lkl", 0);
#endif
            sched_lend_fn(td, (unsigned)LKL_PRI_HALT_BOOST);
#ifndef LKL_SMP
            ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);
#endif
            __atomic_fetch_add(&hb.lent, 1, __ATOMIC_RELAXED);
        }
#ifdef LKL_SMP
        ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);
#endif
        td = *(void *volatile *)((unsigned char *)td + PS5_TD_PLIST_NEXT);
    }
    __atomic_fetch_add(&hb.threads, n, __ATOMIC_RELAXED);
    if (td != NULL)
        __atomic_fetch_add(&hb.bounded, 1, __ATOMIC_RELAXED);
}
#endif

#if LKL_PRI_KTHREAD != 0
static struct { unsigned long long n, set, irq, already, refused; } kth;

/* The IRQ pump is counted on its own; it and every other kthread go to LKL_PRI_KTHREAD (LKL_PRI_REALTIME, 680). */
static int
kthread_is_irq(void *td)
{
    const volatile char *nm = (const volatile char *)td + PS5_TD_NAME;

    return nm[0] == 'l' && nm[1] == 'k' && nm[2] == 'l' && nm[3] == '-' && nm[4] == 'i' && nm[5] == 'r' && nm[6] == 'q' && (nm[7] == 0 || (nm[7] >= '0' && nm[7] <= '9'));
}

/* ROLE_KTHREAD, on the new thread itself.  Same refusals as ps5_pf_priority: a thread the kernel caps (td+0x5a8 < 0) or is lending to is left alone. */
static void
kthread_demote(void *td)
{
    struct ps5_pri p;
    const int irq = kthread_is_irq(td);
    const unsigned to = (unsigned)LKL_PRI_KTHREAD;

    __atomic_fetch_add(&kth.n, 1, __ATOMIC_RELAXED);
    if (irq)
        __atomic_fetch_add(&kth.irq, 1, __ATOMIC_RELAXED);
    ki->thread_lock_flags_(td, 0, "lkl", 0);
    ps5_pri_read(td, &p);
    if (p.flag < 0 || (*(const volatile unsigned *)((const char *)td + PS5_TD_FLAGS) & ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT))) {
        __atomic_fetch_add(&kth.refused, 1, __ATOMIC_RELAXED);
    } else if (p.pri >= to && p.base >= to) {
        __atomic_fetch_add(&kth.already, 1, __ATOMIC_RELAXED);
    } else {
        sched_prio_fn(td, to);
        __atomic_fetch_add(&kth.set, 1, __ATOMIC_RELAXED);
    }
    ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);
}
#endif

/* ENTRY: with the rescue, ask for the LEAVE call (one compare there); LEAVE: end a lend made during this entry (the sampler's rescue, the thread's own lease-sleep lend). */
static int
pri_hook(void *td, int role)
{
#if LKL_PRI_CEILING != 0 && defined(LKL_SMP)
    if (role == LKL_PRI_ROLE_YIELD) {
        guest_yield(td);
        return 0;
    }
    if (role == LKL_PRI_ROLE_QUEUED)
        return guest_queued();
#else
    if (role == LKL_PRI_ROLE_QUEUED)
        return 0;
#endif
#if LKL_PRI_KTHREAD != 0
    if (role == LKL_PRI_ROLE_KTHREAD) {
        kthread_demote(td);
        return 0;
    }
#endif
#if LKL_PRI_HALT_BOOST != 0
    if (role == LKL_PRI_ROLE_DYING) {
        halt_boost(td);
        return 0;
    }
#endif
#if LKL_PRI_CEILING != 0
    if (role == LKL_PRI_ROLE_LEAK) {
        ceiling_end(td, 1, 0);
        return 0;
    }
    if (role == LKL_PRI_ROLE_LEAVE)
        ceiling_end(td, 0, 0);
#endif
#if LKL_PRI_RESCUE != 0
    if (role == LKL_PRI_ROLE_ENTRY)
        return 1;
#ifdef LKL_SMP
    if (role == LKL_PRI_ROLE_LEAVE) {
        int cpu = rescue_slot(td);

        /* A split syscall can go to sleep and resume on another token. */
        if (cpu >= 0) {
            ki->thread_lock_flags_(td, 0, "lkl", 0);
            if (*(const volatile unsigned short *)((const volatile char *)td + PS5_TD_PRIORITY) == LKL_PRI_RESCUE)
                sched_unlend_fn(td, PS5_PRI_UNLEND_NONE);
            __atomic_store_n(&rescued[cpu], NULL, __ATOMIC_RELEASE);
            ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);
            __atomic_fetch_add(&rs.ended, 1, __ATOMIC_RELAXED);
        }
    }
#else
    if (role == LKL_PRI_ROLE_LEAVE && __atomic_load_n(&rescued, __ATOMIC_ACQUIRE) == td) {
        ki->thread_lock_flags_(td, 0, "lkl", 0);
        if (__atomic_load_n(&rescued, __ATOMIC_ACQUIRE) == td) {
            sched_unlend_fn(td, (unsigned)PS5_PRI_UNLEND_NONE);
            __atomic_store_n(&rescued, NULL, __ATOMIC_RELEASE);
            __atomic_fetch_add(&rs.ended, 1, __ATOMIC_RELAXED);
        }
        ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);
    }
#endif
#else
    (void)td;
    (void)role;
#endif
    return 0;
}

#if LKL_PRI_RESCUE != 0
#ifdef LKL_SMP
static struct { void *prev; unsigned run; } rq[LKL_BOOT_MAX_CPUS];    /* sampler thread only */

void
ps5_pri_rescue_tick_cpu(unsigned cpu, void *td, char cls, unsigned long long held_ms)
{
    struct ps5_pri p;
    unsigned st;
    unsigned long long *counter;
    const volatile unsigned char *t = td;
    void *proc;

    (void)held_ms;
    if (cls != 'Q' || td == NULL || sched_lend_fn == NULL) {
        rq[cpu].prev = NULL;
        rq[cpu].run = 0;
        return;
    }
    if (td != rq[cpu].prev) {
        rq[cpu].prev = td;
        rq[cpu].run = 1;
        return;
    }
    if (++rq[cpu].run < LKL_PRI_RESCUE_TICKS || __atomic_load_n(&rescued[cpu], __ATOMIC_ACQUIRE) == td)
        return;
    rq[cpu].run = 0;
    if (__atomic_load_n(&rescued[cpu], __ATOMIC_ACQUIRE) != NULL) {
        __atomic_fetch_add(&rs.busy, 1, __ATOMIC_RELAXED);
        return;
    }
    proc = lkl_host_thread_pin(td);
    if (!proc) {
        __atomic_fetch_add(&rs.stale, 1, __ATOMIC_RELAXED);
        return;
    }
    if (!vec_ktask_registered(td) || ps5_prof_owner_now_cpu(cpu) != td) {
        __atomic_fetch_add(&rs.stale, 1, __ATOMIC_RELAXED);
        lkl_host_thread_unpin(proc);
        return;
    }
    st = *(const volatile unsigned *)(t + PS5_TD_STATE);
    if (st < PS5_RUNSTATE_CAN_RUN || st > PS5_RUNSTATE_RUNQ) {
        __atomic_fetch_add(&rs.running, 1, __ATOMIC_RELAXED);
        lkl_host_thread_unpin(proc);
        return;
    }

    ki->thread_lock_flags_(td, 0, "lkl", 0);
    st = *(const volatile unsigned *)(t + PS5_TD_STATE);
    ps5_pri_read(td, &p);
    if (st != PS5_RUNSTATE_CAN_RUN && st != PS5_RUNSTATE_RUNQ)
        counter = &rs.running;
    else if (!vec_ktask_registered(td) || ps5_prof_owner_now_cpu(cpu) != td)
        counter = &rs.stale;
    else if (p.flag < 0)
        counter = &rs.refused;
    else if (p.pri <= (unsigned)LKL_PRI_RESCUE)
        counter = &rs.better;
    else if (rescue_slot(td) >= 0)
        counter = &rs.borrowed;
    else if (*(const volatile unsigned *)(t + PS5_TD_FLAGS) & ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT))
        counter = &rs.borrowed;
    else {
        sched_lend_fn(td, (unsigned)LKL_PRI_RESCUE);
        __atomic_store_n(&rescued[cpu], td, __ATOMIC_RELEASE);
        counter = &rs.lent;
    }
    ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);
    lkl_host_thread_unpin(proc);
    __atomic_fetch_add(counter, 1, __ATOMIC_RELAXED);
}
#else
static struct { void *prev; unsigned run; } rq;             /* sampler thread only */

void
ps5_pri_rescue_tick(void *td, char cls, unsigned long long held_ms)
{
    struct ps5_pri p;
    unsigned st;
    void *proc;

    (void)held_ms;
    if (cls != 'Q' || td == NULL || sched_lend_fn == NULL) {
        rq.prev = NULL;
        rq.run = 0;
        return;
    }
    if (td != rq.prev) {
        rq.prev = td;
        rq.run = 1;
        return;
    }
    if (++rq.run < LKL_PRI_RESCUE_TICKS || __atomic_load_n(&rescued, __ATOMIC_ACQUIRE) == td)
        return;
    if (__atomic_load_n(&rescued, __ATOMIC_ACQUIRE) != NULL) {   /* one lend at a time: the previous holder has not left its entry yet */
        __atomic_fetch_add(&rs.busy, 1, __ATOMIC_RELAXED);
        rq.run = 0;                                              /* counted once per RESCUE_TICKS of the same holder */
        return;
    }
    proc = lkl_host_thread_pin(td);
    if (!proc) {
        __atomic_fetch_add(&rs.stale, 1, __ATOMIC_RELAXED);
        rq.run = 0;
        return;
    }
    ps5_pri_read(td, &p);
    if ((unsigned)p.flag >> 31) {
        __atomic_fetch_add(&rs.refused, 1, __ATOMIC_RELAXED);
        rq.run = 0;                                              /* counted once per RESCUE_TICKS of the same holder */
        lkl_host_thread_unpin(proc);
        return;
    }
    if (p.pri <= (unsigned)LKL_PRI_RESCUE) {
        __atomic_fetch_add(&rs.better, 1, __ATOMIC_RELAXED);
        rq.run = 0;                                              /* counted once per RESCUE_TICKS of the same holder */
        lkl_host_thread_unpin(proc);
        return;
    }
    if (*(const volatile unsigned *)((const volatile unsigned char *)td + PS5_TD_FLAGS) & ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT)) { /* the kernel lends to it already (turnstile) */
        __atomic_fetch_add(&rs.borrowed, 1, __ATOMIC_RELAXED);
        rq.run = 0;                                              /* counted once per RESCUE_TICKS of the same holder */
        lkl_host_thread_unpin(proc);
        return;
    }
    /* The owner pointer is validated by tdfind/PROC_LOCK before any native
     * read or thread_lock; the lease identity is checked again under lock. */
    if (!vec_ktask_registered(td) || ps5_prof_owner_now() != td) {
        __atomic_fetch_add(&rs.stale, 1, __ATOMIC_RELAXED);
        rq.run = 0;
        lkl_host_thread_unpin(proc);
        return;
    }
    st = *(const volatile unsigned *)((const volatile unsigned char *)td + PS5_TD_STATE);
    if (st != PS5_RUNSTATE_CAN_RUN && st != PS5_RUNSTATE_RUNQ) {
        __atomic_fetch_add(&rs.running, 1, __ATOMIC_RELAXED);
        rq.run = 0;
        lkl_host_thread_unpin(proc);
        return;
    }
    ki->thread_lock_flags_(td, 0, "lkl", 0);
    st = *(const volatile unsigned *)((const volatile unsigned char *)td + PS5_TD_STATE);
    if ((st == PS5_RUNSTATE_CAN_RUN || st == PS5_RUNSTATE_RUNQ) &&
        vec_ktask_registered(td)) {
        sched_lend_fn(td, (unsigned)LKL_PRI_RESCUE);
        __atomic_store_n(&rescued, td, __ATOMIC_RELEASE);
        __atomic_fetch_add(&rs.lent, 1, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&rs.running, 1, __ATOMIC_RELAXED);
    }
    ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);
    lkl_host_thread_unpin(proc);
    rq.run = 0;
}
#endif
#endif
#else
static int
pri_hook(void *td, int role)
{
    unsigned long long t0 = __builtin_ia32_rdtsc(), dt;
    struct ps5_pri p;
    const unsigned r = role == LKL_PRI_ROLE_ENTRY;

    if (role == LKL_PRI_ROLE_YIELD || role == LKL_PRI_ROLE_QUEUED)      /* the elevate experiment leaves the guest's yield alone (the role below is the kthreads') */
        return 0;
    if (role == LKL_PRI_ROLE_LEAVE) {
        ki->thread_lock_flags_(td, 0, "lkl", 0);
        sched_unlend_fn(td, PS5_PRI_UNLEND_NONE);
        ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);
        dt = __builtin_ia32_rdtsc() - t0;
        __atomic_fetch_add(&el.leave_n, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&el.leave_cyc, dt, __ATOMIC_RELAXED);
        max_cyc(&el.leave_max, dt);
        return 0;
    }
    ps5_pri_read(td, &p);
    if (p.flag < 0) {                           /* sched_prio / sched_lend_prio would cap this thread at 255: never over-boost */
        __atomic_fetch_add(&el.refused[r], 1, __ATOMIC_RELAXED);
        return 0;
    }
    if (p.pri <= (unsigned)LKL_PRI_ELEVATE) {   /* already as good or better */
        __atomic_fetch_add(&el.better[r], 1, __ATOMIC_RELAXED);
        return 0;
    }
    if (r && (*(const volatile unsigned *)((const volatile unsigned char *)td + PS5_TD_FLAGS) & ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT))) { /* the kernel lends to this thread already: not ours to end */
        __atomic_fetch_add(&el.borrowed, 1, __ATOMIC_RELAXED);
        return 0;
    }
    ki->thread_lock_flags_(td, 0, "lkl", 0);
    if (r)
        sched_lend_fn(td, (unsigned)LKL_PRI_ELEVATE);
    else
        sched_prio_fn(td, (unsigned)LKL_PRI_ELEVATE);
    ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);     /* td_lock (offset 0) as it is NOW: the thread lock may have been switched */
    dt = __builtin_ia32_rdtsc() - t0;
    __atomic_fetch_add(&el.n[r], 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&el.cyc[r], dt, __ATOMIC_RELAXED);
    max_cyc(&el.max[r], dt);
    return r;
}
#endif
#endif

#if LKL_PRI_BORN || LKL_PRI_GUEST != 0
#define BORN_N 16u
static struct { unsigned long long key, n; } born_tab[BORN_N];
static unsigned long long born_other, born_calls;
#if LKL_PRI_GUEST != 0
static struct { unsigned long long set, worse, refused, rr, rr_other; } gp;
#endif

static unsigned long long
born_pack(const struct ps5_pri *p)
{
    return (unsigned long long)p->pri | (unsigned long long)p->base << 16 | (unsigned long long)p->cls << 32 | (unsigned long long)p->user << 48;
}

static unsigned
born_v(unsigned v)
{
    return v > 1023u ? 1023u : v;
}

static unsigned long long
born_hook(int path, void *creator_td, void *child_td, unsigned long long cookie)
{
    struct ps5_pri c, n;
    unsigned long long t0, key;
    unsigned i;

    ps5_pri_read(child_td, &n);
    if (cookie == 0)
        return born_pack(&n) | (1ull << 63);                     /* the cookie is never 0 (the top bit: user <= 1023 leaves bit 63 free) */
#if LKL_PRI_GUEST != 0
    {   /* stage 1: the creator holds the process and scheduler locks on an INACTIVE child. */
        volatile unsigned char *b = (volatile unsigned char *)child_td;

        if (n.flag < 0) {
            __atomic_fetch_add(&gp.refused, 1, __ATOMIC_RELAXED);
        } else if (n.base >= (unsigned)LKL_PRI_GUEST && n.user >= (unsigned)LKL_PRI_GUEST && n.pri >= (unsigned)LKL_PRI_GUEST) {
            __atomic_fetch_add(&gp.worse, 1, __ATOMIC_RELAXED);
        } else {
            *(volatile unsigned short *)(b + PS5_TD_BASE_PRI) = (unsigned short)LKL_PRI_GUEST;
            *(volatile unsigned short *)(b + PS5_TD_PRIORITY) = (unsigned short)LKL_PRI_GUEST;
            *(volatile unsigned short *)(b + PS5_TD_USER_PRI) = (unsigned short)LKL_PRI_GUEST;
            *(volatile unsigned short *)(b + PS5_TD_BASE_USER_PRI) = (unsigned short)LKL_PRI_GUEST;
            __atomic_fetch_add(&gp.set, 1, __ATOMIC_RELAXED);
        }
#if LKL_PRI_GUEST_RR != 0
        if (n.cls == PS5_CLASS_RT_FIFO) {
            *(volatile unsigned short *)(b + PS5_TD_PRI_CLASS) = (unsigned short)PS5_CLASS_RT_RR;
            __atomic_fetch_add(&gp.rr, 1, __ATOMIC_RELAXED);
        } else if (n.cls != PS5_CLASS_RT_RR) {
            __atomic_fetch_add(&gp.rr_other, 1, __ATOMIC_RELAXED);        /* timeshare / idle / already RR: left alone */
        }
#endif
    }
#endif
    t0 = cookie;
    ps5_pri_read(creator_td, &c);
    __atomic_add_fetch(&born_calls, 1, __ATOMIC_RELAXED);
    key = (unsigned long long)(path & 3) | (unsigned long long)born_v(c.base) << 2 | (unsigned long long)born_v(c.user) << 12 |
          (unsigned long long)born_v((unsigned)(t0 >> 16 & 0xffffu)) << 22 | (unsigned long long)born_v((unsigned)(t0 >> 48 & 0x7fffu)) << 32 |
          (unsigned long long)born_v(n.base) << 42 | (unsigned long long)born_v(n.user) << 52;
    for (i = 0; i < BORN_N; i++) {
        unsigned long long k = __atomic_load_n(&born_tab[i].key, __ATOMIC_ACQUIRE);

        if (k == 0) {
            unsigned long long z = 0;

            if (__atomic_compare_exchange_n(&born_tab[i].key, &z, key, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                __atomic_add_fetch(&born_tab[i].n, 1, __ATOMIC_RELAXED);
                return 0;
            }
            k = z;
        }
        if (k == key) {
            __atomic_add_fetch(&born_tab[i].n, 1, __ATOMIC_RELAXED);
            return 0;
        }
    }
    __atomic_add_fetch(&born_other, 1, __ATOMIC_RELAXED);
    return 0;
}

static void
born_dump(void)
{
    unsigned i;

    for (i = 0; i < BORN_N; i++) {
        unsigned long long k = __atomic_load_n(&born_tab[i].key, __ATOMIC_ACQUIRE);

        if (k == 0)
            break;
        lkl_printf("ps5: pri born path=%s creator=%llu/%llu t0=%llu/%llu t1=%llu/%llu n=%llu\n", (k & 3u) == LKL_BORN_FORK1 ? "fork1" : "thr",
                   LU(k >> 2 & 1023u), LU(k >> 12 & 1023u), LU(k >> 22 & 1023u), LU(k >> 32 & 1023u), LU(k >> 42 & 1023u), LU(k >> 52 & 1023u),
                   LU(__atomic_load_n(&born_tab[i].n, __ATOMIC_RELAXED)));
    }
    lkl_printf("ps5: pri born calls=%llu other=%llu\n", LU(__atomic_load_n(&born_calls, __ATOMIC_RELAXED)), LU(__atomic_load_n(&born_other, __ATOMIC_RELAXED)));
}
#endif

#if LKL_PRI_GUEST != 0
/* The guest bands are all worse than Sony's default 700 and than the core's real-time level (LKL_PRI_REALTIME 680: the lease ceiling, the halt boost, the kthreads): Linux real-time 719..711 (strict, as
 * Linux's SCHED_FIFO/RR); every SCHED_NORMAL / BATCH / IDLE thread, whatever its nice, gets the same priority LKL_PRI_HOST_NICE_BASE (740, RR).  Linux nice is a CFS WEIGHT: a nice -5 thread gets a larger share
 * but can never starve a nice 0 one, whereas Sony's priorities are strict, so mapping nice to 720..759 let a negative-nice thread (Wine maps ABOVE_NORMAL / HIGHEST / TIME_CRITICAL to negative nice) that spin-waits
 * on a nice 0 thread keep it off every CPU for ever, and a SCHED_IDLE thread at 765 starve behind any spinner.  The old strict nice band (base-20..base+19, SCHED_IDLE 765) is back with `ps5_nice_prio=1` in the guest
 * command line.  The only other knob is the base. */
#ifndef LKL_PRI_HOST_NICE_BASE
#define LKL_PRI_HOST_NICE_BASE 740u
#endif
#if LKL_PRI_HOST_NICE_BASE < 731 || LKL_PRI_HOST_NICE_BASE > 748
#error "The guest nice band must stay worse than Sony (700) and the real-time level (680), and inside the RR user range"
#endif
static unsigned guest_nice_strict = ~0u;       /* ~0u = not read yet; 0 = flat (default); 1 = nice maps to strict priorities */
static unsigned
ps5_guest_nice_strict(void)
{
    unsigned v = __atomic_load_n(&guest_nice_strict, __ATOMIC_RELAXED);

#ifdef LKL_SMP
    if (v == ~0u) {
        v = lkl_core_user_option("ps5_nice_prio", 0) != 0;
        __atomic_store_n(&guest_nice_strict, v, __ATOMIC_RELAXED);
    }
#else
    if (v == ~0u)
        v = 0;
#endif
    return v;
}

static unsigned
ps5_guest_prio(unsigned guest)
{
    static const struct {
        unsigned first, last, best, worst;
        int share;                              /* a share band (nice, SCHED_IDLE): flat unless ps5_nice_prio=1 */
    } map[] = {
        { 1, 101, 719, 711, 0 },                /* FIFO/RR, PI and deadline */
        { 200, 239, LKL_PRI_HOST_NICE_BASE - 20, LKL_PRI_HOST_NICE_BASE + 19, 1 },
        { 240, 240, 765, 765, 1 },              /* SCHED_IDLE */
    };
    unsigned i;

    for (i = 0; i < sizeof(map) / sizeof(map[0]); ++i)
        if (guest >= map[i].first && guest <= map[i].last) {
            if (map[i].share && !ps5_guest_nice_strict())
                return LKL_PRI_HOST_NICE_BASE;
            return map[i].first == map[i].last ? map[i].best :
                (unsigned)((int)map[i].best +
                (int)(guest - map[i].first) *
                ((int)map[i].worst - (int)map[i].best) /
                (int)(map[i].last - map[i].first));
        }
    return 0;
}

static unsigned int
ps5_guest_priority_apply(void *td, lkl_u32 native_tid, lkl_s32 native_pid,
                         struct lkl_host_priority *wanted)
{
    unsigned guest, priority;
    volatile unsigned char *b = (volatile unsigned char *)td;

    (void)native_pid;
    /* The PS5 imports cannot pin a remote native thread against exit.
     * Its own thread is pinned by the caller; a stale endpoint is never
     * dereferenced.  A remote PI change stays pending until its next
     * kernel entry or return to user. */
    if (td != lkl_host_curthread() || native_tid == 0 ||
        (lkl_u32)*(volatile int *)(b + PS5_TD_TID) != native_tid ||
        ki == NULL || sched_user_fn == NULL || sched_prio_fn == NULL ||
        *(volatile int *)(b + PS5_TD_FLAG5A8) < 0)
        return 0;
    ki->thread_lock_flags_(td, 0, "lkl", 0);
    guest = __atomic_load_n(&wanted->requested, __ATOMIC_ACQUIRE);
    if (guest == __atomic_load_n(&wanted->applied, __ATOMIC_ACQUIRE)) {
        ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);
        return guest;
    }
    priority = ps5_guest_prio(guest);
    if (priority != 0) {
        sched_user_fn(td, priority);
        if ((*(volatile unsigned *)(b + PS5_TD_FLAGS) & ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT)) == 0)
            sched_prio_fn(td, priority);
    }
    if (priority != 0)
        __atomic_store_n(&wanted->applied, guest, __ATOMIC_RELEASE);
    ki->mtx_unlock_spin_flags_(td_lockword(td), 0, "lkl", 0);
    return priority != 0 ? guest : 0;
}
#endif

void
ps5_pri_bind(unsigned long long text_base, const struct lkl_kimports *imp)
{
    cpu_bind_text(text_base);
#if LKL_PRI_BORN || LKL_PRI_GUEST != 0
    lkl_host_born_hook = born_hook;
#endif
#if LKL_PRI_ELEVATE != 0 || LKL_PRI_CLAMP != 0 || LKL_PRI_RESCUE != 0 || LKL_PRI_CEILING != 0 || LKL_PRI_HALT_BOOST != 0 || LKL_PRI_GUEST != 0 || LKL_PRI_KTHREAD != 0 || LKL_TARGET_PF
    /* Binding addresses never reads the kernel's text. */
    ki = imp;
    lkl_printf("ps5: pri bind text=%llx prio=%llx lend=%llx unlend=%llx (no text read)\n", LU(text_base), LU(text_base + ps5_fw(PS5_FW_PS5_FUNC_SCHED_PRIO)),
               LU(text_base + ps5_fw(PS5_FW_PS5_FUNC_SCHED_LEND)), LU(text_base + ps5_fw(PS5_FW_PS5_FUNC_SCHED_UNLEND)));
    if (imp == NULL || imp->thread_lock_flags_ == NULL || imp->mtx_unlock_spin_flags_ == NULL) {
        state = "no-imports";
        return;
    }
    sched_prio_fn = (void (*)(void *, unsigned))(unsigned long)(text_base + ps5_fw(PS5_FW_PS5_FUNC_SCHED_PRIO));
    sched_lend_fn = (void (*)(void *, unsigned))(unsigned long)(text_base + ps5_fw(PS5_FW_PS5_FUNC_SCHED_LEND));
    sched_unlend_fn = (void (*)(void *, unsigned))(unsigned long)(text_base + ps5_fw(PS5_FW_PS5_FUNC_SCHED_UNLEND));
    sched_user_fn = (void (*)(void *, unsigned))(unsigned long)(text_base + ps5_fw(PS5_FW_PS5_FUNC_SCHED_USER_PRIO));
#if LKL_PRI_CEILING != 0 && defined(LKL_SMP)
    sched_stopped_fn = (int (*)(void))(unsigned long)(text_base + ps5_fw(PS5_FW_PS5_FUNC_SCHED_STOPPED_CHECK));
    sched_resched_fn = (void (*)(void *))(unsigned long)(text_base + ps5_fw(PS5_FW_PS5_FUNC_SCHED_RESCHED));
    sched_admit_fn = (int (*)(void *, int, unsigned, int *))(unsigned long)(text_base + ps5_fw(PS5_FW_PS5_FUNC_SCHED_ADMIT));
    {   /* kernel DATA addresses: only stored here and dereferenced later at run time (never a load at bind time, ps5_text_noread_guard) */
        struct ps5_bases bases = { text_base, text_base };

        runq_base = (unsigned char *)(unsigned long)ps5_fw_text(PS5_FW_PS5_DATA_SCHED_RUNQ_BASE, &bases);
        runq_lock = (const volatile unsigned long long *)(unsigned long)ps5_fw_text(PS5_FW_PS5_DATA_SCHED_RUNQ_LOCK, &bases);
        stats_flag = (const volatile int *)(unsigned long)ps5_fw_text(PS5_FW_PS5_DATA_SCHED_IPI_STATS_FLAG, &bases);
    }
    kern_yield_fn = imp->kern_yield;
#ifdef PS5_PRI_HOST
    if (ps5_pri_stopped_override != NULL)
        sched_stopped_fn = ps5_pri_stopped_override;
    if (ps5_pri_resched_override != NULL)
        sched_resched_fn = ps5_pri_resched_override;
    if (ps5_pri_admit_override != NULL)
        sched_admit_fn = ps5_pri_admit_override;
    if (ps5_pri_runq_override != NULL)
        runq_base = ps5_pri_runq_override;
    else
        runq_base = NULL;                       /* a host test without a scheduler model: the cheap unlend stays off (the kernel addresses are not real here) */
    runq_lock = ps5_pri_runq_lock_override;
    if (ps5_pri_stats_override != NULL)
        stats_flag = ps5_pri_stats_override;
#endif
    lkl_host_td_sched_read = rq_td_probe;       /* the stranded-endpoint watch's scheduler view (ps5_rqprobe.inc): read-only, the lock-free admission predicate is the only call */
    lkl_host_rq_cpu_read = rq_cpu_read;
#endif
#ifdef PS5_PRI_HOST
    if (ps5_pri_sched_override != NULL)
        sched_prio_fn = ps5_pri_sched_override;
    if (ps5_pri_lend_override != NULL)
        sched_lend_fn = ps5_pri_lend_override;
    if (ps5_pri_unlend_override != NULL)
        sched_unlend_fn = ps5_pri_unlend_override;
    if (ps5_pri_user_override != NULL)
        sched_user_fn = ps5_pri_user_override;
#endif
    state = "armed";
#if LKL_PRI_GUEST != 0
    lkl_host_pri_apply = ps5_guest_priority_apply;
    lkl_host_pri_remote = 0;            /* ps5_guest_priority_apply acts only on the caller's own td: the waker must not ask */
#endif
#if LKL_PRI_ELEVATE != 0 || LKL_PRI_CLAMP != 0 || LKL_PRI_RESCUE != 0 || LKL_PRI_CEILING != 0 || LKL_PRI_HALT_BOOST != 0 || LKL_PRI_KTHREAD != 0
    lkl_host_pri_hook = pri_hook;
#endif
#if LKL_PRI_CEILING != 0
    lkl_core_host_ops.sleep_pri = ceiling_sleep;        /* the kernel's three lease-sleep sites call it (NULL on every other tier) */
#endif
#else
    (void)text_base;
    (void)imp;
    (void)ki;
    (void)sched_prio_fn;
    (void)sched_lend_fn;
    (void)sched_unlend_fn;
    (void)sched_user_fn;
#endif
}

/* The kernel text base ps5_pri_bind was given (0 before it ran): the host-call wait sampler (ps5_hostwait.c) bounds its reads with it. */
unsigned long long
ps5_pri_text_base(void)
{
    return cpu_text_base;
}

#if LKL_PRI_RESCUE == 0
#ifdef LKL_SMP
void
ps5_pri_rescue_tick_cpu(unsigned cpu, void *td, char cls, unsigned long long held_ms)
{
    (void)cpu;
    (void)td;
    (void)cls;
    (void)held_ms;
}
#else
void
ps5_pri_rescue_tick(void *td, char cls, unsigned long long held_ms)
{
    (void)td;
    (void)cls;
    (void)held_ms;
}
#endif
#endif

/* ---- the lease owner at the sampler's ticks ---- */

#define OWN 8u
static struct own {
    unsigned short pri, base, cls;
    unsigned r, q, b, o;
} own[OWN];
static unsigned own_other;                      /* samples whose tuple did not fit the table */

void
ps5_pri_note_owner(void *td, char cls)
{
    struct ps5_pri p;
    unsigned i;
    void *proc = lkl_host_thread_pin(td);

    if (!proc)
        return;
    ps5_pri_read(td, &p);
    lkl_host_thread_unpin(proc);
    for (i = 0; i < OWN; i++)
        if ((own[i].r | own[i].q | own[i].b | own[i].o) == 0 || (own[i].pri == p.pri && own[i].base == p.base && own[i].cls == p.cls))
            break;
    if (i == OWN) {
        own_other++;
        return;
    }
    own[i].pri = p.pri;
    own[i].base = p.base;
    own[i].cls = p.cls;
    if (cls == 'R')
        own[i].r++;
    else if (cls == 'Q')
        own[i].q++;
    else if (cls == 'B')
        own[i].b++;
    else
        own[i].o++;
}

/* ---- the thread snapshot ---- */

#define TUP 16u                                 /* distinct (pri, base, class, user) tuples of the endpoint census: 6 hid 11 threads (`ept other=11`) in the 2026-12-19 BL4 boot, among them any better than 740 */
struct snap {
    unsigned thr_shown, thr_total;
    struct { struct ps5_pri pri; char name[16]; } thr[24];
    unsigned ept_total;
#if LKL_PRI_EPT_NAMES
    unsigned ept_named;
    struct { struct ps5_pri pri; char name[16]; int tid; } ept[32];
#endif
    struct { unsigned short pri, base, cls, user; int neg; unsigned n; } t[TUP];
    unsigned ept_other;
};

static void
snap_one(void *td, const char *name, int kthread, void *arg)
{
    struct snap *s = arg;
    struct ps5_pri p;
    unsigned i;

    ps5_pri_read(td, &p);
    if (kthread) {
        s->thr_total++;
        if (s->thr_shown < 24u) {
            unsigned k;
            unsigned at = s->thr_shown++;
            const char *src = name != NULL ? name : "?";

            s->thr[at].pri = p;
            for (k = 0; k < 15u && src[k] != 0; k++)
                s->thr[at].name[k] = src[k];
            s->thr[at].name[k] = 0;
        }
        return;
    }
    s->ept_total++;
#if LKL_PRI_EPT_NAMES
    if ((p.base != 700 || p.user != 700 || p.pri != 700) && s->ept_named < 32u) {
        const volatile char *nm = (const volatile char *)td + PS5_TD_NAME;
        unsigned at = s->ept_named++;
        unsigned k;

        s->ept[at].pri = p;
        s->ept[at].tid = *(const volatile int *)((const volatile unsigned char *)td + PS5_TD_TID);
        for (k = 0; k < 15u && nm[k] != 0; k++)
            s->ept[at].name[k] = nm[k] >= 32 && nm[k] < 127 ? nm[k] : '?';
        s->ept[at].name[k] = 0;
    }
#endif
    for (i = 0; i < TUP; i++)
        if (s->t[i].n == 0 || (s->t[i].pri == p.pri && s->t[i].base == p.base && s->t[i].cls == p.cls && s->t[i].user == p.user && s->t[i].neg == (p.flag < 0)))
            break;
    if (i == TUP) {
        s->ept_other++;
        return;
    }
    s->t[i].pri = p.pri;
    s->t[i].base = p.base;
    s->t[i].cls = p.cls;
    s->t[i].user = p.user;
    s->t[i].neg = p.flag < 0;
    s->t[i].n++;
}

static unsigned dump_calls;

/* The exit-outcome channel: the process_exit handler (ps5_exit.c) prints the policy counters AFTER the HALT it runs, into the core ring; the compositor's 9530 forwarder dies with the controller, the ring stays in the
 * module image and the next loader session reads it out (ps5/core_ring.py).  Only the counters that a teardown can change or that explain it: the HALT boost, the ceiling (leaks by site), the guest / rescue counts. */
void
ps5_pri_exit_dump(void)
{
    cpu_dump();
    lkl_printf("ps5: pri exit cfg elev=%d clamp=%d state=%s guest=%d rescue=%d ceiling=%d rr=%d haltboost=%d\n", (int)LKL_PRI_ELEVATE, (int)LKL_PRI_CLAMP, state, (int)LKL_PRI_GUEST, (int)LKL_PRI_RESCUE,
               (int)LKL_PRI_CEILING, (int)LKL_PRI_GUEST_RR, (int)LKL_PRI_HALT_BOOST);
#if LKL_PRI_KTHREAD != 0
    lkl_printf("ps5: pri exit kthread to=%d n=%llu set=%llu irq=%llu already=%llu refused=%llu\n", (int)LKL_PRI_KTHREAD, LU(kth.n), LU(kth.set), LU(kth.irq), LU(kth.already), LU(kth.refused));
#endif
#if LKL_PRI_HALT_BOOST != 0
    lkl_printf("ps5: pri exit halt boost to=%d procs=%llu threads=%llu lent=%llu better=%llu refused=%llu borrowed=%llu bounded=%llu\n", (int)LKL_PRI_HALT_BOOST, LU(hb.procs), LU(hb.threads), LU(hb.lent), LU(hb.better),
               LU(hb.refused), LU(hb.borrowed), LU(hb.bounded));
#endif
#if LKL_PRI_CEILING != 0
    lkl_printf("ps5: pri exit ceiling to=%d sleeps=%llu lent=%llu ended=%llu leaked=%llu leak_by_site=%llu/%llu/%llu/%llu\n", (int)LKL_PRI_CEILING, LU(PRI_SUM(ce.sleeps)), LU(PRI_SUM(ce.lent)), LU(PRI_SUM(ce.ended)), LU(PRI_SUM(ce.leaked)),
               LU(PRI_SUM(ce.leak_site[0])), LU(PRI_SUM(ce.leak_site[1])), LU(PRI_SUM(ce.leak_site[2])), LU(PRI_SUM(ce.leak_site[3])));
    ceiling_leaks_print("exit ");
    ceiling_cycles_print("exit ");
#endif
#if LKL_PRI_GUEST != 0
    lkl_printf("ps5: pri exit guest to=%d set=%llu worse=%llu refused=%llu rr=%llu rr_other=%llu\n", (int)LKL_PRI_GUEST, LU(gp.set), LU(gp.worse), LU(gp.refused), LU(gp.rr), LU(gp.rr_other));
#endif
#if LKL_PRI_RESCUE != 0
    lkl_printf("ps5: pri exit rescue to=%d lent=%llu ended=%llu running=%llu better=%llu refused=%llu borrowed=%llu busy=%llu stale=%llu\n", (int)LKL_PRI_RESCUE, LU(rs.lent), LU(rs.ended), LU(rs.running), LU(rs.better),
               LU(rs.refused), LU(rs.borrowed), LU(rs.busy), LU(rs.stale));
#endif
}

void
ps5_pri_dump(void)
{
    unsigned i;

    cpu_dump();
    lkl_printf("ps5: pri cfg elev=%d clamp=%d state=%s guest=%d rescue=%d ceiling=%d rr=%d haltboost=%d\n", (int)LKL_PRI_ELEVATE, (int)LKL_PRI_CLAMP, state, (int)LKL_PRI_GUEST, (int)LKL_PRI_RESCUE, (int)LKL_PRI_CEILING, (int)LKL_PRI_GUEST_RR, (int)LKL_PRI_HALT_BOOST);
#if LKL_PRI_KTHREAD != 0
    lkl_printf("ps5: pri kthread to=%d n=%llu set=%llu irq=%llu already=%llu refused=%llu\n", (int)LKL_PRI_KTHREAD, LU(kth.n), LU(kth.set), LU(kth.irq), LU(kth.already), LU(kth.refused));
#endif
#if LKL_PRI_BORN
    born_dump();
#endif
#if LKL_PRI_GUEST != 0
    lkl_printf("ps5: pri guest to=%d set=%llu worse=%llu refused=%llu rr=%llu rr_other=%llu\n", (int)LKL_PRI_GUEST, LU(gp.set), LU(gp.worse), LU(gp.refused), LU(gp.rr), LU(gp.rr_other));
#endif
#if LKL_PRI_RESCUE != 0
    lkl_printf("ps5: pri rescue to=%d lent=%llu ended=%llu running=%llu better=%llu refused=%llu borrowed=%llu busy=%llu stale=%llu\n", (int)LKL_PRI_RESCUE, LU(rs.lent), LU(rs.ended), LU(rs.running), LU(rs.better),
               LU(rs.refused), LU(rs.borrowed), LU(rs.busy), LU(rs.stale));
#endif
#if LKL_PRI_CEILING != 0
    lkl_printf("ps5: pri ceiling to=%d sleeps=%llu lent=%llu ended=%llu leaked=%llu better=%llu refused=%llu borrowed=%llu foreign=%llu leak_by_site=%llu/%llu/%llu/%llu\n", (int)LKL_PRI_CEILING, LU(PRI_SUM(ce.sleeps)), LU(PRI_SUM(ce.lent)), LU(PRI_SUM(ce.ended)),
               LU(PRI_SUM(ce.leaked)), LU(PRI_SUM(ce.better)), LU(PRI_SUM(ce.refused)), LU(PRI_SUM(ce.borrowed)), LU(PRI_SUM(ce.foreign)), LU(PRI_SUM(ce.leak_site[0])), LU(PRI_SUM(ce.leak_site[1])), LU(PRI_SUM(ce.leak_site[2])), LU(PRI_SUM(ce.leak_site[3])));
    lkl_printf("ps5: pri ceiling acquired=%llu over=%llu relent=%llu\n", LU(PRI_SUM(ce.acquired)), LU(PRI_SUM(ce.over)), LU(PRI_SUM(ce.relent)));   /* acquisitions that lent (site 6); of the lends, `over` replaced a kernel lend worse than the ceiling, `relent` re-lent a holder whose lend the kernel had undone (not counted in lent/ended) */
    ceiling_cycles_print("");
    ceiling_leaks_print("");
#endif
#if LKL_PRI_HALT_BOOST != 0
    lkl_printf("ps5: pri halt boost to=%d procs=%llu threads=%llu lent=%llu better=%llu refused=%llu borrowed=%llu bounded=%llu\n", (int)LKL_PRI_HALT_BOOST, LU(hb.procs), LU(hb.threads), LU(hb.lent), LU(hb.better),
               LU(hb.refused), LU(hb.borrowed), LU(hb.bounded));
#endif
#if LKL_PRI_CLAMP != 0
    lkl_printf("ps5: pri clamp to=%d n=%llu refused=%llu borrowed=%llu\n", (int)LKL_PRI_CLAMP, LU(cl.n), LU(cl.refused), LU(cl.borrowed));
#endif
    if (LKL_PRI_ELEVATE != 0) {
        lkl_printf("ps5: pri entry lend n=%llu avg_cyc=%llu max_cyc=%llu better=%llu refused=%llu borrowed=%llu\n", LU(el.n[1]), LU(el.n[1] ? el.cyc[1] / el.n[1] : 0), LU(el.max[1]),
                   LU(el.better[1]), LU(el.refused[1]), LU(el.borrowed));
        lkl_printf("ps5: pri entry unlend n=%llu avg_cyc=%llu max_cyc=%llu\n", LU(el.leave_n), LU(el.leave_n ? el.leave_cyc / el.leave_n : 0), LU(el.leave_max));
        lkl_printf("ps5: pri kthr n=%llu avg_cyc=%llu better=%llu refused=%llu\n", LU(el.n[0]), LU(el.n[0] ? el.cyc[0] / el.n[0] : 0), LU(el.better[0]), LU(el.refused[0]));
    }
    for (i = 0; i < OWN; i += 2) {              /* pri/base/cls: r=running q=runnable-not-running b=blocked o=other, the lease owner at the sampler's ticks of the last 15 s */
        const unsigned j = i + 1;

        if ((own[i].r | own[i].q | own[i].b | own[i].o) == 0)
            break;
        lkl_printf("ps5: pri own %u/%u/%u r=%u q=%u b=%u o=%u | %u/%u/%u r=%u q=%u b=%u o=%u\n", own[i].pri, own[i].base, own[i].cls, own[i].r, own[i].q, own[i].b, own[i].o,
                   own[j].pri, own[j].base, own[j].cls, own[j].r, own[j].q, own[j].b, own[j].o);
    }
    if (own_other)
        lkl_printf("ps5: pri own other=%u\n", own_other);
    for (i = 0; i < OWN; i++)
        own[i].pri = own[i].base = own[i].cls = 0, own[i].r = own[i].q = own[i].b = own[i].o = 0;
    own_other = 0;
    if ((dump_calls++ & 3u) == 0) {
        struct snap s;

        for (i = 0; i < sizeof(s); i++)
            ((char *)&s)[i] = 0;
        lkl_host_threads_each(snap_one, &s);
        /* The iterator pins each native proc; do not print under PROC_LOCK. */
        for (i = 0; i < s.thr_shown; i++) {
            const struct ps5_pri *p = &s.thr[i].pri;
            lkl_printf("ps5: pri thr %.15s pri=%u base=%u cls=%u user=%u f=%x\n",
                       s.thr[i].name, p->pri, p->base, p->cls, p->user, (unsigned)p->flag);
        }
#if LKL_PRI_EPT_NAMES
        for (i = 0; i < s.ept_named; i++) {
            const struct ps5_pri *p = &s.ept[i].pri;
            lkl_printf("ps5: pri ept1 tid=%d name=%s pri=%u base=%u cls=%u user=%u f=%x\n",
                       s.ept[i].tid, s.ept[i].name, p->pri, p->base, p->cls, p->user,
                       (unsigned)p->flag);
        }
#endif
        lkl_printf("ps5: pri thr total=%u shown=%u ept total=%u\n", s.thr_total, s.thr_shown, s.ept_total);
        for (i = 0; i < TUP && s.t[i].n != 0; i++) {
            /* one ept tuple per line: pri/base/cls/user[neg]: n */
            lkl_printf("ps5: pri ept %u/%u/%u/%u%s n=%u\n", s.t[i].pri, s.t[i].base, s.t[i].cls, s.t[i].user, s.t[i].neg ? " neg5a8" : "", s.t[i].n);
        }
        if (s.ept_other)
            lkl_printf("ps5: pri ept other=%u\n", s.ept_other);
    }
}
