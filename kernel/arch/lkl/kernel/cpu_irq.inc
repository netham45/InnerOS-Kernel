/*
 * cpu.c: host-op bracketing, lease peek, irq pump, courtesy, shutdown, init.
 * Part of cpu.c, #included by it in place (one translation unit);
 * not compiled on its own.
 */

void lkl_cpu_hostop_arg(u64 a, u64 b)
{
	WRITE_ONCE(cpu_hostop.a, a);
	WRITE_ONCE(cpu_hostop.b, b);
}

void lkl_cpu_hostop_begin(unsigned int ph, unsigned long ip)
{
	if (cpu_hostop.depth++)
		return;
	WRITE_ONCE(cpu_hostop.ip, ip);
	WRITE_ONCE(cpu_hostop.start, lkl_cpu_acct_tsc());
	WRITE_ONCE(cpu_hostop.ph, ph);
}

void lkl_cpu_hostop_end(void)
{
	if (cpu_hostop.depth && !--cpu_hostop.depth) {
		u64 dur = READ_ONCE(cpu_prof_k) ? lkl_cpu_acct_tsc() - cpu_hostop.start : 0;

		if (dur > cpu_acct_slice_host.dur) {	/* the longest host op of the slice in progress, for the slow-slice ring */
			cpu_acct_slice_host.dur = dur;
			cpu_acct_slice_host.ip = cpu_hostop.ip;
			cpu_acct_slice_host.a = cpu_hostop.a;
			cpu_acct_slice_host.b = cpu_hostop.b;
			cpu_acct_slice_host.ph = cpu_hostop.ph;
		}
		WRITE_ONCE(cpu_hostop.ph, 0);
	}
}

int lkl_cpu_lease_peek(struct lkl_cpu_lease_peek *out)
{
	struct thread_info *ti;
	struct task_struct *task;
	unsigned int i;
	u64 start;

	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	out->version = 1;
	out->owner = (u64)READ_ONCE(cpu.owner);
	out->count = READ_ONCE(cpu.count);
	out->sleepers = READ_ONCE(cpu.sleepers);
	out->handoffs = READ_ONCE(cpu.handoffs);
	out->irq_flags = (READ_ONCE(cpu.irqs_pending) ? 1u : 0u) |
		(((u32)raw_cpu_read(local_softirq_pending_ref) & 0xffffu) << 8);	/* lock-free plain load of the per-CPU mask, WITHOUT the this_cpu preempt / debug checks of local_softirq_pending(): this runs on the watchdog and sampler host threads without the lease (docs/KERNEL_LKL_KPI.md) */
	out->hold_hint = READ_ONCE(cpu.acct_hint);
	out->pc = READ_ONCE(cpu.acct_pc);
	out->caller_pc = READ_ONCE(cpu.acct_caller_pc);
	out->switches = READ_ONCE(cpu_acct_hold_switches);
	start = READ_ONCE(cpu.acct_start);
	if (out->owner && start) {
		u64 now = lkl_cpu_acct_tsc();

		out->held_ms = now > start ?
			lkl_tsc_cycles_to_ns(now - start) / 1000000 : 0;
	}
	out->hostop_ph = READ_ONCE(cpu_hostop.ph);
	if (out->hostop_ph) {
		u64 hs = READ_ONCE(cpu_hostop.start), now = lkl_cpu_acct_tsc();

		out->hostop_ip = READ_ONCE(cpu_hostop.ip);
		out->hostop_a = READ_ONCE(cpu_hostop.a);
		out->hostop_b = READ_ONCE(cpu_hostop.b);
		out->hostop_ms = hs && now > hs ?
			lkl_tsc_cycles_to_ns(now - hs) / 1000000 : 0;
	}
	ti = READ_ONCE(_current_thread_info);
	task = ti ? READ_ONCE(ti->task) : NULL;
	if (task) {
		out->cur_pid = READ_ONCE(task->pid);
		out->cur_state = READ_ONCE(task->__state);
		out->cur_key = READ_ONCE(task->thread.acct_key);
		for (i = 0; i < sizeof(out->cur_comm) - 1; i++)
			out->cur_comm[i] = READ_ONCE(task->comm[i]);
	}
	return 0;
}

/*
 * Non-blocking lease acquire (patch 0330): true with the lease held (release
 * with lkl_cpu_put()), false when it is busy or shut down.  Only the short
 * cpu.lock mutex is taken.
 */
bool lkl_cpu_try_get_nowait(void)
{
	int ret = __cpu_try_get_lock(1, false);

	__cpu_try_get_unlock(ret, 1);
	return ret == 1;
}

/*
 * True once lkl_cpu_init() has created the lease's primitives (and not yet torn them down): the earliest point at which taking the lease, even without
 * waiting, is defined.  Core snapshots that run while the kernel is still booting (see lkl_external_guest_census_snapshot()) gate on it.
 */
bool lkl_cpu_ready(void)
{
	return READ_ONCE(cpu.lock) && READ_ONCE(cpu.sem) && READ_ONCE(cpu.shutdown_sem);
}

/* ---- holder stack samples (see struct lkl_cpu_samples) ---- */
static struct lkl_cpu_samples cpu_samples = { .version = 1 };
static unsigned long cpu_sample_lo, cpu_sample_hi;
static u32 cpu_sample_req;

/* Profiling groups of the kernel (core lkl_target.h LKL_TARGET_PROF_KERNEL): bit 0 = keystat / slow ring / host-op duration. */
void lkl_cpu_prof_configure(unsigned int flags)
{
	WRITE_ONCE(cpu_prof_k, !!(flags & 1));
	lkl_futex_acct_enable(!!(flags & 2));
	lkl_wq_acct_enable(!!(flags & 4));
	lkl_sclat_enable(!!(flags & 8));
	lkl_bind_prof_enable(!!(flags & 8));
	lkl_sleep_stack_enable(!!(flags & 16));	/* LKL_TARGET_SLEEP_STACK (default off): a context records its own bounded stack when it sleeps uninterruptibly (/proc/pid/stack, sysrq-w, hung task; arch/lkl/kernel/stacktrace.c) */
	lkl_swtrace_enable(!!(flags & 64));	/* LKL_TARGET_SWTRACE (default off): the last context switches of the guest test `wakecount` (kernel/arch/lkl/kernel/threads.c) */
	lkl_rcu_nowake_enable(!!(flags & 32));	/* LKL_TARGET_RCU_NOWAKE (default off): rcu_qs() sets RCU_SOFTIRQ pending without waking ksoftirqd (kernel/rcu/tiny.c) */
}

void lkl_cpu_sample_configure(unsigned long text_lo, unsigned long text_hi)
{
	WRITE_ONCE(cpu_sample_lo, text_lo);
	WRITE_ONCE(cpu_sample_hi, text_hi);
}

bool lkl_cpu_sample_request(void)
{
	if (!READ_ONCE(cpu_sample_hi) || !READ_ONCE(cpu.owner))
		return false;
	if (__sync_val_compare_and_swap(&cpu_sample_req, 0, 1) != 0)
		return false;
	WRITE_ONCE(cpu_samples.requested, READ_ONCE(cpu_samples.requested) + 1);
	return true;
}

/* The core's sampler withdraws a request the holder did not reach a poll point for (counted). */
void lkl_cpu_sample_missed(void)
{
	if (__sync_val_compare_and_swap(&cpu_sample_req, 1, 0) == 1)
		WRITE_ONCE(cpu_samples.missed, READ_ONCE(cpu_samples.missed) + 1);
}

int lkl_cpu_samples_snapshot(struct lkl_cpu_samples *out)
{
	if (!out)
		return -EINVAL;
	return lkl_cpu_acct_copy(&cpu_samples, out, sizeof(*out));
}

/* Called by the lease holder only (poll points); noinline: its own frame is the innermost one the scan sees. */
static noinline void lkl_cpu_sample_take(void)
{
	unsigned long sp = (unsigned long)__builtin_frame_address(0);
	unsigned long end = (sp | 0xfffUL) + 1;	/* the end of the 4 KiB page that holds the poll frame: mapped, never beyond the stack */
	unsigned long lo = READ_ONCE(cpu_sample_lo), hi = READ_ONCE(cpu_sample_hi);
	struct lkl_cpu_sample *s;
	struct task_struct *task;
	unsigned long *w;
	unsigned int n = 0, i;
	u64 idx;

	if (!hi || !lkl_ops->thread_equal(READ_ONCE(cpu.owner), lkl_ops->thread_self()))
		return;
	if (__sync_val_compare_and_swap(&cpu_sample_req, 1, 0) != 1)
		return;
	idx = cpu_samples.wr;
	s = &cpu_samples.ring[idx % LKL_CPU_SAMPLE_RING];
	memset(s, 0, sizeof(*s));
	s->tsc = lkl_cpu_acct_tsc();
	for (w = (unsigned long *)ALIGN(sp, sizeof(long)); (unsigned long)(w + 1) <= end && n < LKL_CPU_SAMPLE_DEPTH; w++) {
		unsigned long v = READ_ONCE(*w);

		if (v >= lo && v < hi && (!n || s->pc[n - 1] != v))
			s->pc[n++] = v;
	}
	s->n = n;
	task = current;
	if (task) {
		s->key = task->thread.acct_key;
		for (i = 0; i < sizeof(s->comm) - 1; i++)
			s->comm[i] = READ_ONCE(task->comm[i]);
	}
	smp_wmb();
	WRITE_ONCE(cpu_samples.wr, idx + 1);
	WRITE_ONCE(cpu_samples.taken, READ_ONCE(cpu_samples.taken) + 1);
}

void lkl_cpu_poll_irqs(void)
{
	lkl_cpu_dead_check();
	if (unlikely(READ_ONCE(cpu_sample_req)) && !in_interrupt())
		lkl_cpu_sample_take();
	if (likely(!READ_ONCE(cpu.irqs_pending)) || irqs_disabled() ||
	    in_interrupt())
		return;
	lkl_ops->mutex_lock(cpu.lock);
	if (!cpu.irqs_pending) {
		lkl_ops->mutex_unlock(cpu.lock);
		return;
	}
	cpu.irqs_pending = false;
	lkl_cpu_acct_irq_defer_add(lkl_cpu_acct_tsc() - cpu.irq_pend_tsc);
	lkl_ops->mutex_unlock(cpu.lock);
	run_irqs();
}

/*
 * Lease courtesy (patch 0322, extended to every task in process context in v16.2).  The CPU lease is work-conserving: while
 * any Linux task is runnable the lease is never released, so a guest syscall thread blocked in lkl_cpu_get() waits for every
 * running task (background kernel threads: kcompactd, kswapd, ksoftirqd, jbd2, kworkers; and a syscall task in a long
 * in-kernel loop) to go idle first.  F190 held the lease for 48 s in >0.66 ms holds, a third of that by kernel threads.
 *
 * At a cond_resched() (the sleepable-context contract: never in atomic, spinlock or RCU-read context; this UP, PREEMPT_NONE,
 * TINY_RCU kernel has no preempt_count for spinlocks/RCU, so the call SITE carries the guarantee and no other site may call
 * this) a task that has kept the lease for LKL_CPU_COURTESY_TSC cycles while host threads are blocked on it sleeps briefly
 * instead: with no runnable task the scheduler idles, the lease is released and the oldest waiter enters.  A syscall (host)
 * task parks exactly like a blocking read(): its endpoint thread waits on sched_sem; the lease hold is measured from the
 * outermost acquisition, so a syscall that merely entered is never parked early.  The sleep is bounded and only paid while a
 * waiter exists.
 */
#define LKL_CPU_COURTESY_TSC 500000ULL		/* ~300 us of lease hold */

bool lkl_cpu_courtesy_due(void)
{
	unsigned int waiters;

	if (unlikely(READ_ONCE(cpu_sample_req)))
		lkl_cpu_sample_take();
	if (!task_is_running(current) || preempt_count() || irqs_disabled() || is_idle_task(current) ||
	    (current->flags & (PF_EXITING | PF_IDLE)))
		return false;
	waiters = READ_ONCE(cpu.sleepers) + READ_ONCE(cpu.handoffs);
	if (!waiters || READ_ONCE(cpu.count) != 1 || !READ_ONCE(cpu.owner))
		return false;
	return lkl_cpu_acct_tsc() - READ_ONCE(cpu.acct_start) >=
		LKL_CPU_COURTESY_TSC;
}

void lkl_cpu_courtesy_sleep(void)
{
	DEFINE_WAIT(wait);
	ktime_t safety = ms_to_ktime(2);

	if (!lkl_courtesy_lease) {
		usleep_range(100, 150);
		return;
	}
	/*
	 * Each parked kthread owns a stack wait entry: a single task pointer
	 * would lose earlier sleepers when several kthreads drain the runqueue.
	 * Publish TASK_IDLE before schedule can release the lease.  The next
	 * outermost get wakes all entries; autoremove keeps stale entries out
	 * of later acquisitions, and finish_wait handles timeout/spurious wake.
	 */
	prepare_to_wait(&lkl_courtesy_wait, &wait, TASK_IDLE);
	schedule_hrtimeout(&safety, HRTIMER_MODE_REL);
	finish_wait(&lkl_courtesy_wait, &wait);
}

void lkl_cpu_courtesy_done(u64 slept_tsc, unsigned int waiters)
{
	lkl_cpu_acct_ph_add_aux(LKL_CPU_ACCT_PH_KTHREAD_COURTESY, slept_tsc, 0,
				waiters);
}

int lkl_cpu_try_run_irq(int irq)
{
	int ret;

	ret = __cpu_try_get_lock(1, false);
	if (ret == 1 && cpu.count == 1)
		cpu.acct_hint = LKL_CPU_ACCT_HOLD_IRQ + 1;
	if (!ret) {
		set_irq_pending(irq);
		if (!cpu.irqs_pending) {
			cpu.irq_pend_tsc = lkl_cpu_acct_tsc();
			lkl_cpu_mn_irq_pending();
		}
		cpu.irqs_pending = true;
	}
	__cpu_try_get_unlock(ret, 1);

	return ret;
}





void lkl_cpu_shutdown(void)
{
	__sync_fetch_and_add(&cpu.shutdown_gate, MAX_THREADS);
}

/*
 * Core HALT with live processes: Linux is not halted (threads_cleanup() would free sched_sems under blocked threads) but it must STOP before the
 * host threads that carry its tasks are unwound.  A task asleep in schedule() keeps its hrtimer_sleeper / wait entries on its host thread's stack
 * and they stay linked into Linux structures; if that stack is freed while another thread still runs Linux (a kworker arming a timer) the next
 * walk reads freed memory (k7rc1 HALT panic: timerqueue_add on a freed kstack node).
 *
 * This is NOT lkl_cpu_shutdown(): the shutdown gate also drives LKL's real shutdown (arch_cpu_idle frees the cpu objects and exits the idle thread
 * while it still holds the lease; woken sleepers leave), which must not happen under live tasks.  Quiescing sets a separate flag that only makes
 * lease acquisition fail (as after a shutdown: lkl_cpu_get() returns 0, irq entries are refused) and reports whether Linux has stopped.
 *
 * lkl_cpu_quiesce_try(): lock-free, no entry frame needed; 0 when no thread owns the lease, -EBUSY while one does.  Permanent until RESET.
 * lkl_cpu_quiesce_confirm(): needs an entry frame (takes cpu.lock); also waits out an acquirer that passed the flag check just before it was set,
 * so a 0 means no Linux code runs and none can start.
 */
void lkl_cpu_quiesce_arm(void (*notify)(void))
{
	WRITE_ONCE(cpu_quiesce_notify, notify);
}

int lkl_cpu_quiesce_try(void)
{
	if (!READ_ONCE(cpu.lock))
		return 0;	/* lkl_cpu_init() never ran (the host selftest raises DEAD before any BOOT): no Linux ran, and Linux must stay startable for the BOOT that follows */
	WRITE_ONCE(cpu_quiesced, true);
	__sync_synchronize();
	return READ_ONCE(cpu.owner) ? -EBUSY : 0;
}

int lkl_cpu_quiesce_confirm(void)
{
	int ret = lkl_cpu_quiesce_try();

	if (ret || !READ_ONCE(cpu.lock))
		return ret;
	lkl_ops->mutex_lock(cpu.lock);	/* every acquirer that checked the flag before it was set is done with its critical section now */
	ret = READ_ONCE(cpu.owner) ? -EBUSY : 0;
	lkl_ops->mutex_unlock(cpu.lock);
	return ret;
}

void lkl_cpu_wait_shutdown(void)
{
	lkl_ops->sem_down(cpu.shutdown_sem);

	lkl_ops->sem_free(cpu.shutdown_sem);
}

static void lkl_cpu_cleanup(bool shutdown)
{
	while (__sync_fetch_and_add(&cpu.shutdown_gate, 0) > MAX_THREADS)
		;

	if (shutdown)
		lkl_ops->sem_up(cpu.shutdown_sem);
	else if (cpu.shutdown_sem)
		lkl_ops->sem_free(cpu.shutdown_sem);
	if (cpu.sem)
		lkl_ops->sem_free(cpu.sem);
	if (cpu.lock)
		lkl_ops->mutex_free(cpu.lock);
}

/* Boot failed before any Linux continuation could acquire the CPU. */
void lkl_cpu_abort_init(void)
{

	lkl_cpu_cleanup(false);
}



void wakeup_idle_host_task(void);

/* Hand the lease to idle_host_task (syscalls.c). */
void arch_cpu_idle(void)
{
	lkl_sched_profile_event(LKL_SCHED_PROFILE_IDLE_ENTRY);
	if (cpu.shutdown_gate >= MAX_THREADS) {
		lkl_ops->mutex_lock(cpu.lock);
		while (cpu.sleepers--)
			lkl_ops->sem_up(cpu.sem);
		lkl_ops->mutex_unlock(cpu.lock);

		lkl_cpu_cleanup(true);

		lkl_ops->thread_exit();
	}

	/*
	 * Softirqs raised outside interrupt context (RCU_SOFTIRQ from call_rcu/rcu_core, ...) are left pending until the next
	 * irq_exit, which in LKL may be a whole tick away: the idle loop then spins and tick_nohz_idle_stop_tick warns "local
	 * softirq work is pending".  Re-raise one pending bit with irqs still off: raise_softirq_irqoff() wakes ksoftirqd (when
	 * it exists) from process context, which makes the idle loop reschedule and run them.  Running them here would be wrong:
	 * RCU already considers this CPU idle.
	 */
	if (local_softirq_pending())
		raise_softirq_irqoff(__ffs(local_softirq_pending()));

	/* enable irqs now to allow direct irqs to run */
	local_irq_enable();

	/* switch to idle_host_task */
	wakeup_idle_host_task();
}

int lkl_cpu_init(void)
{
	cpu.lock = lkl_ops->mutex_alloc(0);
	cpu.sem = lkl_ops->sem_alloc(0);
	cpu.shutdown_sem = lkl_ops->sem_alloc(0);

	if (!cpu.lock || !cpu.sem || !cpu.shutdown_sem) {
		lkl_cpu_cleanup(false);
		return -ENOMEM;
	}


	return 0;
}
