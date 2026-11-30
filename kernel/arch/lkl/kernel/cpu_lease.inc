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
#ifdef CONFIG_LKL_SMP
#define LKL_CPU_PROTOCOL_LINE_(n) #n
#define LKL_CPU_PROTOCOL_LINE(n) LKL_CPU_PROTOCOL_LINE_(n)
#define LKL_CPU_PROTOCOL_BUG(fmt, ...) do { \
	static const char reason[] = "lkl: cpu protocol " \
		LKL_CPU_PROTOCOL_LINE(__LINE__) ": " fmt; \
	lkl_ops->print(reason, sizeof(reason) - 1); \
	lkl_ops->panic(); \
	unreachable(); \
} while (0)
#define LKL_CPU_PROTOCOL_BUG_LOCKED(...) do { \
	lkl_ops->mutex_unlock(cpu_lock); \
	LKL_CPU_PROTOCOL_BUG(__VA_ARGS__); \
} while (0)
#endif

/* The exported gate state remains inert in an SMP build. */
u64 lkl_ident_gate = LKL_IDENT_GATE_INIT;
int lkl_ident_on;
#ifndef CONFIG_LKL_SMP
static bool lkl_ident_open;
void lkl_ident_publish_final(void);

static bool lkl_cpu_handoff_expired(void)
{
	if (cpu.handoff_barges >= LKL_CPU_HANDOFF_MAX_BARGES)
		return false;
	return lkl_cpu_acct_tsc() - cpu.handoff_tsc >
		LKL_CPU_HANDOFF_EXPIRE_TSC;
}
#endif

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

#ifdef CONFIG_LKL_SMP
static void lkl_cpu_acquire_locked(struct lkl_cpu *cpu, lkl_thread_t self,
				   bool woken)
{
	if (!cpu->owner) {
#if LKL_CPU_OWNER_TRACE
		if (lkl_ops->cpu_lease_trace)
			lkl_cpu_record_owner_task(cpu);
#endif
#if defined(PS5_HOTPATH) && PS5_HOTPATH
		cpu->profile_index = lkl_cpu_profile_slot(cpu);
		cpu->hold_start_ns = lkl_ops->time();
		lkl_cpu_stats(cpu)->profile.slots[cpu->profile_index].acquisitions++;
#endif
		lkl_cpu_acct_hold_begin(cpu, woken ? 0 : 1);
	}
	if (woken)
		cpu->handoff_barges = 0;

	WRITE_ONCE(cpu->owner, self);
	cpu->count++;
	LKL_CPU_TRACE(cpu, 1, self);
}

static struct lkl_cpu *lkl_cpu_candidate(int nr, bool woken)
{
	struct lkl_cpu *cpu = &lkl_cpus[nr];

	return !cpu->owner && !cpu->target_handoff &&
		!!cpu->handoffs == woken && cpu_online(nr) &&
		(woken || lkl_cpu_stopping() || !lkl_sched_rq_busy(nr)) ?
		cpu : NULL;
}
static void lkl_cpu_note_owner(struct lkl_cpu *cpu, struct task_struct *task)
{
	unsigned int i;

	if (!task) {
		WRITE_ONCE(cpu->owner_pid, 0);
		WRITE_ONCE(cpu->owner_comm[0], 0);
		WRITE_ONCE(cpu->owner_state, 0);
		WRITE_ONCE(cpu->owner_key, 0);
		return;
	}
	WRITE_ONCE(cpu->owner_pid, READ_ONCE(task->pid));
	WRITE_ONCE(cpu->owner_state, READ_ONCE(task->__state));
	WRITE_ONCE(cpu->owner_key, READ_ONCE(task->thread.acct_key));
	for (i = 0; i < sizeof(cpu->owner_comm); i++)
		WRITE_ONCE(cpu->owner_comm[i], READ_ONCE(task->comm[i]));
}

static void lkl_cpu_enter(struct lkl_cpu *cpu)
{
	lkl_thread_token_enter(cpu->id);
	lkl_cpu_note_owner(cpu, current);
}

/*
 * Return with the gate reference and mutex held (except -2, no mutex).
 * A semaphore unit grants a reserved token, not merely permission to race
 * with fresh callers. SMP never expires these FIFO grants.
 */
/* A contended nowait probe returns -EAGAIN without the mutex. */
static int __cpu_try_get_lock(int n, bool woken, int requested, bool nowait,
			     struct lkl_cpu **acquired)
{
	struct lkl_cpu *cpu;
	lkl_thread_t self;

	if (__sync_fetch_and_add(&cpu_shutdown_gate, n) >= MAX_THREADS)
		return -2;

	if (!READ_ONCE(cpu_lock))
		return -2;
	if (nowait) {
		if (!lkl_smp_ops.mutex_trylock(cpu_lock))
			return -EAGAIN;	/* no transition lock */
	} else
		lkl_ops->mutex_lock(cpu_lock);
	if (READ_ONCE(cpu_shutdown_gate) >= MAX_THREADS ||
	    READ_ONCE(cpu_quiesced))
		return -1;

	self = lkl_ops->thread_self();
	{
		int nr = lkl_cpu_find(self);

		if (nr >= 0) {
			if (requested >= 0 && requested != nr)
				return 0;
			cpu = &lkl_cpus[nr];
		} else if (requested >= 0) {
			cpu = &lkl_cpus[requested];
			if (!cpu_online(requested))
				return -1;
			if (cpu->owner || cpu->handoffs ||
			    cpu->target_handoff != woken ||
			    (!woken && !lkl_cpu_stopping() && lkl_sched_rq_busy(requested)))
				return 0;
			cpu->target_handoff = false;
			if (woken)
				cpu_waiters_total--;
		} else {
			struct task_struct *bound = lkl_host_bound_task();
			int preferred = bound ? task_cpu(bound) : -1;

			cpu = lkl_cpu_valid(preferred) ?
				lkl_cpu_candidate(preferred, woken) : NULL;
			for (nr = 0; !cpu && nr < lkl_ncpus(); nr++)
				cpu = lkl_cpu_candidate(nr, woken);
			if (!cpu)
				return 0;
			if (woken)
				cpu->handoffs--;
			if (woken)
				cpu_waiters_total--;
		}
	}
	lkl_cpu_acquire_locked(cpu, self, woken);
	*acquired = cpu;
	return 1;
}

static void __cpu_try_get_unlock(int lock_ret, int n)
{
	if (lock_ret >= -1)
		lkl_ops->mutex_unlock(cpu_lock);
	__sync_fetch_and_sub(&cpu_shutdown_gate, n);
}

int lkl_cpu_boot_get(int nr)
{
	struct lkl_cpu *cpu;
	struct lkl_sem *sem;
	lkl_thread_t self = lkl_ops->thread_self();
	int ret = -ESHUTDOWN;

	if (!lkl_cpu_valid(nr))
		return -EINVAL;
	if (__sync_fetch_and_add(&cpu_shutdown_gate, 1) >= MAX_THREADS)
		goto out;
	/* This CPU's targeted queue is allocated before running its Linux task. */
	sem = lkl_ops->sem_alloc(0);
	if (!sem) {
		ret = -ENOMEM;
		goto out;
	}
	cpu = &lkl_cpus[nr];
	lkl_ops->mutex_lock(cpu_lock);
	if (!lkl_cpu_stopping()) {
		ret = -EBUSY;
		if (!cpu->target_sem && !cpu->owner && lkl_cpu_find(self) < 0) {
			cpu->target_sem = sem;
			sem = NULL;
			lkl_cpu_acquire_locked(cpu, self, false);
			lkl_cpu_note_owner(cpu, current);
			ret = 0;
		}
	}
	lkl_ops->mutex_unlock(cpu_lock);
	if (sem)
		lkl_ops->sem_free(sem);
out:
	__sync_fetch_and_sub(&cpu_shutdown_gate, 1);
	return ret;
}

void lkl_cpu_switch_owner(lkl_thread_t owner, bool carrier)
{
	struct lkl_cpu *cpu = lkl_cpu_this();

	if (unlikely(!cpu))
		LKL_CPU_PROTOCOL_BUG("%s: no CPU token\n", __func__);
#if !LKL_CPU_OWNER_TRACE && !(defined(PS5_HOTPATH) && PS5_HOTPATH)
	/*
	 * Patch 0328: a task bind or scheduler pass on the thread that already
	 * owns the lease (the common syscall bind: the calling thread schedules
	 * its own task) changes nothing.  Only the owner changes cpu.owner, so
	 * reading it unlocked is race-free; this skips a contended host mutex
	 * round trip per switch (F191/F192: "__switch_to glue" 13.6 us per jump
	 * bind).
	 */
	if (!carrier && cpu->count == 1 && READ_ONCE(cpu->owner) &&
	    lkl_ops->thread_equal(READ_ONCE(cpu->owner), owner))
		return;
#endif
	lkl_ops->mutex_lock(cpu_lock);
	if (cpu->count > 1)
		LKL_CPU_PROTOCOL_BUG_LOCKED("bad count while changing owner\n");
	LKL_CPU_TRACE(cpu, 2, cpu->owner);
	lkl_cpu_note_owner(cpu, lkl_sched_token_current(cpu->id));
#if defined(PS5_HOTPATH) && PS5_HOTPATH
	lkl_cpu_stats(cpu)->profile.slots[cpu->profile_index].hold_ns +=
		lkl_ops->time() - cpu->hold_start_ns;
	cpu->profile_index = lkl_cpu_profile_slot(cpu);
	cpu->hold_start_ns = lkl_ops->time();
#endif
	if (carrier)
		__atomic_fetch_or(&cpu->carrier_wake, LKL_IDLE_NOMINATED,
				  __ATOMIC_RELEASE);
	WRITE_ONCE(cpu->owner, owner);
	LKL_CPU_TRACE(cpu, 3, owner);
	lkl_ops->mutex_unlock(cpu_lock);
}

void lkl_cpu_change_owner(lkl_thread_t owner)
{
	lkl_cpu_switch_owner(owner, false);
}

static void lkl_cpu_acquire_cancel(void);

static __always_inline int lkl_cpu_get_on(int requested, unsigned long caller,
					 bool budgeted)
{
	struct lkl_cpu *cpu = NULL;
	int ret;
	bool blocked = false;
	u64 wait_start = 0;
#if defined(PS5_HOTPATH) && PS5_HOTPATH
	u64 started_ns = lkl_ops->time();
#endif

	if (lkl_ops->cpu_acquire)
		lkl_ops->cpu_acquire();

	ret = __cpu_try_get_lock(1, false, requested, false, &cpu);

	if (budgeted && unlikely(ret == 0 && READ_ONCE(cpu_ctl_budget_ms))) {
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

				ret = __cpu_try_get_lock(1, false, requested, false, &cpu);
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
		struct lkl_sem *sem = cpu_sem;

		if (requested >= 0) {
			lkl_cpus[requested].target_sleepers++;
			sem = lkl_cpus[requested].target_sem;
		} else
			cpu_sleepers++;
		cpu_waiters_total++;
		waiters = lkl_cpu_waiters();
		if (waiters > cpu_max_waiters)
			WRITE_ONCE(cpu_max_waiters, waiters);
		__cpu_try_get_unlock(ret, 0);
		if (!blocked) {
			blocked = true;
			wait_start = lkl_cpu_acct_tsc();
		}
		lkl_sched_profile_event(LKL_SCHED_PROFILE_CPU_SEM_WAIT);
		if (lkl_ops->sleep_pri)
			lkl_ops->sleep_pri(1);	/* we wake at the priority we have now: let the host arrange it while we run (cpu.lock is not held) */
		lkl_smp_ops.sem_down_cleanup(sem, lkl_cpu_acquire_cancel);
		ret = __cpu_try_get_lock(0, true, requested, false, &cpu);
	}

got:
#if defined(PS5_HOTPATH) && PS5_HOTPATH
	if (ret > 0 && cpu->count == 1)
		lkl_cpu_stats(cpu)->profile.slots[cpu->profile_index].wait_ns +=
			lkl_ops->time() - started_ns;
#endif
	if (ret > 0 && cpu->count == 1) {
		/* Only the immediate caller: __builtin_return_address(1) walks the CALLER's frame pointer, which is not a frame pointer at all
		 * in code compiled without one (the PIC core, FreeBSD callers) and faulted on a zero %rbp (v15, BOOT stage 10).  Sites are keyed
		 * by acct_pc; acct_caller_pc stays 0. */
		cpu->acct_pc = caller;
		cpu->acct_caller_pc = 0;
	}
	if (blocked && ret > 0) {
		struct lkl_cpu_account *acct = lkl_cpu_stats(cpu);
		u64 cycles = lkl_cpu_acct_tsc() - wait_start;
		unsigned int kind = requested >= 0;

		acct->holds.waits++;
		acct->holds.wait_tsc += cycles;
		acct->wait_kind_n[kind]++;
		acct->wait_kind_tsc[kind] += cycles;
	}
	__cpu_try_get_unlock(ret, 1);
	if (ret > 0 && cpu->count == 1)
		lkl_cpu_enter(cpu);

	return ret;
}

/* Cumulative totals; a moving snapshot may pair a count with an adjacent
 * cycle update, as do the existing lease snapshots. */
void lkl_cpu_wait_kind_snapshot(u64 n[2], u64 tsc[2])
{
	unsigned int cpu, kind;

	n[0] = n[1] = tsc[0] = tsc[1] = 0;
	for (cpu = 0; cpu < lkl_ncpus(); cpu++)
		for (kind = 0; kind < 2; kind++) {
			n[kind] += READ_ONCE(cpu_accounts[cpu].wait_kind_n[kind]);
			tsc[kind] += READ_ONCE(cpu_accounts[cpu].wait_kind_tsc[kind]);
		}
}

static void lkl_cpu_release_control(void)
{
	/* The shared control task can be destroyed after dropping its mutex. */
	if (!lkl_host_bound_task())
		lkl_thread_set_current(NULL);
	lkl_host_control_unlock();
}

static int lkl_cpu_retry_parked(struct task_struct *p)
{
	int cpu = READ_ONCE(p->migration_disabled) ? task_cpu(p) :
		  cpumask_any_and(p->cpus_ptr, cpu_online_mask);

	/* TLS is still the idle carrier; no Linux continuation is dropped. */
	lkl_cpu_put_for_bind();
	return lkl_cpu_get_for(cpu);
}

static __always_inline int lkl_cpu_get_as(unsigned long caller, bool need_task)
{
	struct task_struct *task = NULL, *control = NULL;
	int ret;

	if (!lkl_cpu_held_by_self() && !lkl_cpu_stopping()) {
		task = lkl_host_bound_task();
		/*
		 * After do_exit() an endpoint's host thread only completes its
		 * handle's exit record, which never sleeps. It borrows the
		 * token's carrier instead of queueing for the one control task
		 * behind every attach, detach and reap.
		 */
		if (!task && (need_task || !lkl_host_exit_tail())) {
			ret = lkl_host_control_lock(false, caller, &control);
			if (ret)
				return ret;
			task = control;
		}
	}
	ret = lkl_cpu_get_on(-1, caller, true);
	if (ret > 0 && task) {
		while (!control && READ_ONCE(task->thread.ext_user_parked)) {
			if (lkl_thread_enter_detached(task)) {
				lkl_cpu_note_owner(lkl_cpu_this(), task);
				return ret;
			}
			ret = lkl_cpu_retry_parked(task);
			if (ret < 0) {
				lkl_ops->thread_exit();
				unreachable();
			}
		}
		switch_to_host_task(task);
		if (control)
			lkl_host_control_acct_enter();
	} else if (ret <= 0 && control)
		lkl_cpu_release_control();
	return ret;
}

int lkl_cpu_get(void)
{
	return lkl_cpu_get_as((unsigned long)__builtin_return_address(0), false);
}

int lkl_cpu_get_task(unsigned long site)
{
	return lkl_cpu_get_as(site, true);
}

int lkl_cpu_get_borrowed(void)
{
	return lkl_cpu_get_on(-1, (unsigned long)__builtin_return_address(0),
			      false);
}

int lkl_cpu_try_get_borrowed(void)
{
	struct lkl_cpu *cpu;
	int ret = __cpu_try_get_lock(1, false, -1, true, &cpu);

	__cpu_try_get_unlock(ret, 1);
	if (ret > 0 && cpu->count == 1)
		lkl_cpu_enter(cpu);
	return ret == -EAGAIN ? 0 : ret;
}

int lkl_cpu_get_for(int nr)
{
	int held = lkl_cpu_self();

	if (!lkl_cpu_valid(nr))
		return -EINVAL;
	if (held >= 0 && held != nr)
		return -EDEADLK;
	return lkl_cpu_get_on(nr, (unsigned long)__builtin_return_address(0), false);
}

int lkl_cpu_try_get(void)
{
	struct lkl_cpu *cpu;
	int ret;
	struct task_struct *control = NULL;

	if (!lkl_cpu_held_by_self() && !lkl_cpu_stopping()) {
		ret = lkl_host_control_lock(true,
			(unsigned long)__builtin_return_address(0), &control);
		if (ret)
			return 0;
	}

	ret = __cpu_try_get_lock(1, false, -1, true, &cpu);
	__cpu_try_get_unlock(ret, 1);
	if (ret > 0 && cpu->count == 1)
		lkl_cpu_enter(cpu);
	else if (ret <= 0 && control)
		lkl_cpu_release_control();
	if (control && ret > 0)
		lkl_host_control_acct_enter();
	return ret == -EAGAIN ? 0 : ret;
}

bool lkl_cpu_stopping(void)
{
	return READ_ONCE(cpu_quiesced) ||
		READ_ONCE(cpu_shutdown_gate) >= MAX_THREADS;
}

static bool lkl_cpu_any_owned(void)
{
	unsigned int nr;

	for (nr = 0; nr < lkl_ncpus(); nr++)
		if (lkl_cpu_owner(nr))
			return true;
	return false;
}

static bool cpu_shutdown_signalled;

struct lkl_cpu_cancelled {
	unsigned int any, target[NR_CPUS];
};

static unsigned int lkl_cpu_cancel_target_waiters(struct lkl_cpu *cpu)
{
	unsigned int count = cpu->target_sleepers;

	cpu->target_handoff = false;
	cpu->target_sleepers = 0;
	return count;
}

/* Snapshot and cancel under cpu_lock; returning waiters need the same lock. */
static void lkl_cpu_cancel_waiters(struct lkl_cpu_cancelled *cancelled)
{
	unsigned int nr;

	for (nr = 0; nr < lkl_ncpus(); nr++) {
		lkl_cpus[nr].handoffs = 0;
		cancelled->target[nr] = lkl_cpu_cancel_target_waiters(&lkl_cpus[nr]);
	}
	cancelled->any = cpu_sleepers;
	cpu_sleepers = 0;
	cpu_waiters_total = 0;
}

/* Never wake arbitrarily many host waiters under the transition lock. */
static void lkl_cpu_post_cancelled(const struct lkl_cpu_cancelled *cancelled)
{
	unsigned int nr, count;

	for (count = cancelled->any; count; count--)
		lkl_ops->sem_up(cpu_sem);
	for (nr = 0; nr < lkl_ncpus(); nr++)
		for (count = cancelled->target[nr]; count; count--)
			lkl_ops->sem_up(lkl_cpus[nr].target_sem);
}

/* The host has dequeued this waiter and will unwind as soon as we return. */
static void lkl_cpu_acquire_cancel(void)
{
	struct lkl_cpu_cancelled cancelled;

	lkl_ops->mutex_lock(cpu_lock);
	/*
	 * DEAD is permanent. Cancel every registration: this waiter may
	 * already have a reserved grant whose sem_up is still in flight.
	 */
	WRITE_ONCE(cpu_quiesced, true);
	lkl_cpu_cancel_waiters(&cancelled);
	lkl_ops->mutex_unlock(cpu_lock);
	lkl_cpu_post_cancelled(&cancelled);
	__sync_fetch_and_sub(&cpu_shutdown_gate, 1);
	if (lkl_host_control_owned())
		lkl_cpu_release_control();
}

static bool lkl_cpu_finish_shutdown(void)
{
	if (cpu_shutdown_signalled ||
	    READ_ONCE(cpu_shutdown_gate) < MAX_THREADS || lkl_cpu_any_owned())
		return false;
	smp_store_release(&cpu_shutdown_signalled, true);
	return true;
}

/* Each wake reason joins the existing credit or owns exactly one physical
 * post, including when that post is delayed or its grant isn't acknowledged.
 */
static void lkl_cpu_carrier_post(struct lkl_cpu *cpu, struct lkl_sem *sem,
				 unsigned int reason)
{
	unsigned int old = READ_ONCE(cpu->carrier_wake);

	do {
		if ((old & LKL_IDLE_CANCELLED) ||
		    (!reason && (!(old & LKL_IDLE_WAITING) ||
				 (old & LKL_IDLE_CREDIT))))
			return;
	} while (!try_cmpxchg(&cpu->carrier_wake, &old,
			      old | LKL_IDLE_CREDIT | reason));
	if (!(old & LKL_IDLE_CREDIT))
		lkl_ops->sem_up(sem);
}

/* Event publication and owner clear are ordered against one another. A
 * producer can reserve a kick only while the carrier has armed its wait.
 */
static void lkl_cpu_maybe_wake_idle(struct lkl_cpu *cpu)
{
	struct task_struct *task;

	if (!cpu_online(cpu->id) || !READ_ONCE(cpu->events) ||
	    READ_ONCE(cpu->owner) || READ_ONCE(cpu->handoffs) ||
	    READ_ONCE(cpu->target_handoff))
		return;
	task = smp_load_acquire(&cpu->idle_host);
	if (task)
		lkl_cpu_carrier_post(cpu, task_thread_info(task)->sched_sem, 0);
}

static void lkl_cpu_drain(struct lkl_cpu *cpu)
{
	if (READ_ONCE(cpu->events) && !irqs_disabled() && !in_interrupt())
		run_irqs();
}

/* End the outermost hold; called with the transition lock and count == 0. */
static void lkl_cpu_release_locked(struct lkl_cpu *cpu)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(cpu);
	struct lkl_sem *post = NULL;
	void (*quiet)(void) = NULL;
	void (*ctl)(void) = NULL;
	bool shutdown;

	if (!lkl_cpu_stopping() && cpu_online(cpu->id)) {
		/*
		 * Before publishing a free token: the native idle carrier is
		 * in its lease wait or already has one notification in flight.
		 * A normal scheduler switch by the carrier never lends a token.
		 */
		if (!cpu->idle_host ||
		    lkl_sched_token_current(cpu->id) != cpu->idle_host ||
		    !(READ_ONCE(cpu->carrier_wake) & LKL_IDLE_WAITING))
			LKL_CPU_PROTOCOL_BUG_LOCKED("free token without idle carrier\n");

		/* A reserved token must be honoured, so reserve only if the
		 * carrier has no runnable kernel work at this release.
		 */
		if (lkl_sched_rq_busy(cpu->id)) {
			__atomic_fetch_or(&cpu->events, LKL_CPU_EV_RESCHED, __ATOMIC_RELAXED);
		} else if (cpu->target_sleepers &&
			   (!cpu_sleepers || !cpu->last_grant_targeted)) {
			cpu->target_sleepers--;
			cpu->target_handoff = true;
			cpu->last_grant_targeted = true;
			post = cpu->target_sem;
		} else if (cpu_sleepers) {
			cpu_sleepers--;
			cpu->handoffs++;
			cpu->last_grant_targeted = false;
			post = cpu_sem;
		}
	}
	if (post) {
		cpu->handoff_tsc = acct->hold_end_tsc;
		lkl_sched_profile_event(LKL_SCHED_PROFILE_CPU_SEM_POST);
	}
	acct->idle_since = (cpu_sleepers || cpu->handoffs || post) ?
		acct->hold_end_tsc : 0;
#if defined(PS5_HOTPATH) && PS5_HOTPATH
	acct->profile.slots[cpu->profile_index].hold_ns +=
		lkl_ops->time() - cpu->hold_start_ns;
#endif
	LKL_CPU_TRACE(cpu, 2, cpu->owner);
	/*
	 * Keep the host objects alive across owner=0 and any wake after unlock.
	 * SMP shutdown may now see the last holder disappear.
	 */
	__sync_fetch_and_add(&cpu_shutdown_gate, 1);
	WRITE_ONCE(cpu->owner, 0);
	if (unlikely(READ_ONCE(cpu_quiesced)))
		quiet = READ_ONCE(cpu_quiesce_notify);
	if (unlikely(READ_ONCE(cpu_ctl_waiters)))
		ctl = READ_ONCE(cpu_ctl_notify);
	shutdown = lkl_cpu_finish_shutdown();
	lkl_ops->mutex_unlock(cpu_lock);
	if (quiet)
		quiet();
	if (ctl)
		ctl();
	if (shutdown)
		lkl_ops->sem_up(cpu_shutdown_sem);
	if (post)
		lkl_ops->sem_up(post);
	smp_mb();
	if (!lkl_cpu_stopping())
		lkl_cpu_maybe_wake_idle(cpu);
	__sync_fetch_and_sub(&cpu_shutdown_gate, 1);
}

static void lkl_cpu_put_internal(bool release_control)
{
	struct lkl_cpu *cpu = lkl_cpu_this();
	struct task_struct *detached = NULL;
	bool drop_control = cpu && release_control && cpu->count == 1 &&
		lkl_host_control_owned();

	if (unlikely(!cpu))
		LKL_CPU_PROTOCOL_BUG("%s: no CPU token\n", __func__);
	if (!lkl_cpu_stopping()) {
		lkl_cpu_drain(cpu);
		if (!irqs_disabled() && !in_interrupt())
			lkl_cpu_flush_idle_wakes(cpu->id);
	}
	if (cpu->count == 1)
		detached = lkl_thread_detached_task(cpu->id);
	if (detached && !lkl_cpu_stopping()) {
		unsigned long flags;

		local_irq_save(flags);
		rcu_note_context_switch(false);
		local_irq_restore(flags);
		lkl_thread_charge_detached(detached);
		if (atomic64_read(&detached->thread.pending_user_ns) +
		    atomic64_read(&detached->thread.pending_kernel_ns) >= NSEC_PER_MSEC)
			lkl_flush_native_time(detached);
		clear_tsk_need_resched(detached);
	}
	if (drop_control && !lkl_cpu_stopping() &&
	    lkl_host_is_control_task(current))
		lkl_sched_park(current);
	lkl_ops->mutex_lock(cpu_lock);
	if (!cpu->count || !cpu->owner ||
	    !lkl_ops->thread_equal(cpu->owner, lkl_ops->thread_self()))
		LKL_CPU_PROTOCOL_BUG_LOCKED("%s: unbalanced put\n", __func__);

	/* Detached endpoints put directly; an attached task must jump out. */
	if (cpu->count == 1 && !lkl_cpu_stopping() &&
	    lkl_sched_token_current(cpu->id) != READ_ONCE(cpu->idle_host)) {
		struct thread_info *ti = current_thread_info();
		if (unlikely(lkl_sched_token_current(cpu->id) != ti->task))
			LKL_CPU_PROTOCOL_BUG_LOCKED("put of mismatched attached task\n");
		if (!test_ti_thread_flag(ti, TIF_HOST_THREAD))
			LKL_CPU_PROTOCOL_BUG_LOCKED("put of active kernel task\n");
		lkl_sched_profile_event(LKL_SCHED_PROFILE_FAIRNESS_PASS);
		if (in_interrupt())
			LKL_CPU_PROTOCOL_BUG_LOCKED("%s: in interrupt\n", __func__);
		lkl_ops->mutex_unlock(cpu_lock);
		lkl_thread_sched_jb();
		if (drop_control)
			lkl_cpu_release_control();
		return;
	}
	if (--cpu->count) {
		LKL_CPU_TRACE(cpu, 4, cpu->owner);
		lkl_ops->mutex_unlock(cpu_lock);
		return;
	}
	/* Expensive diagnostic accounting and TLS work don't serialize tokens. */
	lkl_ops->mutex_unlock(cpu_lock);
	lkl_cpu_acct_hold_end(cpu);
	lkl_thread_token_leave();
	lkl_ops->mutex_lock(cpu_lock);
	/*
	 * Publish the native endpoint's final on_cpu=0 before making its
	 * token available. A new hold can set on_cpu=1 immediately after
	 * owner=0; the old releaser must not clear that new execution.
	 */
	if (detached)
		smp_store_release(&detached->on_cpu, 0);
	lkl_cpu_release_locked(cpu);
	if (drop_control)
		lkl_cpu_release_control();
}

void lkl_cpu_put(void)
{
	lkl_cpu_put_internal(true);
}

void lkl_cpu_put_for_bind(void)
{
	lkl_cpu_put_internal(false);
}

bool lkl_cpu_can_block(void)
{
	return lkl_cpu_this()->count == 1;
}

void lkl_cpu_put_blocked(void)
{
	struct lkl_cpu *cpu = lkl_cpu_this();

	if (unlikely(!cpu || cpu->count != 1))
		LKL_CPU_PROTOCOL_BUG("unbalanced direct block\n");

	lkl_cpu_acct_hold_end(cpu);
	lkl_cpu_flush_idle_wakes(cpu->id);
	lkl_irq_enable_for_release(cpu->id);
	lkl_thread_set_current(NULL);

	lkl_ops->mutex_lock(cpu_lock);
	cpu->count = 0;
	lkl_cpu_release_locked(cpu);
}

int lkl_cpu_resume_detached(struct task_struct *p, int pinned_cpu)
{
	int cpu = pinned_cpu;
	int ret;

	if (cpu < 0 && !cpumask_test_cpu(task_cpu(p), p->cpus_ptr))
		cpu = cpumask_any_and(p->cpus_ptr, cpu_online_mask);
	if (cpu >= 0)
		ret = lkl_cpu_get_for(cpu);
	else
		ret = lkl_cpu_get_on(-1, (unsigned long)__builtin_return_address(0),
				     false);
	while (ret > 0 && !lkl_thread_enter_detached(p))
		ret = lkl_cpu_retry_parked(p);
	if (ret > 0)
		lkl_cpu_note_owner(lkl_cpu_this(), p);
	return ret;
}

void lkl_cpu_yield_detached(struct task_struct *p)
{
	struct lkl_cpu *cpu = lkl_cpu_this();
	int pinned_cpu;
	unsigned int hint;
	u16 key;

	if (cpu->count != 1 ||
	    (!READ_ONCE(cpu_sleepers) && !READ_ONCE(cpu->target_sleepers)))
		return;

	pinned_cpu = p->migration_disabled ? cpu->id : -1;
	hint = cpu->acct_hint;
	key = p->thread.acct_key;
	lkl_cpu_put_for_bind();
	if (lkl_cpu_resume_detached(p, pinned_cpu) < 0) {
		lkl_ops->thread_exit();
		unreachable();
	}
	if (hint)
		lkl_cpu_acct_hint(hint - 1);
	p->thread.acct_key = key;
}
#else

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

#endif









