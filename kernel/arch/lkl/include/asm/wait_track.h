/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_WAIT_TRACK_H
#define _ASM_LKL_WAIT_TRACK_H

#include <linux/types.h>
#include <linux/sched.h>

/*
 * Runnable-wait tracker: every task that sits on a runqueue waiting for a CPU (sched_info.last_queued != 0) has one slot in a static table from the moment it is
 * enqueued until it arrives on a CPU or leaves the queue.  The table is lock-free and the snapshot below touches nothing but that table (no task pointer, no RCU, no
 * CPU token, no Linux call), so the core's wake watchdog thread can read it from any host thread - in particular while every guest CPU is idle or stuck, which is
 * exactly when a woken task that nobody runs matters.  A woken futex waiter, a pipe reader, a timer sleeper: anything that went through try_to_wake_up() onto a
 * runqueue shows up here with the age of its wait.  Waits that never touch a runqueue (a direct-blocked endpoint woken through its host semaphore) are covered by the
 * host layer's wake watchdog instead (SEM_GRANTED).
 */
#define LKL_WAIT_TRACK_MAX 16

struct lkl_wait_track_entry {
	u32 pid;
	u32 tgid;
	u32 cpu;
	u32 pad;
	u64 age_tsc;			/* TSC cycles since the task was queued */
	char comm[16];
};

struct lkl_wait_track_snap {
	u32 version;			/* 1 */
	u32 count;			/* entries filled (<= LKL_WAIT_TRACK_MAX; `over` may be larger) */
	u32 slots;			/* table size */
	u32 tracked;			/* tasks waiting on a runqueue right now */
	u32 over;			/* of those, waiting at least min_age_tsc */
	u32 next;			/* slot to pass as `start` next time: where this snapshot stopped when it filled all LKL_WAIT_TRACK_MAX entries, else 0 */
	u64 max_age_tsc;		/* the longest wait among the tracked tasks */
	u64 now_tsc;
	u64 dropped;			/* enqueues that found no free slot in their probe window (coverage failure, cumulative) */
	struct lkl_wait_track_entry e[LKL_WAIT_TRACK_MAX];
};

/* prepare_task_switch(): does `prev`, leaving the CPU, now wait for one?  Only a non-idle task that is runnable AND still on the runqueue AND not a parked native endpoint.  A parked
 * endpoint stays TASK_RUNNING but is off the runqueue (on_rq == 0); counting it was the console false positive.  Used by kernel/sched/core.c and tested by tests/wait_track_host.c. */
static inline bool lkl_wait_track_prev_waits(bool is_idle, bool running, int on_rq, bool parked)
{
	return !is_idle && running && on_rq != 0 && !parked;
}

#ifdef CONFIG_SCHED_INFO
void lkl_wait_track_add(struct task_struct *p);
void lkl_wait_track_del(struct task_struct *p);
void lkl_wait_track_switch(struct task_struct *prev, bool prev_waits, struct task_struct *next, bool next_is_idle);
#else
static inline void lkl_wait_track_add(struct task_struct *p) { }
static inline void lkl_wait_track_del(struct task_struct *p) { }
static inline void lkl_wait_track_switch(struct task_struct *prev, bool prev_waits, struct task_struct *next, bool next_is_idle) { }
#endif

/* Counts (tracked, over, max_age, dropped) always cover the whole table; entries are the overdue ones found in slots [start, end).  When all LKL_WAIT_TRACK_MAX entries are filled,
 * `next` is the slot to pass as `start` to continue; a snapshot that does not fill them (or fills them with the last slot) returns next = 0: the sweep is complete.  Repeated calls
 * therefore walk through any number of overdue tasks, each once.  A sweep starts at 0; passing any other `start` without having walked [0, start) in the same sweep skips those slots. */
int lkl_wait_track_snapshot(struct lkl_wait_track_snap *out, u64 min_age_tsc, u32 start);

#endif /* _ASM_LKL_WAIT_TRACK_H */
