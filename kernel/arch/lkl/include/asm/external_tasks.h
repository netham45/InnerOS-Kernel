/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_EXTERNAL_TASKS_H
#define _ASM_LKL_EXTERNAL_TASKS_H

#include <linux/types.h>
#include <uapi/asm/lkl_control_acct.h>


/*
 * Stuck / traced external tasks (patch 0330): tasks that are ptraced, stopped
 * or have a signal pending while not runnable, with the state needed to see
 * why they never make progress.  Snapshot takes the CPU lease.
 */
#define LKL_EXTERNAL_STUCK_MAX 48
struct lkl_external_stuck_task {
	s32 pid, tgid, tracer;
	u32 state;		/* task->__state */
	u64 jobctl;
	u32 ptrace;	/* task->ptrace */
	u32 thread_flags;	/* thread_info flags (low 32 bits) */
	u32 handle_state;	/* enum lkl_external_task_state */
	u32 flags;		/* 1 ext_user_active, 2 notifier set, 4 exec_detach_pending,
				 * 8 wait_cancel_pending, 16 syscall_active, 32 sigpending,
				 * 64 ext_user_is_syscall */
	s32 syscall_number;
	u32 pad;
	u64 off_ms;	/* time since last switched out (0 = running) */
	/* ms since the last syscall/fault entry and release of its runner, since
	 * the last signal-wake kick (0 = never), kicks issued / issued with no
	 * notifier set, and whether an entry followed the last kick. */
	u64 enter_ms_ago, release_ms_ago, notify_ms_ago;
	u32 notify_count, notify_missing, notify_acked, pad2;
	char comm[16];
	u32 task_flags, signal_flags, exit_state;
	s32 nr_threads, live, mm_users, sibling_of;
	u64 sig_pending, sig_shared_pending, sig_blocked, host_tid;
	/* Patch 0338: do_exit step (1..20, kernel/exit.c; 0 = not exiting) and
	 * the three innermost return addresses of the schedule() the task last
	 * entered, relative to the struct's sleep_base (0 = unknown). */
	u32 exit_stage, pad3;
	u64 sleep_pc[3];
};
struct lkl_external_stuck {
	u64 version;
	u64 scanned, count;
	u64 lockfree;	/* 1: lease busy, list walked without it */
	u64 sleep_base;	/* address of lkl_cpu_get: sleep_pc values are relative to it */
	struct lkl_external_stuck_task tasks[LKL_EXTERNAL_STUCK_MAX];
};

/* Bounded, CPU-held census of every retained external Linux guest task,
 * including runnable, sleeping, and zombie children of wait4 callers. */
#define LKL_EXTERNAL_GUEST_CENSUS_MAX 1024
struct lkl_external_guest_task {
	s32 pid, tgid, ppid, syscall_number;
	u32 state, exit_state, handle_state, flags;
	u32 notify_count, notify_missing;
	u32 blocked_since_ms;	/* not runnable: milliseconds since it entered its current schedule() (0 = unknown / runnable) */
	u32 lock_waiters;	/* tasks queued on its mm's projection_lock */
	u64 pending_signals, shared_signals;
	s32 lock_owner_pid;	/* owner of its mm's projection_lock (0 = unlocked / mm not managed) */
	u32 lock_owner_state;	/* that owner's __state */
	u64 mm_id;		/* the managed mm's id (0 = none): tasks with the same id contend for the same lock */
	s64 sleep_pc[12];
	char comm[16];
};
/* census `valid` bits: which observations this kernel build produces (the others read as zero, not as "nothing is blocked") */
#define LKL_CENSUS_V_BLOCKED	0x1u	/* blocked_since_ms (KCFLAGS=-DLKL_SLEEP_DIAG=1) */
#define LKL_CENSUS_V_FRAMES12	0x2u	/* sleep_pc[6..11] (LKL_SLEEP_DIAG) */
#define LKL_CENSUS_V_LOCKINFO	0x4u	/* projection_lock owner/waiters/mm_id (always, computed on demand) */
struct lkl_external_guest_census {
	u64 version, scanned, count, overflow, sleep_base, valid;
	struct lkl_external_guest_task tasks[LKL_EXTERNAL_GUEST_CENSUS_MAX];
};

struct task_struct;
struct file;
struct lkl_external_task;
struct lkl_external_tid_ops;
struct lkl_external_wait_result;
struct lkl_external_exec_result;

int lkl_external_tasks_init(struct task_struct *host0);
int lkl_external_stuck_snapshot(struct lkl_external_stuck *out,
				unsigned int min_off_ms);
int lkl_external_guest_census_snapshot(struct lkl_external_guest_census *out);
void lkl_external_tasks_cleanup(void);
#ifdef CONFIG_LKL_SMP
/* Sleepable outer host entry, paired with lkl_host_control_end(). */
int lkl_host_control_begin(void);
void lkl_host_control_end(void);
/* Called by outer token acquisition before taking any token; @site is the
 * acquirer the reservation is accounted to. */
int lkl_host_control_lock(bool nowait, unsigned long site,
			  struct task_struct **task);
/* The control task has been entered; separate token/scheduler acquisition
 * from work done under its reservation. */
void lkl_host_control_acct_enter(void);
unsigned int lkl_host_control_acct_snapshot(u64 totals[5],
					    u64 (*sites)[LKL_CONTROL_ACCT_SITE_COLS],
					    unsigned int max);
bool lkl_host_control_owned(void);
void lkl_host_control_unlock(void);
bool lkl_host_is_control_task(const struct task_struct *task);
struct task_struct *lkl_host_bound_task(void);
/* The caller's bound endpoint ran do_exit(); only its exit record remains.
 * Counts each exit tail it reports. */
bool lkl_host_exit_tail(void);
int lkl_external_syscall_cpu_get(void);
struct lkl_external_task_identity;
struct lkl_external_task_ids;
struct lkl_external_siginfo;
u64 lkl_external_task_handle_generation(struct lkl_external_task *handle);
int lkl_external_task_get_identity_checked(struct lkl_external_task *handle,
					    u64 generation,
					    struct lkl_external_task_identity *identity);
int lkl_external_task_get_ids_checked(struct lkl_external_task *handle, u64 generation,
				      struct lkl_external_task_ids *ids);
int lkl_external_task_queue_signal_checked(struct lkl_external_task *handle, u64 generation,
					  const struct lkl_external_siginfo *external);
struct task_struct *lkl_ext_user_get_prepared_task(struct lkl_external_task *handle);
#endif
struct lkl_task_stack *lkl_external_task_take_stack(struct lkl_external_task *handle);
struct task_struct *lkl_external_syscall_task(bool new_process, int *error);
void lkl_external_signal_wake(struct task_struct *task);
int lkl_external_signal_group_stop(int sig);
void lkl_external_signal_notify_cld(void);
bool lkl_external_task_exe_file(struct task_struct *task, struct file **file);
unsigned int lkl_task_alarm(unsigned int seconds);
s64 lkl_external_task_alarm(unsigned int seconds);
int lkl_external_task_exec(struct lkl_external_task *task, u64 executable_id,
			   const char *name,
			   struct lkl_external_exec_result *exec_result);
int lkl_external_task_vfork_wait(struct lkl_external_task *parent);
int lkl_external_task_vfork_cancel(struct lkl_external_task *parent);
int lkl_external_task_exec_detach(struct lkl_external_task *task);
int lkl_external_task_clone_tid(struct lkl_external_task *task,
				u64 parent_address, u64 child_address,
				const struct lkl_external_tid_ops *ops, u64 cookie);
int lkl_external_task_set_tid_address(struct lkl_external_task *task,
				      u64 address,
				      const struct lkl_external_tid_ops *ops,
				      u64 cookie);
int lkl_external_task_set_robust_list(struct lkl_external_task *task,
				      u64 head, u64 length);
int lkl_external_task_get_robust_list(struct lkl_external_task *task,
				      int pid, u64 *head, u64 *length);
int lkl_external_task_exit_prepare(struct lkl_external_task *task);
int lkl_external_task_exit_group(struct lkl_external_task *task, int status);
int lkl_external_task_wait4(struct lkl_external_task *parent, int pid,
			    int options, struct lkl_external_wait_result *result);
int lkl_external_task_waitid(struct lkl_external_task *parent, int which,
			     int id, int options,
			     struct lkl_external_wait_result *result);
int lkl_external_task_cancel_wait(struct lkl_external_task *task);
bool lkl_external_task_wait_cancel_pending(void);
bool lkl_external_task_finish_wait_cancel(struct lkl_external_task *task);

/* Architecture seccomp register hooks for a serialized external syscall. */
long lkl_external_syscall_get_nr(void);
long lkl_external_syscall_get_result(void);
void lkl_external_syscall_set_result(long error, long value);
void lkl_external_syscall_get_arguments(unsigned long arguments[6]);
int lkl_external_task_seccomp(s32 number, const u64 arguments[6],
			      u64 instruction_pointer, s64 *result_out);



#endif
