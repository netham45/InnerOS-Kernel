/*
 * vec_fast.h - the raw-syscall fast table of lkl_dispatch: clock_gettime (228), gettimeofday (96), time (201), getcpu (309) and
 * clock_getres (229) answered by the core from the live Linux vvar data, without taking the Linux CPU lease; and (a separate opt-in)
 * the identity table getpid (39), gettid (186), getppid (110), getuid (102), geteuid (107), getgid (104), getegid (108) answered from
 * a per-task snapshot the Linux side publishes at the final release of each lease hold (kernel/arch/lkl/kernel/ident_gate.h).
 *
 * Owner: HostOps (algorithm, kernel admission, tests); the hook in lkl_dispatch is Contract's.  Design and the admission /
 * linearization argument: docs/KERNEL_LKL_KPI.md "Syscall fast paths".
 */
#ifndef LKL_VEC_FAST_H
#define LKL_VEC_FAST_H

#include "lkl_vec.h"
#include "lkl_vdso_abi.h"

/* Linux x86-64 syscall numbers served. */
#define LKL_NR_GETTIMEOFDAY 96
#define LKL_NR_TIME         201
#define LKL_NR_CLOCK_GETTIME 228
#define LKL_NR_CLOCK_GETRES 229
#define LKL_NR_GETCPU       309

/* Linux x86-64 identity syscall numbers served (index into lkl_vec_fast_stats.ident_per_call: this order). */
#define LKL_NR_GETPID       39
#define LKL_NR_GETTID       186
#define LKL_NR_GETPPID      110
#define LKL_NR_GETUID       102
#define LKL_NR_GETEUID      107
#define LKL_NR_GETGID       104
#define LKL_NR_GETEGID      108
#define LKL_FAST_IDENT_CALLS 7

/* futex (202): FUTEX_WAKE_PRIVATE (0x81) and FUTEX_WAKE_BITSET_PRIVATE (0x8a) with no waiter in the futex's hash bucket (the third opt-in table: LKL_BOOT_F_FASTFUTEX). */
#define LKL_NR_FUTEX        202
/* sched_yield (24): answered 0 without the lease when no other task is runnable on the endpoint's runqueue (enabled with the futex table). */
#define LKL_NR_SCHED_YIELD  24
#define LKL_IA32_NR_SCHED_YIELD 158
/* Linux i386 syscall table numbers (also used by ELF64 int80 callers). */
#define LKL_IA32_NR_TIME 13
#define LKL_IA32_NR_GETPID 20
#define LKL_IA32_NR_GETPPID 64
#define LKL_IA32_NR_GETTIMEOFDAY 78
/* Legacy 16-bit UID/GID calls stay in Linux for its overflow-ID conversion. */
#define LKL_IA32_NR_GETUID 199
#define LKL_IA32_NR_GETGID 200
#define LKL_IA32_NR_GETEUID 201
#define LKL_IA32_NR_GETEGID 202
#define LKL_IA32_NR_GETTID 224
#define LKL_IA32_NR_FUTEX 240
#define LKL_IA32_NR_CLOCK_GETTIME 265
#define LKL_IA32_NR_CLOCK_GETRES 266
#define LKL_IA32_NR_GETCPU 318
#define LKL_IA32_NR_CLOCK_GETTIME64 403
#define LKL_IA32_NR_CLOCK_GETRES64 406

/* vec_fast_try() results. */
#define VF_NORMAL 0     /* not served: run the ordinary Linux entry (the trapframe and registers are untouched) */
#define VF_DONE   1     /* served: regs->rax holds the result and the outputs are written; the caller writes the registers back */
#define VF_DEAD   2     /* a core fault inside the fast frame: the core is DEAD, the caller leaves the thread (leave_dead) */

int  vec_fast_try(void *td, struct lkl_ktask *kt, struct lkl_vec_regs *regs);
int  vec_fast_try_ia32(void *td, struct lkl_ktask *kt, struct lkl_vec_regs *regs);

/* Refuse new fast attempts before HALT/DEAD. The bounded quiesce only
 * disables Linux-side knobs when every attempt has left; a timeout keeps
 * their data pinned until a later teardown sees lkl_vec_fast_drained(). */
void lkl_vec_fast_enable(void);
void lkl_vec_fastident_enable(void);
void lkl_vec_fastfutex_enable(void);
int  lkl_external_futex_fast_supported(void);   /* build-time capability; callable before Linux startup */
int lkl_vec_fast_quiesce(lkl_u32 timeout_ms);
int lkl_vec_fast_drained(void);
int  lkl_vec_fast_enabled(void);        /* 1 between enable and quiesce */
int  lkl_vec_fastident_enabled(void);   /* 1 between fastident_enable and quiesce */
int  lkl_vec_fastfutex_enabled(void);   /* 1 between fastfutex_enable and quiesce */

struct lkl_vec_fast_stats {
    lkl_u64 hits;               /* answered by the fast path (all five calls) */
    lkl_u64 refused;            /* fell back to the ordinary path (any reason) */
    lkl_u64 refused_fault;      /* ... because the copyout of an output faulted (systematic refusal of a page class shows here) */
    lkl_u64 refused_policy;     /* ... because Linux-side admission (policy / return work) refused, at bind or recheck */
    lkl_u64 per_call[5];        /* hits per call: gettimeofday, time, clock_gettime, clock_getres, getcpu */
    /* The identity table (own counters: hits/refused above are the time table's).  A refusal is always the ordinary Linux entry's job. */
    lkl_u64 ident_per_call[LKL_FAST_IDENT_CALLS];   /* hits per call: getpid, gettid, getppid, getuid, geteuid, getgid, getegid */
    lkl_u64 ident_refused;      /* every refusal below, plus the native ones (kick, signal, exit, DEAD, not quiet) */
    lkl_u64 ident_policy;       /* Linux policy or return work (seccomp, ptrace, audit, pending signal/work, exiting), or an invalid handle */
    lkl_u64 ident_busy;         /* a Linux lease hold was open when the attempt looked (Linux was running) */
    lkl_u64 ident_stale;        /* no snapshot for the current gate value: a lease hold ran since the task's last publication */
    lkl_u64 ident_acct;         /* uncharged native user time (a tick was due): the ordinary entry charges it first */
};
void lkl_vec_fast_stats_get(struct lkl_vec_fast_stats *out);

/* The private futex-wake table (own counters). */
struct lkl_vec_fastfutex_stats {
    lkl_u64 hits;               /* answered "0 woken" without the lease */
    lkl_u64 bitset_hits;        /* ... of which FUTEX_WAKE_BITSET */
    lkl_u64 refused;            /* every refusal below, plus the native ones (kick, signal, exit, DEAD, not quiet) */
    lkl_u64 policy;             /* Linux policy or return work, invalid handle, no mm */
    lkl_u64 nonempty;           /* the bucket had a waiter (this futex's or an unrelated one) */
    lkl_u64 acct;               /* uncharged native user time */
    lkl_u64 args;               /* unaligned / out-of-range address: the ordinary entry answers the error */
    lkl_u64 attempts;           /* wake calls that reached the table (right op, table on) */
    lkl_u64 wait_attempts;      /* FUTEX_WAIT / WAIT_BITSET that reached the table */
    lkl_u64 wait_hits;          /* ... answered -EAGAIN (the word differed, or changed during the bounded spin) without the lease */
    lkl_u64 wait_equal;         /* ... the word equalled the expected value: the caller sleeps, the ordinary entry queues it */
    lkl_u64 wait_fault;         /* ... the word or the timeout could not be read, or the timeout is invalid: the ordinary entry answers */
    lkl_u64 wait_refused;       /* ... any gate refusal (policy, accounting, address, kick, signal, DEAD) */
    lkl_u64 yield_attempts;     /* sched_yield calls that reached the table */
    lkl_u64 yield_hits;         /* ... answered 0 without the lease (nothing else runnable on the runqueue) */
    lkl_u64 yield_busy;         /* ... another task was runnable: the ordinary entry yields to it */
    lkl_u64 yield_refused;      /* ... any other refusal (policy, deadline task, accounting, kick, signal, DEAD) */
};
void lkl_vec_fastfutex_stats_get(struct lkl_vec_fastfutex_stats *out);

#endif
