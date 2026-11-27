/*
 * cpu.c: the CPU lease: get/try_get/put, owner change.
 * Part of cpu.c, #included by it in place (one translation unit);
 * not compiled on its own.
 */

#include "ident_gate.h"

/*
 * Identity fast path gate (ident_gate.h).  Written only by the lease owner under cpu.lock; read lock-free by the core's fast reader.
 * lkl_ident_on is the boot knob (lkl_external_ident_enable); lkl_ident_open remembers that THIS hold opened the interval, so enabling
 * or disabling in the middle of a hold can never unbalance open/close.  lkl_ident_publish_final() is external_handles.inc's.
 */
u64 lkl_ident_gate = LKL_IDENT_GATE_INIT;
int lkl_ident_on;
static bool lkl_ident_open;
void lkl_ident_publish_final(void);

static bool lkl_cpu_handoff_expired(void)
{
	if (cpu.handoff_barges >= LKL_CPU_HANDOFF_MAX_BARGES)
		return false;
	return lkl_cpu_acct_tsc() - cpu.handoff_tsc >
		LKL_CPU_HANDOFF_EXPIRE_TSC;
}

/*
 * NO SPINNING.  The lease is sleepable and nothing spins (docs/KERNEL_LKL_PLAN.md section 5, Locks): waiters sleep on cpu.sem (a wait-bucket _sleep/wakeup
 * in the host layer) and the releasing owner hands the CPU to the head sleeper with a reservation.  Spinning for the lease is prohibited in this project:
 * the PS5 session of m3bo3 (bounded 20 us spin) was no better than m3bm and was removed on the owner's order; do not reintroduce it.
 */
/* Set by lkl_cpu_quiesce_try() (core HALT with live tasks): lease acquisition fails from now on; see cpu_irq.inc. */
static bool cpu_quiesced;
static void (*cpu_quiesce_notify)(void);	/* set by lkl_cpu_quiesce_arm(): called when the lease becomes free while quiesced */

/*
 * Control-plane acquisition (core/entry ctl ops; lkl_cpu_ctl_arm()).  A control thread (lklctl) that finds the lease busy used to sleep on cpu.sem
 * like any other waiter: unbounded and uninterruptible, so a wedged lease turned every ctl call into an unkillable process (slot3 Chrome wedge).
 * A thread the core has marked (budget_ms() != 0) instead waits OUTSIDE the sleeper protocol: it never registers in cpu.sleepers / cpu.sem (no
 * reservation or semaphore unit is ever owed to it, so abandoning the wait cannot lose a wakeup for anybody else), it retries the ordinary
 * non-woken acquisition after each lease release (cpu_ctl_notify, fired from the final release below) and gives up with -EBUSY when its budget
 * is spent or -EINTR when a signal arrives, before it touched any Linux state.  It can be overtaken by sleepers (reservations) - it only waits,
 * and an unlimited wait is exactly what it must not do.  Lost-wake proof: the waiter counts itself in cpu_ctl_waiters and reads the event word
 * BEFORE its probe; the probe saw the lease busy under cpu.lock, so the release that frees it takes cpu.lock after the probe released it and
 * then reads cpu_ctl_waiters (>= 1) and bumps the word: the wait returns at once or never sleeps.
 */
static unsigned int (*cpu_ctl_budget_ms)(void);
static unsigned int (*cpu_ctl_seen)(void);
static int (*cpu_ctl_wait)(unsigned int seen, unsigned int ms);
static void (*cpu_ctl_notify)(void);
static unsigned int cpu_ctl_waiters;

void lkl_cpu_ctl_arm(unsigned int (*budget_ms)(void), unsigned int (*seen)(void), int (*wait)(unsigned int seen, unsigned int ms),
		     void (*notify)(void))
{
	WRITE_ONCE(cpu_ctl_budget_ms, budget_ms);
	WRITE_ONCE(cpu_ctl_seen, seen);
	WRITE_ONCE(cpu_ctl_wait, wait);
	WRITE_ONCE(cpu_ctl_notify, notify);
}

static int __cpu_try_get_lock(int n, bool woken)
{
	lkl_thread_t self;

	if (__sync_fetch_and_add(&cpu.shutdown_gate, n) >= MAX_THREADS)
		return -2;

	lkl_ops->mutex_lock(cpu.lock);

	if (cpu.shutdown_gate >= MAX_THREADS || READ_ONCE(cpu_quiesced))
		return -1;

	self = lkl_ops->thread_self();

	/* The semaphore recipient must not leave an orphaned reservation. */
	if (woken && cpu.handoffs)
		cpu.handoffs--;

	if (cpu.owner && !lkl_ops->thread_equal(cpu.owner, self))
		return 0;

	if (!cpu.owner && cpu.handoffs && !woken) {
		if (!lkl_cpu_handoff_expired())
			return 0;
		cpu.handoff_barges++;
		cpu_acct_idle.barges++;
	}

#if LKL_CPU_OWNER_TRACE
	if (!cpu.owner && lkl_ops->cpu_lease_trace)
		lkl_cpu_record_owner_task();
#endif
#if defined(PS5_HOTPATH) && PS5_HOTPATH
	if (!cpu.owner) {
		cpu.profile_index = lkl_cpu_profile_slot();
		cpu.hold_start_ns = lkl_ops->time();
		lease_profile.slots[cpu.profile_index].acquisitions++;
	}
#endif
	if (!cpu.owner)
		lkl_cpu_acct_hold_begin(woken ? 0 : 1);
	if (woken) {
		cpu.handoff_barges = 0;
	}
	if (!cpu.owner && READ_ONCE(lkl_ident_on)) {
		/* Identity fast path (ident_gate.h): a lease hold is a writer interval, opened before any Linux code of it runs.  Opened
		 * only here (owner 0 -> self under cpu.lock), closed only at the final release: a recursive get is not an interval. */
		lkl_ident_gate_open(&lkl_ident_gate);
		lkl_ident_open = true;
	}
	cpu.owner = self;
	cpu.count++;
	LKL_CPU_TRACE(1, self);

	return 1;
}

static void __cpu_try_get_unlock(int lock_ret, int n)
{
	if (lock_ret >= -1)
		lkl_ops->mutex_unlock(cpu.lock);
	__sync_fetch_and_sub(&cpu.shutdown_gate, n);
}

void lkl_cpu_change_owner(lkl_thread_t owner)
{
#if !LKL_CPU_OWNER_TRACE && !(defined(PS5_HOTPATH) && PS5_HOTPATH)
	/*
	 * Patch 0328: a task bind or scheduler pass on the thread that already
	 * owns the lease (the common syscall bind: the calling thread schedules
	 * its own task) changes nothing.  Only the owner changes cpu.owner, so
	 * reading it unlocked is race-free; this skips a contended host mutex
	 * round trip per switch (F191/F192: "__switch_to glue" 13.6 us per jump
	 * bind).
	 */
	if (cpu.count == 1 && READ_ONCE(cpu.owner) &&
	    lkl_ops->thread_equal(READ_ONCE(cpu.owner), owner))
		return;
#endif
	lkl_ops->mutex_lock(cpu.lock);
	if (cpu.count > 1)
		lkl_bug("bad count while changing owner\n");
	LKL_CPU_TRACE(2, cpu.owner);
#if LKL_CPU_OWNER_TRACE
	if (lkl_ops->cpu_lease_trace)
		lkl_cpu_record_owner_task();
#endif
#if defined(PS5_HOTPATH) && PS5_HOTPATH
	lease_profile.slots[cpu.profile_index].hold_ns +=
		lkl_ops->time() - cpu.hold_start_ns;
	cpu.profile_index = lkl_cpu_profile_slot();
	cpu.hold_start_ns = lkl_ops->time();
#endif
	cpu.owner = owner;
	LKL_CPU_TRACE(3, owner);
	lkl_ops->mutex_unlock(cpu.lock);
}



int lkl_cpu_get(void)
{
	int ret;
	bool blocked = false;
	u64 wait_start = 0;
#if defined(PS5_HOTPATH) && PS5_HOTPATH
	u64 started_ns = lkl_ops->time();
#endif

	if (lkl_ops->cpu_acquire)
		lkl_ops->cpu_acquire();

	ret = __cpu_try_get_lock(1, false);

	if (unlikely(ret == 0 && READ_ONCE(cpu_ctl_budget_ms))) {
		unsigned int budget = READ_ONCE(cpu_ctl_budget_ms)();

		if (budget) {
			u64 deadline = lkl_ops->time() + (u64)budget * 1000000ULL;
			bool gave_up = false;

			__cpu_try_get_unlock(ret, 1);	/* drop the lock and the gate count of the first probe */
			__sync_fetch_and_add(&cpu_ctl_waiters, 1);
			for (;;) {
				unsigned int seen = READ_ONCE(cpu_ctl_seen)();
				u64 now;
				int w;

				ret = __cpu_try_get_lock(1, false);
				if (ret != 0)
					break;	/* acquired (ret > 0, lock + gate held) or shut down (ret < 0): the common tail below */
				__cpu_try_get_unlock(ret, 1);
				now = lkl_ops->time();
				if (now >= deadline) {
					ret = -EBUSY;
					gave_up = true;
					break;
				}
				w = READ_ONCE(cpu_ctl_wait)(seen, (unsigned int)((deadline - now + 999999ULL) / 1000000ULL));
				if (w == 3) {
					ret = -EINTR;
					gave_up = true;
					break;
				}
				if (w == 1) {
					ret = -ESHUTDOWN;	/* the core is DEAD: Linux will not come back */
					gave_up = true;
					break;
				}
			}
			__sync_fetch_and_sub(&cpu_ctl_waiters, 1);
			if (gave_up)
				return ret;	/* nothing held: the lock and the gate were given back before the wait */
			goto got;
		}
	}
	while (ret == 0) {
		unsigned int waiters;

		cpu.sleepers++;
		waiters = cpu.sleepers + cpu.handoffs;
		if (waiters > cpu_acct.max_waiters)
			cpu_acct.max_waiters = waiters;
		__cpu_try_get_unlock(ret, 0);
		if (!blocked) {
			blocked = true;
			wait_start = lkl_cpu_acct_tsc();
		}
		lkl_sched_profile_event(LKL_SCHED_PROFILE_CPU_SEM_WAIT);
		if (lkl_ops->sleep_pri)
			lkl_ops->sleep_pri(1);	/* we wake at the priority we have now: let the host arrange it while we run (cpu.lock is not held) */
		lkl_ops->sem_down(cpu.sem);
		ret = __cpu_try_get_lock(0, true);
	}

got:
#if defined(PS5_HOTPATH) && PS5_HOTPATH
	if (ret >= 0 && cpu.count == 1)
		lease_profile.slots[cpu.profile_index].wait_ns +=
			lkl_ops->time() - started_ns;
#endif
	if (ret > 0 && cpu.count == 1) {
		/* Only the immediate caller: __builtin_return_address(1) walks the CALLER's frame pointer, which is not a frame pointer at all
		 * in code compiled without one (the PIC core, FreeBSD callers) and faulted on a zero %rbp (v15, BOOT stage 10).  Sites are keyed
		 * by acct_pc; acct_caller_pc stays 0. */
		cpu.acct_pc = (unsigned long)__builtin_return_address(0);
		cpu.acct_caller_pc = 0;
	}
	if (blocked && ret > 0) {
		cpu_acct.waits++;
		cpu_acct.wait_tsc += lkl_cpu_acct_tsc() - wait_start;
	}
	__cpu_try_get_unlock(ret, 1);
	/*
	 * Linux wakeups may change CPU ownership via scheduling hooks.  Run
	 * them only after dropping the host CPU-status mutex, with the newly
	 * acquired outermost lease still held.  Recursive gets are not handoffs.
	 */
	if (ret > 0 && cpu.count == 1 && lkl_courtesy_lease &&
	    waitqueue_active(&lkl_courtesy_wait))
		wake_up_all(&lkl_courtesy_wait);

	return ret;
}

int lkl_cpu_try_get(void)
{
	int ret;

	ret = __cpu_try_get_lock(1, false);
	__cpu_try_get_unlock(ret, 1);

	return ret;
}

void lkl_cpu_put(void)
{
	bool post = false, wake_waiter;

	lkl_ops->mutex_lock(cpu.lock);

	if (!cpu.count || !cpu.owner ||
	    !lkl_ops->thread_equal(cpu.owner, lkl_ops->thread_self()))
		lkl_bug("%s: unbalanced put\n", __func__);

	while (cpu.irqs_pending && !irqs_disabled()) {
		cpu.irqs_pending = false;
		lkl_cpu_acct_irq_defer_add(lkl_cpu_acct_tsc() - cpu.irq_pend_tsc);
		lkl_ops->mutex_unlock(cpu.lock);
		run_irqs();
		lkl_ops->mutex_lock(cpu.lock);
	}

	/* Wake exactly one registered sleeping lease waiter. */
	wake_waiter = cpu.count == 1 && cpu.sleepers != 0;

	if (cpu.count == 1 && !wake_waiter &&
	    test_ti_thread_flag(current_thread_info(), TIF_HOST_THREAD) &&
	    lkl_sched_needs_pass()) {
		lkl_sched_profile_event(LKL_SCHED_PROFILE_FAIRNESS_PASS);
		if (in_interrupt())
			lkl_bug("%s: in interrupt\n", __func__);
		lkl_ops->mutex_unlock(cpu.lock);
		thread_sched_jb();
		return;
	}

	if (--cpu.count > 0) {
		LKL_CPU_TRACE(4, cpu.owner);
		lkl_ops->mutex_unlock(cpu.lock);
		return;
	}

	lkl_cpu_acct_hold_end();

	if (cpu.sleepers) {
		cpu.sleepers--;
		cpu.handoffs++;
		cpu.handoff_tsc = cpu_acct_hold_end_tsc;
		lkl_sched_profile_event(LKL_SCHED_PROFILE_CPU_SEM_POST);
		post = true;
	}
	cpu_acct_idle_since = (cpu.sleepers || cpu.handoffs) ?
		cpu_acct_hold_end_tsc : 0;

#if defined(PS5_HOTPATH) && PS5_HOTPATH
	lease_profile.slots[cpu.profile_index].hold_ns +=
		lkl_ops->time() - cpu.hold_start_ns;
#endif
	LKL_CPU_TRACE(2, cpu.owner);
	if (lkl_ident_open) {
		/* Identity fast path (ident_gate.h): the last act of the hold.  The task finishing its entry publishes its answers for the
		 * gate value the close stores; no Linux code runs after this point until the next grant. */
		lkl_ident_publish_final();
		lkl_ident_gate_close(&lkl_ident_gate);
		lkl_ident_open = false;
	}
	cpu.owner = 0;
	if (unlikely(READ_ONCE(cpu_quiesced)) && READ_ONCE(cpu_quiesce_notify))
		cpu_quiesce_notify();	/* the quiescer sleeps on this event (core HALT / DEAD unwinders); a wake that never sleeps */
	if (unlikely(READ_ONCE(cpu_ctl_waiters)) && READ_ONCE(cpu_ctl_notify))
		cpu_ctl_notify();	/* a control thread is waiting for a free lease (bounded, interruptible): wake it; never sleeps */

	/*
	 * Post after dropping cpu.lock: the woken thread's first act is to take
	 * it, so posting under the lock makes it block on the mutex right away.
	 * The gate keeps lkl_cpu_cleanup() from freeing cpu.sem under us.
	 */
	if (post)
		__sync_fetch_and_add(&cpu.shutdown_gate, 1);
	lkl_ops->mutex_unlock(cpu.lock);
	if (post) {
		lkl_ops->sem_up(cpu.sem);
		__sync_fetch_and_sub(&cpu.shutdown_gate, 1);
	}
}









