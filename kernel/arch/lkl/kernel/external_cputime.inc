/* SPDX-License-Identifier: GPL-2.0 */
/*
 * external_cputime.inc - CPU-time timers (ITIMER_VIRTUAL/PROF, POSIX CLOCK_{PROCESS,THREAD}_CPUTIME_ID timers, RLIMIT_CPU) of tasks that run NATIVELY.
 * Included by external_tasks.c (it walks `external_tasks`).
 *
 * Why: a task that spins in user mode makes no entry into Linux, Linux is idle (NO_HZ_IDLE stops the tick), and a tick that does run charges `current`: the native
 * task's user time is only charged at its next entry (lkl_ext_user_begin_cpu_held) and nobody evaluates its CPU-time timers.  ITIMER_VIRTUAL never fired, a periodic
 * THREAD_CPUTIME timer missed its second expiry, RLIMIT_CPU never sent SIGXCPU (LTP setitimer01, timer_settime01, setrlimit06).
 *
 * What: one hrtimer (HZ) that exists ONLY while some task has an armed CPU-time timer.  It is started by lkl_cputime_poll_arm(), called from the two arming sites of
 * kernel/time/posix-cpu-timers.c (arm_timer, set_process_cpu_timer); nothing runs and nothing is allocated otherwise.  Each expiry, with the CPU lease held, for every
 * bound handle whose task has armed timers and is not inside Linux (thread.ext_user_active clear = running natively or asleep in the host): the core's sample op notes
 * the thread's live td_uticks delta (same atomic baseline as the entry path: counted once), the delta is charged (account_user_time + sum_exec_runtime, as the entry
 * does) and lkl_run_posix_cpu_timers_for() evaluates the task's timers as the tick does for `current`.  The hrtimer restarts only if a task with armed timers was seen;
 * when the last one exits or disarms it simply is not restarted.  RESET restores the kernel image, so no timer outlives a core life.
 */

#include <linux/hrtimer.h>
#include <linux/kernel_stat.h>
#include <asm/cpu.h>

static const struct lkl_ext_user_cputime_ops *lkl_cputime_ops;
static struct hrtimer lkl_cputime_timer;
static bool lkl_cputime_timer_inited;
#ifdef CONFIG_LKL_SMP
static bool lkl_cputime_timer_on;
/* Also covers rearm requests that race an in-progress scan. */
static DEFINE_RAW_SPINLOCK(lkl_cputime_lock);
static bool lkl_cputime_rearm;
#else
static bool lkl_cputime_timer_on;	/* under the CPU lease */
#endif
#define LKL_CPUTIME_POLL_NS	(NSEC_PER_SEC / HZ)

int lkl_ext_user_register_cputime_ops(const struct lkl_ext_user_cputime_ops *ops)
{
	/* BOOT thread, no CPU lease: a compiler store (kernel atomics flip the global irqs_enabled; KPI 'Host-called Linux helpers') */
	__atomic_store_n(&lkl_cputime_ops, ops, __ATOMIC_RELEASE);
	return 0;
}

static enum hrtimer_restart lkl_cputime_poll(struct hrtimer *timer)
{
	const struct lkl_ext_user_cputime_ops *ops = __atomic_load_n(&lkl_cputime_ops, __ATOMIC_ACQUIRE);
	struct lkl_external_task *handle;
	bool armed = false;
#ifdef CONFIG_LKL_SMP
	unsigned long flags;

	raw_spin_lock_irqsave(&lkl_cputime_lock, flags);
	lkl_cputime_rearm = false;
	raw_spin_unlock_irqrestore(&lkl_cputime_lock, flags);

	external_registry_read_lock();
	for_each_external_handle(handle) {
		struct task_struct *task = handle->task;
		lkl_thread_t owner;
		bool native;
		u64 ns;

		if (!task || READ_ONCE(task->exit_state) || !lkl_cpu_timers_armed(task))
			continue;
		armed = true;
		if (!ops || !ops->sample_user_time)
			continue;
		external_registry_lock_irqsave(flags);
		owner = READ_ONCE(handle->owner);
		ns = 0;
		native = owner && !READ_ONCE(task->thread.ext_user_active);
		native &= READ_ONCE(task->thread.ext_user_parked);
		if (native) {
			ops->sample_user_time(owner, handle);
			ns = lkl_external_task_take_user_ns(handle);
		}
		external_registry_unlock_irqrestore(flags);
		if (!native)
			continue;
		if (ns)
			atomic64_add(ns, &task->thread.pending_user_ns);
		lkl_flush_native_time(task);
		lkl_run_posix_cpu_timers_for(task);
	}
	external_registry_read_unlock();
	raw_spin_lock_irqsave(&lkl_cputime_lock, flags);
	armed |= lkl_cputime_rearm;
	if (!armed) {
		lkl_cputime_timer_on = false;
		raw_spin_unlock_irqrestore(&lkl_cputime_lock, flags);
		return HRTIMER_NORESTART;
	}
	hrtimer_forward_now(timer, ns_to_ktime(LKL_CPUTIME_POLL_NS));
	raw_spin_unlock_irqrestore(&lkl_cputime_lock, flags);
#else

	list_for_each_entry(handle, &external_tasks, list) {
		struct task_struct *task = handle->task;
		lkl_thread_t owner;
		u64 ns;

		if (!task || READ_ONCE(task->exit_state) || !lkl_cpu_timers_armed(task))
			continue;
		armed = true;
		owner = READ_ONCE(handle->owner);
		if (!owner || READ_ONCE(task->thread.ext_user_active) || !ops || !ops->sample_user_time)
			continue;
		ops->sample_user_time(owner, handle);
		ns = lkl_external_task_take_user_ns(handle);
		if (ns)
			lkl_account_native_user_time(task, ns);
		lkl_run_posix_cpu_timers_for(task);
	}
	if (!armed) {
		lkl_cputime_timer_on = false;
		return HRTIMER_NORESTART;
	}
	hrtimer_forward_now(timer, ns_to_ktime(LKL_CPUTIME_POLL_NS));
#endif
	return HRTIMER_RESTART;
}

void lkl_cputime_poll_arm(void)
{
#ifdef CONFIG_LKL_SMP
	unsigned long flags;

	raw_spin_lock_irqsave(&lkl_cputime_lock, flags);
	if (lkl_cputime_timer_on) {
		lkl_cputime_rearm = true;
		goto unlock;
	}
#else
	if (lkl_cputime_timer_on)
		return;
#endif
	if (!lkl_cputime_timer_inited) {
		hrtimer_init(&lkl_cputime_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
		lkl_cputime_timer.function = lkl_cputime_poll;
		lkl_cputime_timer_inited = true;
	}
	lkl_cputime_timer_on = true;
	hrtimer_start(&lkl_cputime_timer, ns_to_ktime(LKL_CPUTIME_POLL_NS), HRTIMER_MODE_REL);
#ifdef CONFIG_LKL_SMP
unlock:
	raw_spin_unlock_irqrestore(&lkl_cputime_lock, flags);
#endif
}
