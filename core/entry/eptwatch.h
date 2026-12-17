/*
 * eptwatch.h - the stranded-endpoint watch (core/entry/eptwatch.c).
 *
 * A guest task whose native thread is parked outside the lease (kernel/sched/core.c lkl_sched_park: /proc says R, no runqueue, no lease token wanted) is invisible to every
 * guest-side probe: its user time is only charged at its next entry.  If the host thread behind it is asleep or never dispatched, nothing in the guest or in the wake watchdog
 * names it.  This watch samples the endpoint threads (a rotating slice per tick, lock order: proc lock, then the native proc lock, never both) and prints one
 * `ps5: eptwatch` line per endpoint that has shown no progress for the ladder ages, with the host thread's state and wait channel.
 */
#ifndef LKL_EPTWATCH_H
#define LKL_EPTWATCH_H

#include "lkl_core_abi.h"

#define LKL_EPT_STALL_CAP 32u

struct lkl_ept_stall_sample {
    lkl_s32 linux_pid;                  /* the guest's task id */
    lkl_u32 ntid;                       /* native td_tid */
    lkl_s32 state, oncpu;               /* native TDS_* (1 asleep in the host kernel, 2 can run, 3 on a run queue, 4 running), td_oncpu */
    lkl_u32 in_entry;                   /* inside an entry frame (Linux code, or a host op parked out of the lease) */
    lkl_u32 phase;                      /* lkl_external_task_phase: 1 waiting in lkl_cpu_get, 2 holds the lease and binds, 3 in the body, 4 not in an entry */
    lkl_u32 have_uticks, uticks;        /* native td_uticks (user-mode statclock ticks): it moves only while the thread executes user code */
    lkl_u64 entries, nr;                /* kt->ept_entries / ept_nr: 0 unless the endpoint tracker is on */
    lkl_u32 have_wait, wait_kind;       /* the host record of the thread: what it sleeps on (LKL_HOST_WD_*'s HOST_WD_K_*: 1 word32, 2 word64, 3 mutex, 4 sem; 0 = not armed) */
    lkl_u64 wait_chan, wait_obj, wait_tsc;
    char comm[16];
};

/* core/proc/proc_core.c: fills up to `cap` (<= LKL_EPT_STALL_CAP) samples from the registry slice at *cursor and advances the cursor; returns the count.  Takes the proc lock
 * and, one thread at a time, the native process lock: it may block while a stuck holder keeps either (the caller is its own kthread for that reason). */
lkl_u32 lkl_proc_stall_sample(lkl_u32 *cursor, struct lkl_ept_stall_sample *out, lkl_u32 cap);

/* Start / stop of the watch's kthread (wakewd.c calls them with the wake watchdog's own lifecycle). */
int lkl_core_ept_watch_start(void);
int lkl_core_ept_watch_stop(void);

#endif
