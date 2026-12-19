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
#include "lkl_host.h"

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
    lkl_u32 have_probe;                 /* `probe` is valid: taken (target hook lkl_host_td_sched_read) for a thread that is not running and not in an entry, the only ones the watch can call stranded */
    struct lkl_host_td_sched probe;
};

/* core/proc/proc_core.c: fills up to `cap` (<= LKL_EPT_STALL_CAP) samples from the registry slice at *cursor and advances the cursor; returns the count.  Takes the proc lock
 * and, one thread at a time, the native process lock: it may block while a stuck holder keeps either (the caller is its own kthread for that reason). */
lkl_u32 lkl_proc_stall_sample(lkl_u32 *cursor, struct lkl_ept_stall_sample *out, lkl_u32 cap);

/* The per-CPU view that goes with a stranded report: for every CPU the target's scheduler model has (lkl_host_rq_cpu_read; up to LKL_HOST_RQ_CPUS), its words and, when the thread it runs
 * (`rq.cur`) or the thread chosen for it (`rq.outstanding`) is one of our endpoints, which one: `occ_*` / `sel_*` (pid 0 = none of ours: Sony's own, a core kthread, or the idle thread).  An occupant
 * is probed the same way as a stranded thread (its slice counter, whether it was told to reschedule, ...).  `pri` is the priority whose eligibility word is read.  Returns the number of CPUs filled;
 * takes the proc lock, then one native process lock at a time, like lkl_proc_stall_sample. */
struct lkl_ept_census_cpu {
    lkl_u32 cpu;
    struct lkl_host_rq_cpu rq;
    lkl_s32 occ_pid, sel_pid;
    lkl_u32 occ_ntid, sel_ntid;
    char occ_comm[16];
    lkl_u32 have_occ_probe;
    struct lkl_host_td_sched occ;
};
lkl_u32 lkl_proc_cpu_census(lkl_u32 pri, struct lkl_ept_census_cpu *out, lkl_u32 cap);

/* Start / stop of the watch's kthread (wakewd.c calls them with the wake watchdog's own lifecycle). */
int lkl_core_ept_watch_start(void);
int lkl_core_ept_watch_stop(void);

#endif
