/* lkl_lease.h - the CPU-lease watchdog (core/entry/lease.c). */
#ifndef LKL_LEASE_H
#define LKL_LEASE_H
#include "lkl_core_abi.h"

/* BOOT (state about to be RUNNING): start the sampler iff threshold_ms != 0.  0 or a FreeBSD errno. */
int lkl_core_lease_start(lkl_u32 threshold_ms);
/* Teardown / failed BOOT: stop and join the sampler. EBUSY leaves its
 * resources intact so the next DEAD HALT can retry. */
int lkl_core_lease_stop(void);
/* The wake watchdog thread (core/entry/wakewd.c): always on, started by BOOT after the lease sampler, stopped (and joined) first by teardown.  EBUSY: the join timed out. */
int lkl_core_wake_watch_start(void);
int lkl_core_wake_watch_stop(void);
/* SNAPSHOT: core-owned counters (any state) ... */
void lkl_core_lease_counters(struct lkl_snap_lease *out);
/* ... and the kernel's hold histogram + live holder; run in a guarded entry, only while RUNNING. */
int lkl_core_lease_fill(void *out);
void lkl_core_ctl_lease_arm(int on);        /* BOOT: install the control-thread lease wait hooks in the kernel; teardown: remove them */
void lkl_core_ctl_mark(int on);             /* around one ctl op of a control thread: bound + make interruptible a contended lease wait */
#if LKL_CORE_TEST
void lkl_core_ctl_budget_set(lkl_u32 ms);   /* test blobs: the ctl lease budget (ms; 0 = default 10 s) */
#endif
/* Who holds the CPU lease right now (HALT quiesce failure report); lock-free peek, any state. */
struct lkl_lease_brief {
    lkl_u64 owner, count, handoffs, held_ms, pc, hold_hint, hostop_ph, hostop_ip;
    lkl_s32 pid;
    char comm[16];
    lkl_s32 run_state;              /* the holder's host td_state (4 = on a CPU, 3 = runnable, 1 = asleep, -1 unknown) */
    lkl_u32 reason;                 /* trip events: 1 = on-CPU time over the threshold, 2 = wall bound */
    lkl_u64 held_cpu_ms;            /* trip events: the hold's sampled on-CPU time */
    lkl_u32 wall_bound_ms, pad;
};
void lkl_core_lease_brief(struct lkl_lease_brief *out);
#endif
