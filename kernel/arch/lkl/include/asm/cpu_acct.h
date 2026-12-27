/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_CPU_ACCT_H
#define _ASM_LKL_CPU_ACCT_H

#include <linux/types.h>
#include <asm/sysprof.h>

/*
 * Always-on CPU-lease and process-lifecycle accounting.  Cumulative TSC
 * cycle counters taken with a plain rdtsc (no clock call, no new lock, no
 * logging); compiled into every LKL build and independent of LKL_PERF_LEAN,
 * PS5_HOTPATH, LKL_EXT_DIAGNOSTIC and the lease trace callback.  Read with
 * lkl_ext_user_cpu_acct_snapshot() / lkl_external_task_acct_stamps().
 */

struct lkl_external_task;
struct lkl_ext_user_regs;
struct task_struct;

/*
 * Hold kinds.  The values and the order are the supervisor's
 * enum lkl_cpu_acct_kind in include/lkl_acct.h.
 */
enum lkl_cpu_acct_hold_kind {
	LKL_CPU_ACCT_HOLD_SYSCALL = 0,	/* external-task syscall entry */
	LKL_CPU_ACCT_HOLD_FAULT,	/* external-task fault/projection/resume */
	LKL_CPU_ACCT_HOLD_EXT_OTHER,	/* other external-task entries */
	LKL_CPU_ACCT_HOLD_IRQ,		/* interrupt/softirq/timer context */
	LKL_CPU_ACCT_HOLD_KTHREAD,	/* kernel threads and workers */
	LKL_CPU_ACCT_HOLD_IDLE,		/* idle task */
	LKL_CPU_ACCT_HOLD_KINDS
};
#define LKL_CPU_ACCT_WAIT_BUCKETS 8	/* waiters 0,1,2,3-4,5-8,9-16,17-32,33+ */

/* Layout is tools/lkl/include/lkl_ext_user.h's struct lkl_cpu_acct_snapshot. */
struct lkl_cpu_acct_snapshot {
	u64 version;
	u64 gets, waits, wait_tsc, max_waiters;
	u64 holds[LKL_CPU_ACCT_HOLD_KINDS];
	u64 held_tsc[LKL_CPU_ACCT_HOLD_KINDS];
	u64 waiters_hist[LKL_CPU_ACCT_WAIT_BUCKETS];
	u64 exec_replace_count, exec_replace_tsc;
	u64 exec_image_count, exec_image_tsc;
	u64 exit_count, exit_tsc;
	u64 mm_teardown_count, mm_teardown_tsc;
};

#ifdef CONFIG_LKL_SMP
/* Layout is core/include/lkl_core_abi.h's struct lkl_snap_lease_cpu_acct. */
struct lkl_cpu_token_acct {
	u64 gets, holds, held_tsc, waits, wait_tsc;
	u64 rq_switch_count, rq_switch_tsc, rq_switch_max_tsc;
};
int lkl_cpu_token_acct_snapshot(unsigned int cpu, struct lkl_cpu_token_acct *out);
/* Sum of successful waited acquisitions by queue: 0 any-token, 1 targeted.
 * Counts and TSC cycles are read lock-free across all SMP tokens. */
void lkl_cpu_wait_kind_snapshot(u64 n[2], u64 tsc[2]);
/* Sums over all runqueues, read lock-free: runnable tasks (one idle host
 * carrier per CPU included), load-contributing sleepers, parked endpoints. */
void lkl_sched_load_snapshot(s64 *running, s64 *uninterruptible, u64 *parked);
#endif

/* Layout is tools/lkl/include/lkl_ext_user.h's struct lkl_ext_acct_stamps. */
struct lkl_ext_acct_stamps {
	u64 enter_tsc, acquired_tsc, released_tsc;
};

/* Layout is tools/lkl/include/lkl_ext_user.h's struct lkl_cpu_acct_site. */
struct lkl_cpu_acct_site {
	u64 pc, caller_pc;
	u64 holds, held_tsc;
};

/* Lifecycle intervals timed by the exec/exit/mm teardown code. */
enum lkl_cpu_acct_life {
	LKL_CPU_ACCT_LIFE_EXEC_REPLACE,	/* begin_new_exec: point of no return */
	LKL_CPU_ACCT_LIFE_EXEC_IMAGE,	/* do_execveat_common (includes replace) */
	LKL_CPU_ACCT_LIFE_EXIT,		/* do_exit */
	LKL_CPU_ACCT_LIFE_MM_TEARDOWN	/* exit_mmap */
};

static __always_inline u64 lkl_cpu_acct_tsc(void)
{
#if defined(__x86_64__)
	u32 low, high;

	asm volatile("rdtsc" : "=a" (low), "=d" (high));
	return ((u64)high << 32) | low;
#else
	return 0;
#endif
}

/*
 * The caller holds the CPU lease and just entered it: declare the kind of
 * the hold.  Only the outermost entry classifies a hold; a nested entry made
 * while the hold is open leaves it alone.
 */
void lkl_cpu_acct_hint(enum lkl_cpu_acct_hold_kind kind);
/*
 * TSC at which the caller's just-completed lkl_cpu_get() acquired the lease
 * (a fresh reading when that get was nested).  Caller holds the lease.
 */
u64 lkl_cpu_acct_acquired_tsc(void);
u64 lkl_cpu_acct_handoff_tsc(void);
/* Called by the incoming thread just after dropping the inherited rq lock. */
void lkl_cpu_acct_switch_window(u64 tsc);
/* Add one finished lifecycle interval (caller runs Linux code). */
void lkl_cpu_acct_life_add(enum lkl_cpu_acct_life which, u64 cycles);

int lkl_ext_user_cpu_acct_snapshot(struct lkl_cpu_acct_snapshot *out);
int lkl_thread_cap_snapshot(u64 out[6]);
int lkl_external_task_acct_stamps(struct lkl_external_task *task,
				  struct lkl_ext_acct_stamps *out);
/* Stamp storage inside the handle, or NULL for an invalid handle. */
struct lkl_ext_acct_stamps *lkl_external_task_acct_slot(
	struct lkl_external_task *task);
/*
 * lkl_ext_user_begin()/lkl_ext_user_end() that also classify the hold and
 * stamp the handle's enter/acquired/released TSCs (syscall/fault entries).
 */
int lkl_ext_user_begin_acct(struct lkl_external_task *task,
			    enum lkl_cpu_acct_hold_kind kind);
void lkl_ext_user_end_acct(struct lkl_external_task *task);

/*
 * lkl_ext_user_resume() that completes a fault entry: same hold kind, but
 * only extends the handle's release stamp (see lkl_ext_user_page_fault()).
 * The CPU-held form must not acquire a recursive CPU lease.
 */
long lkl_ext_user_resume_chained(struct lkl_external_task *task,
				 struct lkl_ext_user_regs *regs);
long lkl_ext_user_resume_chained_cpu_held(struct lkl_external_task *task,
					  struct lkl_ext_user_regs *regs);

int lkl_cpu_acct_ext_other_sites(struct lkl_cpu_acct_site *out,
				 unsigned int max, unsigned long *base);

/*
 * Sub-step accounting of a syscall lease hold (external-task syscall entries).
 * Stamps live in the task handle: [0] lease acquired, [1] bind and
 * switch_to_host_task done, [2] xstate/register import done, [3] syscall body
 * entered, [4] body returned, [5] signal/xstate export and uaccess resets
 * done; the committer passes [6], the moment before the lease is released.
 */
#define LKL_CPU_ACCT_STEP_STAMPS 6
#define LKL_CPU_ACCT_STEPS 6
/* Body shorter than this many TSC cycles = "short" class (class 0). */
#define LKL_CPU_ACCT_STEP_SHORT_BODY 65536
struct lkl_cpu_acct_steps {
	u64 version;
	u64 count[2];
	u64 cycles[2][LKL_CPU_ACCT_STEPS];
};
#ifdef CONFIG_LKL_PROFILING
u64 *lkl_external_task_acct_steps_slot(struct lkl_external_task *task);
#else	/* NULL: every stamp and what reads it is compiled out */
static inline u64 *lkl_external_task_acct_steps_slot(struct lkl_external_task *task) { return NULL; }
#endif
/* Per-syscall recorder (lkl_cpu_prof_configure bit 3): 1 and out[0..7] of the task's last syscall (valid once), 0 otherwise.  out[0..5] = the step stamps; out[6] = the ns the task itself ran Linux code during the entry
 * (delta of its se.sum_exec_runtime: excludes every sleep, with or without the lease released; 0 = unknown); out[7] = 1 when the task is the microbenchmark thread (comm "sclat", which gets the per-stage histograms). */
#define LKL_SCLAT_OUT 8
int lkl_external_task_sclat_get(struct lkl_external_task *task, u64 *out);
void lkl_sclat_enable(int on);
void lkl_sclat_save(struct lkl_external_task *task, const u64 *step, bool sclat);	/* lease held: copy the step stamps (published by lkl_sclat_done) */
void lkl_sclat_done(struct lkl_external_task *task, u64 held_ns);	/* after the lease release: add the entry's own run time and publish for lkl_external_task_sclat_get() */
/* Caller holds the lease; consumes @step (clears [4]).  No-op when no body ran. */
void lkl_cpu_acct_steps_commit(u64 *step, u64 release);
int lkl_cpu_acct_syscall_steps(struct lkl_cpu_acct_steps *out);

/* Always-on per-syscall stage profile (asm/sysprof.h).  lkl_sysprof_syscall_hold: the lease is held, before the commit consumes the stamps; returns 1 when the call was counted.
 * lkl_sysprof_syscall_released: after the lease release, the two stages only known then (kept in the handle for the task's next hold).  lkl_sysprof_snapshot: sums the tokens' tables. */
#ifdef CONFIG_LKL_PROFILING
struct lkl_sysprof_pending *lkl_external_task_sysprof_slot(struct lkl_external_task *task);
int lkl_sysprof_syscall_hold(struct lkl_external_task *task, u64 nr, const u64 *step);
void lkl_sysprof_syscall_released(struct lkl_external_task *task, u64 export_done, u64 release_begins, u64 returned);
int lkl_sysprof_snapshot(struct lkl_sysprof *out);
#else
static inline struct lkl_sysprof_pending *lkl_external_task_sysprof_slot(struct lkl_external_task *task) { return NULL; }
static inline int lkl_sysprof_syscall_hold(struct lkl_external_task *task, u64 nr, const u64 *step) { return 0; }
static inline void lkl_sysprof_syscall_released(struct lkl_external_task *task, u64 export_done, u64 release_begins, u64 returned) { }
#endif

/*
 * switch_to_host_task() accounting (every caller; the lease is held):
 * how a bind reached the task and where the time of a real switch goes.
 * Paths: 0 same (current is already the task: nothing to do), 1 jump (the
 * calling host thread schedule()s through a setjmp'd frame and re-posts its
 * own scheduling semaphore). Path 2 is reserved. For
 * the switching path, cycles are split into wake (wake_up_process),
 * sched (the schedule() round trip up to the new task running) and tail
 * (schedule_tail).
 */
#define LKL_CPU_ACCT_SWITCH_PATHS 3
struct lkl_cpu_acct_switch {
	u64 version;
	u64 count[LKL_CPU_ACCT_SWITCH_PATHS];
	u64 wake_tsc[LKL_CPU_ACCT_SWITCH_PATHS];
	u64 sched_tsc[LKL_CPU_ACCT_SWITCH_PATHS];
	u64 tail_tsc[LKL_CPU_ACCT_SWITCH_PATHS];
	/*
	 * Jump path only, split of the sched_tsc time: pre = schedule() core up
	 * to __switch_to (dequeue, pick, context_switch prologue), glue =
	 * __switch_to's lkl_cpu_change_owner + sem_up, post = longjmp back plus
	 * the self sem_down.  Counted only for jump binds whose switch ran the
	 * native __switch_to path.
	 */
	u64 jump_split_count;
	u64 jump_pre_tsc, jump_glue_tsc, jump_post_tsc;
};
int lkl_cpu_acct_switch_steps(struct lkl_cpu_acct_switch *out);

/*
 * Bind decomposition (core profiler, lkl_cpu_prof_configure bit 3; docs/PS5_SYSCALL_TIMING.md).  Counted by switch_to_host_task(): `from` = what rq->curr / current was when a bind
 * had to switch (path 1), `calls` split by entry kind; the sched_* sums split the schedule() a bind runs through: jb = after wake_up_process until __schedule() starts (thread_sched_jb,
 * schedule() prologue), pick = __schedule() entry to pick_next_task done (put_prev + pick), sw = pick done to __switch_to entered (psi, switch_mm, prepare_task_switch).
 */
#define LKL_BIND_NSW 5
#define LKL_BIND_MID_COMM 10
#define LKL_BIND_WAKE_STATES 6
struct lkl_bind_why {
	u64 version;
	u64 calls, entry_calls, nonentry_calls;
	u64 same;		/* current == task: no switch */
	u64 from_idle, from_kthread, from_parked, from_other;
	u64 fresh_child;
	u64 sched_n, sched_jb_tsc, sched_pick_tsc, sched_sw_tsc;
	/* Per number of task switches the bind's schedule() round trip went through (nr_switches delta woke -> resumed): bucket 0 = 1 (the task was picked first, the machinery
	 * alone), 1 = 2, 2 = 3, 3 = 4..7, 4 = 8+ (other runnable kernel contexts ran first: the bind thread slept on the baton while they held the lease).  tot = woke -> resumed
	 * (everything, incl. those contexts); jb/pick/sw as above, only for the binds whose stamps are valid (valid[b]); for b >= 1 they are the LAST schedule()'s stamps. */
	u64 nsw_n[LKL_BIND_NSW], nsw_tot[LKL_BIND_NSW], nsw_valid[LKL_BIND_NSW], nsw_jb[LKL_BIND_NSW], nsw_pick[LKL_BIND_NSW], nsw_sw[LKL_BIND_NSW];
	/* The switches a bind's schedule() went through to a task that is NOT the one being bound (__switch_to while a bind is in flight), by what the next task was: a kernel
	 * thread, a parked external task (user code outside the lease), the idle host task, anything else.  And the wake_up_process() the bind still had to make (the task was not
	 * TASK_RUNNING / not queued).  mid_comm[]: the comm and count of the kernel threads / other tasks that ran, first LKL_BIND_MID_COMM distinct names. */
	u64 mid_kthread, mid_parked, mid_idle, mid_other;
	u64 wake_n, wake_state_other;			/* the binds that had to wake the task, and those whose __state was not among the first LKL_BIND_WAKE_STATES values */
	struct { u64 state, n; } wake_state[LKL_BIND_WAKE_STATES];
	struct { char comm[16]; u64 n; } mid_comm[LKL_BIND_MID_COMM];
	/* WHO binds: the ten most frequent comms of the tasks whose bind had to switch (path 1), space-saving table (same shape as mid_comm). */
	struct { char comm[16]; u64 n; } who_comm[LKL_BIND_MID_COMM];
	/* The same binds by comm CLASS, exact (the space-saving table above inherits counts, so a flat tail is meaningless): 0 lkl-* (launcher, umh), 1 kworker, 2 ksoftirqd, 3 idle_host_task, 4 rcu*, 5 other. */
	u64 who_class[6];
};
int lkl_bind_why_snapshot(struct lkl_bind_why *out);

/*
 * Context-switch trace (profiling bit 64 / LKL_TARGET_SWTRACE, default off): the last LKL_SWTRACE_KEEP switches in which the previous or the next task is named
 * "wakecount" (fixtures/wakecount.c: the guest test whose switch counts per primitive are in docs/PS5_SYSCALL_TIMING.md section 10).  Recorded by __switch_to under the CPU lease.
 * flags: 1 a bind is in flight, 2 prev is parked, 4 jump switch (TIF_SCHED_JB), 8 prev on the runqueue, 16 next is the task being bound, 32 prev ext-user active (inside an entry).
 */
#define LKL_SWTRACE_RING 1024
#define LKL_SWTRACE_KEEP 64
struct lkl_swtrace_rec {
	u64 tsc;
	char pc[16], nc[16];
	s32 ppid, npid;
	u32 pstate, nstate, flags;
	u32 pad;
};
struct lkl_swtrace {
	u64 version, seq, n;
	struct lkl_swtrace_rec rec[LKL_SWTRACE_KEEP];
};
int lkl_swtrace_snapshot(struct lkl_swtrace *out);
void lkl_swtrace_enable(int on);
void lkl_bind_prof_enable(int on);
void lkl_rcu_nowake_enable(int on);

/*
 * True lease occupancy.  While the lease is held, the task that is current
 * is the one running Linux code; a task that sleeps (even with other tasks
 * running inside the same hold) is not.  The lease owner's time is therefore
 * sliced at every task switch and at the outermost release, and each slice
 * is charged to the key of the task that ran it: the syscall number of an
 * external-task syscall, or one of the classes below.  run_tsc[key] is the
 * exclusive on-CPU time (sleeps excluded), segs[key] the number of slices.
 */
#define LKL_CPU_ACCT_KEYS 520
#define LKL_CPU_ACCT_KEY_FAULT 512	/* fault / projection / resume entries */
#define LKL_CPU_ACCT_KEY_EXTOTHER 513	/* bind/import/export/other entries */
#define LKL_CPU_ACCT_KEY_KTHREAD 514	/* kernel threads */
#define LKL_CPU_ACCT_KEY_IDLE 515	/* idle task */
/* Stages of a syscall/fault entry's lease hold, in order (keys, not tasks). */
#define LKL_CPU_ACCT_KEY_BIND 516	/* lease acquired -> task bound/switched in */
#define LKL_CPU_ACCT_KEY_IMPORT 517	/* xstate/regs import -> body entered */
#define LKL_CPU_ACCT_KEY_EXPORT 518	/* body returned -> signals/xstate/flush */
#define LKL_CPU_ACCT_KEY_UNBIND 519	/* unbind -> lease release */
struct lkl_cpu_acct_runs {
	u64 version;
	u64 run_tsc[LKL_CPU_ACCT_KEYS];
	u64 segs[LKL_CPU_ACCT_KEYS];
};
int lkl_cpu_acct_runs_snapshot(struct lkl_cpu_acct_runs *out);

/*
 * Per-key (syscall number / LKL_CPU_ACCT_KEY_*) slice maxima and the recent SLOW slices (>= LKL_CPU_ACCT_SLOW_TSC cycles, ~21 ms at 1.6 GHz): the
 * longest single slice of each key, how many slow slices each key had, and a ring of the last LKL_CPU_ACCT_SLOW_RING slow slices with the longest
 * bracketed host operation (LKL_CPU_HOSTOP) that ran inside the slice (what the slow slice was waiting on in the host; 0 = no bracketed host op).
 * Always on: one compare per slice close and one TSC read per bracketed host op.
 */
#define LKL_CPU_ACCT_SLOW_TSC (1ULL << 25)
#define LKL_CPU_ACCT_SLOW_RING 32
struct lkl_cpu_acct_slow {
	u64 run, end_tsc;	/* slice cycles; TSC at its close */
	u64 host_dur, host_ip, host_a, host_b;	/* longest bracketed host op inside the slice (cycles, call site, args) */
	u32 key, host_ph;
	char comm[16];
};
struct lkl_cpu_acct_keystat {
	u64 version;
	u64 run_max[LKL_CPU_ACCT_KEYS];
	u64 slow_n[LKL_CPU_ACCT_KEYS];
	u64 ring_n;		/* slow slices ever recorded; entry i is ring[i % LKL_CPU_ACCT_SLOW_RING] */
	struct lkl_cpu_acct_slow ring[LKL_CPU_ACCT_SLOW_RING];
};
int lkl_cpu_acct_keystat_snapshot(struct lkl_cpu_acct_keystat *out);

/*
 * Futex accounting (core profiler, PS5; switched with lkl_cpu_prof_configure bit 1).  Every futex syscall entry (nr 202 and the futex2 numbers) is timed around the real handler with the
 * CPU lease held (so the plain counters are serialised by the lease; the reader copies them racily): cycles = the whole handler, which for a WAKE / a WAIT that returns -EAGAIN is the
 * time the lease was held, and for a WAIT that sleeps includes the sleep.  Groups: 0 WAKE (WAKE, WAKE_BITSET, WAKE_OP, futex_wake), 1 WAIT (WAIT, WAIT_BITSET, futex_wait, futex_waitv),
 * 2 REQUEUE, 3 PI (LOCK_PI, UNLOCK_PI, TRYLOCK_PI, LOCK_PI2, *_REQUEUE_PI), 4 other.  Classes: WAKE 0 woke nobody (the return value 0), 1 woke >= 1, 2 error; WAIT 0 returned 0, 1 -EAGAIN
 * (the word had changed: no sleep), 2 -ETIMEDOUT, 3 -EINTR / -ERESTART*, 4 other error; REQUEUE 0 ok, 1 -EAGAIN, 2 other error; PI 0 ok, 1 -EAGAIN, 2 -ETIMEDOUT, 3 other error; other 0 ok, 1 error.
 * `who`: the issuing thread's comm (task->comm: the Linux thread name) with its call counts.
 */
#define LKL_FUTEX_GROUPS 5
#define LKL_FUTEX_CLASSES 5
#define LKL_FUTEX_ISSUERS 48
struct lkl_futex_issuer {
	char comm[16];
	u64 calls, wake0, wait_calls, wait_eagain, cycles;	/* cycles: all of this issuer's entries (a sleeping WAIT counts its sleep) */
	u64 nb_calls, nb_cycles;				/* the non-sleeping ones (WAKE of any outcome and WAIT -EAGAIN): the lease-held time */
};
struct lkl_futex_acct {
	u64 version;
	u64 n[LKL_FUTEX_GROUPS][LKL_FUTEX_CLASSES];
	u64 cycles[LKL_FUTEX_GROUPS][LKL_FUTEX_CLASSES];
	u64 max[LKL_FUTEX_GROUPS][LKL_FUTEX_CLASSES];
	u64 priv, shared;		/* FUTEX_PRIVATE_FLAG set / clear */
	u64 who_over;			/* issuers that took over the entry of the least active one (Space-Saving: a full table keeps the heavy hitters; their calls are an upper bound) */
	struct lkl_futex_issuer who[LKL_FUTEX_ISSUERS];
};
void lkl_futex_acct_enable(int on);
int lkl_futex_acct_snapshot(struct lkl_futex_acct *out);

/*
 * Stack samples of the running lease holder (core profiler, PS5).  A sampling thread cannot read the registers of a thread that is running on another
 * CPU, so it ASKS the holder: lkl_cpu_sample_request() sets a flag, and the holder takes the sample itself at its next poll point (lkl_cpu_poll_irqs:
 * every irq enable / spin_unlock_irqrestore in Linux code, and the cond_resched courtesy check): a conservative scan of its own host stack, from the
 * poll frame up to the end of the same 4 KiB page (always mapped; never beyond the stack), keeping the words that point into [text_lo, text_hi) (the
 * blob's code, set by lkl_cpu_sample_configure) as probable return addresses, innermost first.  A request that is not taken within one sampling
 * period is counted as `missed`: the holder ran that long without reaching a poll point.  Off (text_hi == 0) until configured.
 */
#define LKL_CPU_SAMPLE_DEPTH 10
#define LKL_CPU_SAMPLE_RING 64
struct lkl_cpu_sample {
	u64 tsc;
	u64 pc[LKL_CPU_SAMPLE_DEPTH];
	u32 key, n;
	char comm[16];
};
struct lkl_cpu_samples {
	u64 version, requested, taken, missed, wr;	/* entry i of the ring is ring[i % LKL_CPU_SAMPLE_RING] for i < wr */
	struct lkl_cpu_sample ring[LKL_CPU_SAMPLE_RING];
};
/*
 * Workqueue time per work function (wq_acct.c; lkl_cpu_prof_configure bit 2): one row per distinct function, filled by the workqueue_execute_start/end tracepoints.  wall = every item
 * (a blocked item's sleep included), run = the items that finished without a context switch of their worker, n_switched = the items that did not.  Readers copy racily.
 */
#define LKL_WQ_ROWS 48
struct lkl_wq_row {
	u64 func, n, wall, run, max, n_switched;
};
struct lkl_wq_acct {
	u64 version;
	u64 run_overflow, row_overflow;
	struct lkl_wq_row row[LKL_WQ_ROWS];
};
void lkl_wq_acct_enable(int on);
int lkl_wq_acct_snapshot(struct lkl_wq_acct *out);
void lkl_cpu_prof_configure(unsigned int flags);
void lkl_cpu_sample_configure(unsigned long text_lo, unsigned long text_hi);
#if defined(CONFIG_LKL_SMP) && defined(LKL_PS5_TOKEN_SAMPLER)
bool lkl_cpu_sample_request_cpu(unsigned int nr, unsigned long owner);
void lkl_cpu_sample_missed_cpu(unsigned int nr);
int lkl_cpu_samples_snapshot_cpu(unsigned int nr, u64 seen, struct lkl_cpu_samples *out);
#else
bool lkl_cpu_sample_request(void);
void lkl_cpu_sample_missed(void);
int lkl_cpu_samples_snapshot(struct lkl_cpu_samples *out);
#endif

/*
 * Lease hold duration histogram per hold kind: bucket b counts holds whose
 * duration in TSC cycles has b significant bits (b = 0 is zero cycles; bucket
 * b covers [2^(b-1), 2^b)).  max_* describe the longest hold seen: its
 * cycles, kind, the key of the task that released it, and how many task
 * switches happened inside it (a hold may chain several tasks).
 */
#define LKL_CPU_ACCT_HIST_BUCKETS 48
struct lkl_cpu_acct_holdhist {
	u64 version;
	u64 count[LKL_CPU_ACCT_HOLD_KINDS][LKL_CPU_ACCT_HIST_BUCKETS];
	u64 tsc[LKL_CPU_ACCT_HOLD_KINDS][LKL_CPU_ACCT_HIST_BUCKETS];
	u64 max_tsc, max_kind, max_key, max_switches;
	u64 switches;	/* task switches inside holds, total */
};
int lkl_cpu_acct_holdhist_snapshot(struct lkl_cpu_acct_holdhist *out);

/* Key of the task that is running a syscall: set by the syscall entries. */
#define LKL_CPU_ACCT_SET_KEY(task, key) ((task)->thread.acct_key = (key) + 1)

/*
 * Sub-step phases of the long lease holders.  wall = cycles from begin to
 * end, off = of those, cycles the task was switched out (sleeping or waiting
 * for the lease); wall - off is the time it really ran with the lease.
 */
enum lkl_cpu_acct_phase {
	LKL_CPU_ACCT_PH_EXIT_PRE,	/* do_exit: entry up to exit_mm */
	LKL_CPU_ACCT_PH_EXIT_MM,	/* exit_mm (mmput -> exit_mmap) */
	LKL_CPU_ACCT_PH_EXIT_FILES,	/* exit_sem .. exit_thread */
	LKL_CPU_ACCT_PH_EXIT_NOTIFY,	/* perf/cgroup exit, exit_notify */
	LKL_CPU_ACCT_PH_MM_NOTIFIER_REL,/* exit_mmap: mmu_notifier_release */
	LKL_CPU_ACCT_PH_MM_UNMAP,	/* exit_mmap: unmap_vmas */
	LKL_CPU_ACCT_PH_MM_PGTABLES,	/* exit_mmap: free_pgtables */
	LKL_CPU_ACCT_PH_MM_VMAS,	/* exit_mmap: remove_vma loop, destroy */
	LKL_CPU_ACCT_PH_MADV_TOTAL,	/* do_madvise (managed mm) */
	LKL_CPU_ACCT_PH_MADV_PREP,	/* madvise rehome + prepare_unmap */
	LKL_CPU_ACCT_PH_MADV_ZAP,	/* madvise zap_page_range_single */
	LKL_CPU_ACCT_PH_MADV_PROJ,	/* madvise project_mm_range */
	LKL_CPU_ACCT_PH_OP_PROJECT,	/* host projection ops: project */
	LKL_CPU_ACCT_PH_RESERVED_13,
	LKL_CPU_ACCT_PH_OP_RELEASE,	/* ops: release (native vmspace) */
	LKL_CPU_ACCT_PH_RESERVED_15,
	LKL_CPU_ACCT_PH_OP_ATTACH,	/* ops: attach */
	/* Native page-fault entry (patch 0314). */
	LKL_CPU_ACCT_PH_PF_TOTAL,	/* whole fault entry with the lease held */
	LKL_CPU_ACCT_PH_PF_MMFAULT,	/* handle_mm_fault */
	LKL_CPU_ACCT_PH_PF_POPULATE,	/* project_fault_page: populate_block */
	LKL_CPU_ACCT_PH_PF_REHOME,	/* project_fault_page: rehome_block */
	LKL_CPU_ACCT_PH_PF_LOOKUP,	/* project_fault_page: slot lookups */
	LKL_CPU_ACCT_PH_PF_AROUND,	/* project_fault_around */
	LKL_CPU_ACCT_PH_PF_FLUSH,	/* flush of pending ops before project */
	LKL_CPU_ACCT_PH_PF_PROJECT,	/* project_ops of the fault (host op) */
	LKL_CPU_ACCT_PH_PREFETCH_EXEC,	/* lkl_ext_user_prefetch_exec */
	/* fork/clone of a managed mm (aux: VMAs / pages) */
	LKL_CPU_ACCT_PH_CLONE_TOTAL,	/* copy_process */
	LKL_CPU_ACCT_PH_CLONE_DUPMM,	/* dup_mmap (aux: parent map_count) */
	LKL_CPU_ACCT_PH_CLONE_COPYPTE,	/* copy_page_range per VMA (aux: pages) */
	LKL_CPU_ACCT_PH_CLONE_ANONFORK,	/* anon_vma_fork per VMA */
	/* page-cache fault of a managed mm */
	LKL_CPU_ACCT_PH_FILEMAP_FAULT,	/* filemap_fault (aux: 1 = major) */
	LKL_CPU_ACCT_PH_FILEMAP_RA,	/* do_{sync,async}_mmap_readahead */
	/* more fork detail (patch 0318) */
	LKL_CPU_ACCT_PH_CLONE_NOTIF_START, /* copy_page_range mmu_notifier start */
	LKL_CPU_ACCT_PH_CLONE_NOTIF_END,   /* copy_page_range mmu_notifier end */
	LKL_CPU_ACCT_PH_CLONE_HOSTOP,	/* host project ops made during dup_mmap
					 * (aux: host calls; wall: their time) */
	/* page allocator slow path (aux: order) */
	LKL_CPU_ACCT_PH_ALLOC_SLOW,	/* __alloc_pages_slowpath, whole */
	LKL_CPU_ACCT_PH_ALLOC_COMPACT,	/* direct compaction */
	LKL_CPU_ACCT_PH_ALLOC_RECLAIM,	/* direct reclaim */
	/* page-lifetime tripwires (patch 0320): count = hits, aux_sum = sum of
	 * the offending pfns, longest's aux = the last pfn */
	LKL_CPU_ACCT_PH_TRIP_BLOCKFREE,	/* block_free of a pinned page with
					 * page_count 0 (put skipped) */
	LKL_CPU_ACCT_PH_TRIP_PTEREF0,	/* PTE installed for a page with
					 * page_count 0 */
	/* patch 0322 */
	LKL_CPU_ACCT_PH_KTHREAD_COURTESY, /* kernel thread slept at cond_resched
					 * to let blocked lease waiters in
					 * (wall: slept; aux: waiters) */
	LKL_CPU_ACCT_PH_RESERVED_41,
	/* patch 0326: munmap / VMA-removal stages of managed mms (also run for
	 * MAP_FIXED replacement and exec through vms_*) */
	LKL_CPU_ACCT_PH_MUNMAP_TOTAL,	/* __vm_munmap incl. lock wait (aux: host
					 * project calls made inside) */
	LKL_CPU_ACCT_PH_MUNMAP_LOCK,	/* mmap_write_lock_killable wait */
	LKL_CPU_ACCT_PH_MUNMAP_GATHER,	/* vms_gather_munmap_vmas: prepare_unmap
					 * (host), split, detach */
	LKL_CPU_ACCT_PH_MUNMAP_ZAP,	/* unmap_vmas incl. notifier START
					 * (aux: pages) */
	LKL_CPU_ACCT_PH_MUNMAP_PGTABLES, /* free_pgtables */
	LKL_CPU_ACCT_PH_MUNMAP_TLBFINISH, /* tlb_finish_mmu: notifier END,
					 * flush, block_reconcile */
	LKL_CPU_ACCT_PH_MUNMAP_REMOVE,	/* remove_vma loop (aux: vmas) */
	LKL_CPU_ACCT_PH_MUNMAP_HOSTOPS,	/* host project ops made inside one
					 * munmap (wall: their time, aux: calls) */
	/* direct reclaim by caller class (patch 0326); aux = the caller's
	 * accounting key (syscall number, 512 fault, 514 kthread) */
	LKL_CPU_ACCT_PH_RECLAIM_SYSCALL,
	LKL_CPU_ACCT_PH_RECLAIM_FAULT,
	LKL_CPU_ACCT_PH_RECLAIM_KTHREAD,
	LKL_CPU_ACCT_PH_RECLAIM_OTHER,
	/* patch 0329 */
	LKL_CPU_ACCT_PH_TIMER_SET,	/* clockevent set_next_event: host
					 * timer_set_oneshot (aux: delta ns >> 10) */
	LKL_CPU_ACCT_PH_TIMER_SHUTDOWN,	/* clockevent shutdown (timer_free) */
	LKL_CPU_ACCT_PH_RQ_SWITCH_WINDOW, /* sum and max: sem_up(next) -> rq unlock */
	LKL_CPU_ACCT_PH_RESERVED_57,
	
	LKL_CPU_ACCT_PH_ANON_PREP,	/* vmf_anon_prepare (anon_vma) */
	LKL_CPU_ACCT_PH_RESERVED_59,
	LKL_CPU_ACCT_PH_ANON_ALLOC,	
	LKL_CPU_ACCT_PH_ANON_CHARGE,	/* 4x mem_cgroup_charge + swaprate throttle */
	LKL_CPU_ACCT_PH_ANON_COMMIT,	/* pte lock .. rmap/lru/set_ptes/mmu_cache */
	LKL_CPU_ACCT_PH_ANON_TOTAL,	/* do_anonymous_page, whole (managed mm) */
	/*
	 * Fork/exec/exit route stamps (patch 0334); names match
	 * local://fork-exec-route.md.  wall = TSC cycles, off = of those the
	 * task was switched out; aux as noted.
	 */
	LKL_CPU_ACCT_PH_RT_LEASE_WAIT,	/* route syscall: lease wait (aux: nr) */
	LKL_CPU_ACCT_PH_CLONE_PRE,	/* __copy_process start -> copy_mm */
	LKL_CPU_ACCT_PH_CLONE_COPYMM,	/* copy_mm (dup_mm incl.) */
	LKL_CPU_ACCT_PH_CLONE_MMINIT,	/* dup_mm: mm_init + ext mm_init */
	LKL_CPU_ACCT_PH_CLONE_MMLOCK,	/* dup_mmap: mmap_write_lock(oldmm) */
	LKL_CPU_ACCT_PH_CLONE_BATCHEND,	/* dup_mmap: fork_batch_end (reconcile
					 * + host flush) */
	LKL_CPU_ACCT_PH_CLONE_COPYTHREAD, /* copy_thread */
	LKL_CPU_ACCT_PH_CLONE_KTAIL,	/* kernel_clone: copy_process returned
					 * -> child deferred (pid, vfork) */
	LKL_CPU_ACCT_PH_CLONE_ADOPT,	/* post_syscall: adopt_task (child
					 * handle + lifecycle publish) */
	LKL_CPU_ACCT_PH_CHILD_BIND,	/* first bind of the TASK_NEW child:
					 * wake_up_new_task .. first schedule */
	LKL_CPU_ACCT_PH_EXEC_BPRM,	/* alloc_bprm (open + bprm_mm_init) */
	LKL_CPU_ACCT_PH_EXEC_MMINIT,	/* bprm_mm_init (new mm + temp stack) */
	LKL_CPU_ACCT_PH_EXEC_STRINGS,	/* count/copy_strings argv+envp */
	LKL_CPU_ACCT_PH_EXEC_BINPRM,	/* bprm_execve (handler search, ELF
					 * load incl. begin_new_exec) */
	LKL_CPU_ACCT_PH_EXEC_ELFHDR,	/* load_elf_binary entry -> before
					 * begin_new_exec (header/interp reads) */
	LKL_CPU_ACCT_PH_EXEC_DETHREAD,	/* begin_new_exec: de_thread */
	LKL_CPU_ACCT_PH_EXEC_MMAP,	/* exec_mmap incl. old mm mmput
					 * (aux: 1 old mm freed here) */
	LKL_CPU_ACCT_PH_EXEC_ARGPAGES,	/* setup_arg_pages */
	LKL_CPU_ACCT_PH_EXEC_ELFLOAD,	/* ELF segment mapping loop */
	LKL_CPU_ACCT_PH_EXEC_INTERP,	/* load_elf_interp */
	LKL_CPU_ACCT_PH_EXEC_TABLES,	/* create_elf_tables */
	LKL_CPU_ACCT_PH_EXEC_FINISH,	/* finalize_exec + START_THREAD */
	LKL_CPU_ACCT_PH_EXIT_TAIL,	/* do_exit after exit_notify -> dead */
	LKL_CPU_ACCT_PH_EXIT_REACQ,	/* exiting task: lease re-acquire wait */
	LKL_CPU_ACCT_PH_EXIT_POST,	/* lkl_ext_user_post_exit */
	LKL_CPU_ACCT_PH_REAP_RELEASE,	/* wait_task_zombie: release_task */
	/* patch 0336: attach_vmspace sub-stamps */
	LKL_CPU_ACCT_PH_ATT_BEGIN,	/* attach_vmspace: lease acquire wait */
	LKL_CPU_ACCT_PH_ATT_NOTIFIER,	/* mmu_notifier_get (mm_take_all_locks) */
	LKL_CPU_ACCT_PH_ATT_STACK,	/* lkl_ext_user_prepare_initial_stack */
	/* inside lkl_ext_user_fault_block, anonymous (patch 0337) */
	LKL_CPU_ACCT_PH_FB_PREP,	/* anon_prepare + pte_alloc */
	LKL_CPU_ACCT_PH_FB_BLOCK,	/* lkl_ext_user_block_prepare incl. rehome/stale
					 * retries (aux 1: a rehome/stale path ran) */
	LKL_CPU_ACCT_PH_FB_CLEAR,	/* folio_lock + pte lock + clear_user_highpage */
	LKL_CPU_ACCT_PH_FB_CHARGE,	/* memcg charge + throttle */
	LKL_CPU_ACCT_PH_FB_COMMIT,	/* pte lock .. block_commit/rmap/lru/set_ptes */
	LKL_CPU_ACCT_PH_RESERVED_98,
	LKL_CPU_ACCT_PH_RESERVED_99,
	LKL_CPU_ACCT_PH_RESERVED_100,
	LKL_CPU_ACCT_PH_RESERVED_101,
	LKL_CPU_ACCT_PH_RESERVED_102,
	
	LKL_CPU_ACCT_PH_RESERVED_103,
	LKL_CPU_ACCT_PH_RESERVED_104,
	LKL_CPU_ACCT_PH_RESERVED_105,
	LKL_CPU_ACCT_PH_RESERVED_106,
	LKL_CPU_ACCT_PH_RESERVED_107,
	LKL_CPU_ACCT_PH_RESERVED_108,
	LKL_CPU_ACCT_PH_RESERVED_109,
	LKL_CPU_ACCT_PH_RESERVED_110,
	LKL_CPU_ACCT_PH_RESERVED_111,
	LKL_CPU_ACCT_PH_RESERVED_112,
	LKL_CPU_ACCT_PH_RESERVED_113,
	LKL_CPU_ACCT_PH_RESERVED_114,
	LKL_CPU_ACCT_PH_RESERVED_115,
	LKL_CPU_ACCT_PH_RESERVED_116,
	LKL_CPU_ACCT_PH_RESERVED_117,
	LKL_CPU_ACCT_PH_RESERVED_118,
	LKL_CPU_ACCT_PH_RESERVED_119,
	LKL_CPU_ACCT_PH_CLEAR_PAGE,	/* clear_page (4 KiB memset of LKL RAM) */
	LKL_CPU_ACCT_PH_CLEAR_SLOW,	/* clear_page calls slower than 8 us (host first-touch of the page) */
	LKL_CPU_ACCT_PH_COPY_PAGE,	/* copy_page (COW break) */
	LKL_CPU_ACCT_PH_COPY_SLOW,	/* copy_page calls slower than 8 us */
	LKL_CPU_ACCT_PH_PROJ_C1,	/* project host calls by op count: 1 op (aux_sum = ops) */
	LKL_CPU_ACCT_PH_PROJ_C2,	/* 2 ops */
	LKL_CPU_ACCT_PH_PROJ_C3_4,	/* 3-4 ops */
	LKL_CPU_ACCT_PH_PROJ_C5_8,	/* 5-8 ops */
	LKL_CPU_ACCT_PH_PROJ_C9_32,	/* 9-32 ops */
	LKL_CPU_ACCT_PH_PROJ_C33,	/* 33+ ops */
	LKL_CPU_ACCT_PH_PROJ_K_MAP,	/* project calls whose first op is MAP (aux_sum = ops) */
	LKL_CPU_ACCT_PH_PROJ_K_UNMAP,	/* first op UNMAP */
	LKL_CPU_ACCT_PH_PROJ_K_PROT,	/* first op PROTECT */
	LKL_CPU_ACCT_PH_PROJ_K_OTHER,	/* reserved operation class */
	LKL_CPU_ACCT_PH_COUNT
};
#define LKL_CPU_ACCT_PH_SLOTS 136
#ifdef LKL_INLINE_ANATOMY
extern u64 lkl_inl_anat_first_sw;
extern unsigned int lkl_inl_anat_nsw;
extern bool lkl_inl_anat_armed;
extern u64 lkl_inl_anat_f0, lkl_inl_anat_f1, lkl_inl_anat_f2, lkl_inl_anat_g1;
#endif
struct lkl_cpu_acct_phases {
	u64 version;
	u64 count[LKL_CPU_ACCT_PH_SLOTS];
	u64 wall_tsc[LKL_CPU_ACCT_PH_SLOTS];
	u64 off_tsc[LKL_CPU_ACCT_PH_SLOTS];
	/* Longest single instance and the size of its work (aux: pages
	 * touched/projected, ops, ...; phase specific, 0 when not recorded). */
	u64 max_tsc[LKL_CPU_ACCT_PH_SLOTS];
	u64 max_aux[LKL_CPU_ACCT_PH_SLOTS];
	u64 aux_sum[LKL_CPU_ACCT_PH_SLOTS];	/* total aux over all instances */
};
int lkl_cpu_acct_phases_snapshot(struct lkl_cpu_acct_phases *out);

/*
 * Hard-interrupt handlers and softirq vectors run on the lease (patch 0314).
 * sirq_*: per softirq vector (0 HI, 1 TIMER, 2 NET_TX, 3 NET_RX, 4 BLOCK,
 * 5 IRQ_POLL, 6 TASKLET, 7 SCHED, 8 HRTIMER, 9 RCU): runs, cycles, longest
 * single run.  irq_*: per hardirq number (< 63; slot 63 = everything above),
 * handler cycles; irq_exit_*: irq_exit() cycles (which include softirqs run
 * inline on the way out).
 */
#define LKL_CPU_ACCT_SIRQS 10
#define LKL_CPU_ACCT_IRQS 64
struct lkl_cpu_acct_irqs {
	u64 version;
	u64 sirq_count[LKL_CPU_ACCT_SIRQS];
	u64 sirq_tsc[LKL_CPU_ACCT_SIRQS];
	u64 sirq_max[LKL_CPU_ACCT_SIRQS];
	u64 irq_count[LKL_CPU_ACCT_IRQS];
	u64 irq_tsc[LKL_CPU_ACCT_IRQS];
	u64 irq_max[LKL_CPU_ACCT_IRQS];
	u64 irq_exit_count, irq_exit_tsc, irq_exit_max;
	/* IRQs deferred because the lease was busy: post -> delivery wait. */
	u64 defer_count, defer_tsc, defer_max;
};
int lkl_cpu_acct_irqs_snapshot(struct lkl_cpu_acct_irqs *out);

/* ALL37: opt-in memory-only stages; class 0..5 is the current CPU hold kind,
 * class 6 is a reserved/unclassified lease at the first pending IRQ post. */
#define LKL_CPU_ACCT_MN_IRQ_OWNERS 7
struct lkl_cpu_acct_mn {
	u64 version;
	u64 exec_wait_count, exec_wait_tsc, exec_wait_max;
	u64 exec_siblings_total, exec_siblings_max;
	u64 irq_count[LKL_CPU_ACCT_MN_IRQ_OWNERS];
	u64 irq_tsc[LKL_CPU_ACCT_MN_IRQ_OWNERS];
	u64 irq_max[LKL_CPU_ACCT_MN_IRQ_OWNERS];
};
int lkl_cpu_acct_mn_snapshot(struct lkl_cpu_acct_mn *out);
void lkl_cpu_acct_mn_exec_wait(unsigned int siblings, u64 cycles);

/*
 * Host-thread preemption while holding the lease (patch 0317).  When the
 * host provides thread_cputime, a hold that begins and ends on the same host
 * thread is sampled at both ends; wall - CPU time over a long hold is time the
 * thread was off a core (preempted) or blocked in the host.  Holds that
 * change host threads are counted but not measured.
 */
#define LKL_CPU_ACCT_PREEMPT_HIST 24
#define LKL_CPU_ACCT_PREEMPT_WORST 8
#define LKL_CPU_ACCT_PREEMPT_OPS 40
struct lkl_cpu_acct_preempt_ev {
	u64 wall_ns, cpu_ns;
	u32 kind, key, switches, pad;
};
struct lkl_cpu_acct_preempt {
	u64 version;
	u64 enabled;			/* host op present and sampling on */
	u64 sampled_holds, multi_thread_holds;
	u64 sampled_wall_ns, sampled_cpu_ns;	/* all sampled holds */
	u64 long_holds, long_wall_ns, long_cpu_ns, long_preempted_ns;
	/* log2 of preempted microseconds (bucket b: [2^(b-1), 2^b) us) of
	 * long holds; bucket 0 = under 1 us. */
	u64 hist[LKL_CPU_ACCT_PREEMPT_HIST];
	struct lkl_cpu_acct_preempt_ev worst[LKL_CPU_ACCT_PREEMPT_WORST];
	/* Host calls (LKL_ACCT_OP phases) made late in a hold, with the host
	 * thread CPU time sampled around them (patch 0320): per phase calls,
	 * wall ns, ns the thread was off a core inside the call, and the
	 * longest such gap. */
	u64 op_calls[LKL_CPU_ACCT_PREEMPT_OPS];
	u64 op_wall_ns[LKL_CPU_ACCT_PREEMPT_OPS];
	u64 op_lost_ns[LKL_CPU_ACCT_PREEMPT_OPS];
	u64 op_max_lost_ns[LKL_CPU_ACCT_PREEMPT_OPS];
};
int lkl_cpu_acct_preempt_snapshot(struct lkl_cpu_acct_preempt *out);
void lkl_cpu_acct_cputime_enable(int on);

/*
 * Per-slice CPU time (patch 0325).  The hold-level comparison of wall time
 * against the CPU time of the thread that STARTED the hold counts another
 * thread's run as "lost" when a hold chains A -> B -> A.  Here each lease slice
 * (one Linux task running on the lease, see struct lkl_cpu_acct_runs) is timed
 * against the CPU time of the host thread that actually ran it, sampled where
 * that thread resumed (lkl_cpu_acct_slice_resume(), after every cross-thread
 * hand-off) and where the slice closed:
 *   gap  = slice end of the previous task -> this thread running again: the
 *          hand-off latency (semaphore wake + scheduling) with the lease held
 *          and nobody running;
 *   run  = resumed -> slice closed, of which cpu = thread CPU time and
 *          lost = run - cpu: the running task's thread was descheduled or
 *          blocked in the host.
 * Per slice key (syscall number or LKL_CPU_ACCT_KEY_*).  Slices whose thread
 * could not be matched are counted in unmeasured (wall cycles in
 * unmeasured_tsc).  Costs one thread-CPU-time system call per slice close and
 * one per resume; off with lkl_cpu_acct_cputime_enable(0).
 */
#define LKL_CPU_ACCT_SLICE_HIST 24
struct lkl_cpu_acct_slices {
	u64 version;
	u64 enabled;
	u64 slices[LKL_CPU_ACCT_KEYS];
	u64 gap_tsc[LKL_CPU_ACCT_KEYS];
	u64 run_tsc[LKL_CPU_ACCT_KEYS];
	u64 cpu_ns[LKL_CPU_ACCT_KEYS];
	u64 lost_ns[LKL_CPU_ACCT_KEYS];
	u64 max_lost_ns[LKL_CPU_ACCT_KEYS];
	u64 unmeasured[LKL_CPU_ACCT_KEYS];
	u64 unmeasured_tsc[LKL_CPU_ACCT_KEYS];
	/* log2 microseconds (bucket b: [2^(b-1), 2^b) us, 0 = under 1 us) */
	u64 gap_hist[LKL_CPU_ACCT_SLICE_HIST];
	u64 lost_hist[LKL_CPU_ACCT_SLICE_HIST];
};
int lkl_cpu_acct_slices_snapshot(struct lkl_cpu_acct_slices *out);

/*
 * Slice stall classifier (patch 0341, default off).  A lease slice whose
 * thread was off a core for more than the threshold (lost = wall - thread CPU
 * time, the 0325 sampler) is classified by the host thread's RUSAGE_THREAD
 * deltas over the slice: preempted (involuntary switches), blocked (voluntary
 * switches), faulted (page faults, no switch) or none (counters did not move:
 * stalled without a scheduling event), and whether it changed CPU.  Needs the
 * cputime sampler on; costs one thread_rusage host call per slice boundary
 * while enabled.
 */
#define LKL_CPU_ACCT_STALL_DECLARED_BY_KERNEL 1
#define LKL_CPU_ACCT_STALL_WORST 16
struct lkl_cpu_acct_stall_worst {
	u64 lost_ns, run_ns;
	u32 key, cpu0, cpu1, pad;
	u64 d_nvcsw, d_nivcsw, d_minflt, d_majflt, d_blocks;
};
struct lkl_cpu_acct_stalls {
	u64 version;
	u64 enabled;
	u64 threshold_ns;
	u64 big[LKL_CPU_ACCT_KEYS];		/* slices over the threshold */
	u64 big_lost_ns[LKL_CPU_ACCT_KEYS];
	u64 involuntary[LKL_CPU_ACCT_KEYS];	/* classes: one per big slice */
	u64 voluntary[LKL_CPU_ACCT_KEYS];
	u64 faulted[LKL_CPU_ACCT_KEYS];
	u64 none[LKL_CPU_ACCT_KEYS];
	u64 migrated[LKL_CPU_ACCT_KEYS];	/* independent: CPU changed */
	u64 class_lost_ns[4];			/* inv, vol, fault, none */
	u64 worst_n;
	struct lkl_cpu_acct_stall_worst worst[LKL_CPU_ACCT_STALL_WORST];
};
void lkl_cpu_acct_stall_enable(int on, unsigned long long threshold_ns);
int lkl_cpu_acct_stalls_snapshot(struct lkl_cpu_acct_stalls *out);
void lkl_cpu_acct_slice_resume(void);
void lkl_cpu_acct_sirq_add(unsigned int vec, u64 cycles);
void lkl_cpu_acct_irq_add(unsigned int irq, u64 cycles);
void lkl_cpu_acct_irq_exit_add(u64 cycles);
void lkl_cpu_acct_irq_defer_add(u64 cycles);

/*
 * Lease idle while somebody waits: from a release that leaves a sleeper or a
 * reservation to the next acquisition.  Index 0: the woken (reserved) sleeper
 * took it; 1: any other thread did (an arrival that found the lease free, or
 * barged past an expired reservation).  hist[who][b] counts intervals whose
 * cycle count has b significant bits.  barges = arrivals that took the CPU
 * despite a reservation (patch 0310 expiry).
 */
#define LKL_CPU_ACCT_IDLE_BUCKETS 40
struct lkl_cpu_acct_idle {
	u64 version;
	u64 count[2];
	u64 tsc[2];
	u64 hist[2][LKL_CPU_ACCT_IDLE_BUCKETS];
	u64 barges;
};
int lkl_cpu_acct_idle_snapshot(struct lkl_cpu_acct_idle *out);

/*
 * What ran inside the long lease holds (patch 0312).  A hold is long when it
 * lasts at least LKL_CPU_ACCT_LONG_HOLD_TSC cycles (2^20, about 0.66 ms at
 * 1.6 GHz).  Each lease slice (see struct lkl_cpu_acct_runs) is logged while
 * a hold runs; when a long hold ends, its slices are folded by (key, comm of
 * the task that ran) into a breakdown.  The LKL_CPU_ACCT_LONGHOLDS longest
 * holds are kept with their breakdown (largest entries first, the rest in
 * the last entry with key 0xffff / comm "<other>"), and every long hold is
 * also added to a global aggregate by (key, comm).
 */
#define LKL_CPU_ACCT_LONG_HOLD_TSC (1ULL << 20)
#define LKL_CPU_ACCT_LONGHOLDS 32
#define LKL_CPU_ACCT_LONGHOLD_ENTS 12
#define LKL_CPU_ACCT_LONGAGG 128
struct lkl_cpu_acct_lh_ent {
	u64 tsc;		/* on-CPU cycles of this (key, comm) in the hold */
	u32 key;		/* LKL_CPU_ACCT_KEY_* or syscall number */
	u32 slices;
	char comm[16];
};
struct lkl_cpu_acct_longhold {
	u64 tsc;		/* hold duration in cycles (0 = empty slot) */
	u32 kind;		/* enum lkl_cpu_acct_hold_kind */
	u32 switches;		/* task switches inside the hold */
	u32 nslices;		/* slices logged (capped) */
	u32 dropped;		/* slices not logged (log full) */
	u64 end_tsc;		/* TSC at the release */
	struct lkl_cpu_acct_lh_ent ent[LKL_CPU_ACCT_LONGHOLD_ENTS];
};
struct lkl_cpu_acct_longagg {
	u64 tsc;		/* on-CPU cycles inside long holds */
	u64 slices;
	u32 key;
	u32 holds;		/* long holds this (key, comm) ran in */
	char comm[16];
};
struct lkl_cpu_acct_longholds {
	u64 version;
	u64 long_count, long_tsc;	/* long holds and their total cycles */
	u64 all_count, all_tsc;		/* every hold, for the ratio */
	struct lkl_cpu_acct_longhold hold[LKL_CPU_ACCT_LONGHOLDS];
	struct lkl_cpu_acct_longagg agg[LKL_CPU_ACCT_LONGAGG];
};
int lkl_cpu_acct_longholds_snapshot(struct lkl_cpu_acct_longholds *out);
/* Cumulative off-CPU cycles of the current task (task struct field). */
u64 lkl_cpu_acct_off_total(void);
void lkl_cpu_acct_ph_add(unsigned int ph, u64 wall, u64 off);
void lkl_cpu_acct_ph_add_aux(unsigned int ph, u64 wall, u64 off, u64 aux);
/* Current cumulative count and wall cycles of a phase (for deltas). */
void lkl_cpu_acct_ph_get(unsigned int ph, u64 *count, u64 *wall);
void lkl_cpu_acct_ph_add_caller(unsigned int ph_base, u64 wall);
/* PTEs installed by set_ptes() in managed mms, cumulative (plain adds). */
extern u64 lkl_cpu_acct_pte_total;
/*
 * Deliver IRQs that arrived while the lease was busy (patch 0318).  Called by
 * the lease owner at points where a real interrupt could have fired (the
 * start of cond_resched(), after host projection calls): bounds the latency
 * of deferred interrupts, including the timer tick that drives preemption,
 * by the distance to the next such point instead of the end of the hold.
 */
void lkl_cpu_poll_irqs(void);
/*
 * Lock-free peek at the lease (patch 0330): who holds it, for how long, and
 * where the current hold began (return addresses of the outermost
 * lkl_cpu_get(); symbolize with nm on liblkl.a), plus the task that is
 * current.  Takes neither the lease nor cpu.lock, so it works when the lease
 * is wedged.  Values may be stale or torn.
 */
struct lkl_cpu_lease_peek {
	u64 version;
	u64 owner;		/* host thread id of the owner, 0 = free */
	u64 count;
	u64 sleepers, reserved /* was spinners (the lease spin code is gone); always 0, the layout is the core's k_peek mirror */, handoffs;
	u64 held_ms;		/* age of the current hold */
	u64 hold_hint;		/* hold kind + 1 declared at the acquire */
	u64 pc, caller_pc;	/* lkl_cpu_get() return addresses of the hold */
	u64 switches;		/* task switches inside the hold so far */
	s32 cur_pid;
	u32 cur_state;
	u32 cur_key;
	u32 irq_flags;		/* bit 0: cpu.irqs_pending; bit 1 is reserved (zero in K7); bits 8..23: local_softirq_pending() (the softirq mask: a stranded idle CPU shows it non-zero) */
	char cur_comm[16];
	/*
	 * Host call in flight (patch 0333): the lease holder is inside a host
	 * operation (projection op, invalidate end, release...) that has not
	 * returned.  hostop_ph is the LKL_CPU_ACCT_PH_OP_* phase (or 100+n for
	 * unaccounted sites), 0 = none; hostop_ip the call site (_THIS_IP_,
	 * resolve with nm -n on liblkl.a); hostop_a/b the first range/count of
	 * the op when the site notes them; hostop_ms how long it has been in.
	 */
	u64 hostop_ph, hostop_ip, hostop_a, hostop_b, hostop_ms;
	/*
	 * Pending-IRQ watchdog: age of the oldest IRQ that was queued to this CPU (UP: cpu.irqs_pending) and not yet run, with the state the
	 * wake depends on (SMP: the cpu->events word and carrier_wake bits; UP: zero).  Zero age = nothing pending.
	 */
	u64 irq_pend_ms, irq_events, irq_carrier;
};
/* cpu == -1: representative holder and aggregate queue/count/IRQ fields. */
int lkl_cpu_lease_peek_cpu(int cpu, struct lkl_cpu_lease_peek *out);
int lkl_cpu_lease_peek(struct lkl_cpu_lease_peek *out);
void lkl_cpu_hostop_begin(unsigned int ph, unsigned long ip);
void lkl_cpu_hostop_end(void);
void lkl_cpu_hostop_arg(u64 a, u64 b);
/* Mark @expr (a host call made with the lease held) as in flight. */
#define LKL_CPU_HOSTOP(id, expr) ({ \
	lkl_cpu_hostop_begin((id), _THIS_IP_); \
	__typeof__(expr) _hr = (expr); \
	lkl_cpu_hostop_end(); \
	_hr; })
bool lkl_cpu_try_get_nowait(void);
bool lkl_cpu_ready(void);	/* the lease's primitives exist (lkl_cpu_init() ran, no cleanup yet) */
bool lkl_cpu_courtesy_due(void);
void lkl_cpu_courtesy_sleep(void);
void lkl_cpu_courtesy_done(u64 slept_tsc, unsigned int waiters);
/* Charge the lease owner's time slice since the last slice to @prev. */
void lkl_cpu_acct_seg_switch(struct task_struct *prev, u64 now, int override);
/*
 * Close the lease slice at @now charging it to @task's current key, then
 * switch @task to stage @key: the elapsed stage is accounted exactly even if
 * the hold never switched tasks.  @now is a TSC reading the caller has.
 */
void lkl_cpu_acct_stage(struct task_struct *task, unsigned int key, u64 now);
/*
 * Kind of entry that took the current hold: 0 syscall, 1 fault, 2 other or
 * none declared (see lkl_cpu_acct_hint()).
 */
int lkl_cpu_acct_entry_kind(void);
/*
 * EXT_OTHER-keyed slices by acquirer site (same layout as the 0303 site
 * table, holds = slices, held_tsc = on-CPU cycles): who the generic external
 * entries are that the lease spends time in.  *base = &lkl_cpu_get.
 */
int lkl_cpu_acct_ext_runs(struct lkl_cpu_acct_site *out, unsigned int max,
			  unsigned long *base);

/* End phase @ph at now and start the next one: t/o are the running marks. */
#define LKL_ACCT_PH_BEGIN(t, o) do { \
	(t) = lkl_cpu_acct_tsc(); (o) = lkl_cpu_acct_off_total(); } while (0)
#define LKL_ACCT_PH_LAP(ph, t, o) do { \
	u64 _now = lkl_cpu_acct_tsc(), _off = lkl_cpu_acct_off_total(); \
	lkl_cpu_acct_ph_add((ph), _now - (t), _off - (o)); \
	(t) = _now; (o) = _off; } while (0)
/*
 * Time one expression (e.g. a host projection op call) as phase @ph.  Once the
 * current lease hold has lasted LKL_CPU_ACCT_OP_SAMPLE_TSC the call is also
 * bracketed with the host thread's CPU time, so the time the holder spent off
 * a core INSIDE this host call is attributed to the call (patch 0320).
 */
#define LKL_CPU_ACCT_OP_SAMPLE_TSC (1ULL << 23)
#define LKL_ACCT_OP(ph, expr) ({ \
	u64 _t = lkl_cpu_acct_tsc(), _o = lkl_cpu_acct_off_total(), _c = 0; \
	bool _s = lkl_cpu_acct_op_sample_begin(_t, &_c); \
	__typeof__(expr) _r; \
	u64 _w; \
	lkl_cpu_hostop_begin((ph), _THIS_IP_); \
	_r = (expr); \
	lkl_cpu_hostop_end(); \
	_w = lkl_cpu_acct_tsc() - _t; \
	lkl_cpu_acct_ph_add((ph), _w, lkl_cpu_acct_off_total() - _o); \
	if (_s) \
		lkl_cpu_acct_op_sample_end((ph), _w, _c); \
	_r; })
/* Syscalls of the fork/exec/exit route (0334): fork vfork clone execve exit
 * exit_group execveat clone3. */
static __always_inline bool lkl_cpu_acct_route_nr(u64 nr)
{
	return nr == 56 || nr == 57 || nr == 58 || nr == 59 || nr == 60 ||
	       nr == 231 || nr == 322 || nr == 435;
}
/* Time one expression as phase @ph when @on (wall and switched-out cycles). */
#define LKL_ACCT_STEP_IF(on, ph, expr) ({ \
	bool _on = (on); \
	u64 _t = _on ? lkl_cpu_acct_tsc() : 0; \
	u64 _o = _on ? lkl_cpu_acct_off_total() : 0; \
	__typeof__(expr) _r = (expr); \
	if (_on) \
		lkl_cpu_acct_ph_add((ph), lkl_cpu_acct_tsc() - _t, \
				    lkl_cpu_acct_off_total() - _o); \
	_r; })
bool lkl_cpu_acct_op_sample_begin(u64 now, u64 *cputime_ns);
void lkl_cpu_acct_op_sample_end(unsigned int ph, u64 wall_cycles, u64 cpu0_ns);

/* Time-source call counts, see time.c. */
struct lkl_cpu_acct_clock {
	u64 version;
	u64 sched_clock_calls;	/* sched_clock() calls (scheduler clock) */
	u64 clock_read_calls;	/* clocksource reads (ktime_get and friends) */
	u64 tsc_mode;		/* 1 once sched_clock runs syscall-free on TSC */
};
int lkl_cpu_acct_clock_snapshot(struct lkl_cpu_acct_clock *out);

#endif /* _ASM_LKL_CPU_ACCT_H */
