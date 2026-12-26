/*
 * cpu.c: the CPU lease: get/try_get/put, owner change.
 * Part of cpu.c, #included by it in place (one translation unit);
 * not compiled on its own.
 */

#include "ident_gate.h"

#if defined(LKL_PF) && LKL_PF
enum pf_token_origin { PF_TOKEN_NEW, PF_TOKEN_RESUME, PF_TOKEN_TRY, PF_TOKEN_BOOT, PF_TOKEN_IDLE, PF_TOKEN_BATON };
enum pf_token_queue { PF_TOKEN_ANY = 1, PF_TOKEN_TARGET, PF_TOKEN_ADVISORY, PF_TOKEN_CTL, PF_TOKEN_CARRIER };
enum pf_token_release { PF_TOKEN_FINAL, PF_TOKEN_BLOCK, PF_TOKEN_SWITCH, PF_TOKEN_HOSTOP = 3, PF_TOKEN_STOP = 4 };

struct pf_token_span {
	u64 request, acquire;
	const struct lkl_sem *sem;
	u32 tid, btid;
	unsigned int origin, queue;
};

/* Owned by the same holder (or transition lock) as the token metadata. */
static struct pf_token_span pf_tokens[NR_CPUS];

/* In SMP the caller can be between guest contexts before acquiring a token.
 * Only the binding or an explicitly owned current is safe to attribute. */
static struct task_struct *pf_token_task(void)
{
#ifdef CONFIG_LKL_SMP
	struct task_struct *p = lkl_host_bound_task();

	if (!p) {
		struct thread_info *ti;

#ifdef CONFIG_LKL_HOST_FREEBSD_KERNEL
		/* First acquisition is traced before lkl_cpu_enter() establishes
		 * guest current. The native caller may have no record yet. */
		unsigned long self = lkl_ops->thread_self();
		struct lkl_td_rec *r = self ?
			READ_ONCE(*(struct lkl_td_rec **)(self + lkl_smp_ops.td_emuldata_off)) : NULL;

		ti = r ? READ_ONCE(r->ti) : NULL;
#else
		ti = current_thread_info();
#endif

		if (ti && lkl_cpu_self_host() >= 0)
			p = ti->task;
	}
	return p;
#else
	return lkl_cpu_held_by_self() ? current : NULL;
#endif
}

static void pf_token_tag_sem(struct lkl_sem *sem)
{
	if (sem && lkl_ops->pf_sem_bind)
		lkl_ops->pf_sem_bind(sem, NULL);
}

static void pf_token_begin(int nr, struct task_struct *task, u32 btid,
			   unsigned int origin, unsigned int queue,
			   const struct lkl_sem *sem, u64 request, u64 acquire)
{
	struct pf_token_span *s = &pf_tokens[nr];

	s->acquire = 0;
	if (task && lkl_pf_target_task(task)) {
		*s = (struct pf_token_span) {
			.request = request && request <= acquire ? request : acquire,
			.acquire = acquire, .sem = sem, .tid = task->pid,
			.btid = btid, .origin = origin, .queue = queue,
		};
	}
}

static void pf_token_acquired(int nr, unsigned int count, unsigned int origin,
			      unsigned int queue, const struct lkl_sem *sem,
			      u64 request_tsc, u64 acquire_tsc)
{
	u64 acquire;

	if (count != 1)
		return;
	if (!lkl_pf_active()) {
		pf_tokens[nr].acquire = 0;
		return;
	}
	acquire = lkl_pf_tsc_ns(acquire_tsc);
	if (!lkl_pf_on(acquire)) {
		pf_tokens[nr].acquire = 0;
		return;
	}
	pf_token_begin(nr, pf_token_task(), lkl_pf_btid(), origin, queue, sem,
		       lkl_pf_tsc_ns(request_tsc), acquire);
}

static void pf_token_end(int nr, unsigned int reason, u64 end)
{
	struct pf_token_span *s = &pf_tokens[nr];
	u64 waited, grant;

	if (!s->acquire)
		return;
	waited = min_t(u64, s->acquire - s->request, 0xfffffffeULL);
	/* Unqueued requests are granted at claim. Queued grants belong to the
	 * recipient's SEM_GRANT; a shared sem credit cannot identify a token. */
	grant = s->queue ? 0xffffffffULL : waited;
	if (end >= s->acquire)
		lkl_pf_rec(TOKEN_SPAN, s->tid, s->request, end,
			   (u64)s->btid << 32 | (u64)(waited == 0xfffffffeULL) << 28 |
			   reason << 24 | s->queue << 20 | s->origin << 16 | nr,
			   waited << 32 | grant,
			   (unsigned long)s->sem);
	s->acquire = 0;
}

static void pf_token_release(int nr, unsigned int reason)
{
	if (pf_tokens[nr].acquire)
		pf_token_end(nr, reason, lkl_pf_tsc_ns(lkl_cpu_acct_tsc()));
}

static void pf_token_handoff(int nr, struct task_struct *next, lkl_thread_t owner)
{
	u64 now;

	if (!pf_tokens[nr].acquire && !lkl_pf_active())
		return;
	now = lkl_pf_tsc_ns(lkl_cpu_acct_tsc());

	pf_token_end(nr, PF_TOKEN_SWITCH, now);
	if (lkl_pf_on(now))
		pf_token_begin(nr, next, lkl_pf_td_tid(owner), PF_TOKEN_BATON, 0,
			       NULL, now, now);
}

#define PF_TOKEN_STAMP(name) u64 name = lkl_cpu_acct_tsc()
#else
#define PF_TOKEN_STAMP(name)
#define pf_token_tag_sem(sem) do { } while (0)
#define pf_token_acquired(nr, count, origin, queue, sem, req, acq) do { } while (0)
#define pf_token_release(nr, reason) do { } while (0)
#endif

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
 * NO SPINNING. The lease is sleepable (see docs/KERNEL_LKL_PLAN.md section
 * 5). The host wait bucket provides the FIFO; the release decides whether
 * the wake reserves a token. Do not reintroduce lease spinning.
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
 * and an unlimited wait is exactly what it must not do. The waiter counts
 * itself and samples the event before probing the owner word. An ordered
 * owner clear either permits its probe or sees the count and notifies it.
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
enum lkl_cpu_wake {
	LKL_CPU_PROBE,
	LKL_CPU_HARD_WAKE,
	LKL_CPU_ADVISORY_WAKE,
};

#define LKL_CPU_ADVISORY_RETRIES 2U
#define LKL_CPU_ADVISORY_CADENCE 4U

static unsigned int lkl_cpu_any_sleepers(void)
{
	return READ_ONCE(cpu_sleepers) + READ_ONCE(cpu_advisory_sleepers);
}

static void lkl_cpu_commit_hold(struct lkl_cpu *cpu, lkl_thread_t self,
				bool woken)
{
	if (!cpu->count) {
		lkl_thread_set_outside(false);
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

	cpu->count++;
	LKL_CPU_TRACE(cpu, 1, self);
}

static void lkl_cpu_clear_slow_locked(struct lkl_cpu *cpu)
{
	unsigned long old;

	if (cpu_sleepers || cpu_advisory_sleepers || cpu->target_sleepers ||
	    cpu->handoffs || cpu->target_handoff ||
	    READ_ONCE(cpu_shutdown_gate) >= MAX_THREADS)
		return;
	old = READ_ONCE(cpu->owner_word);
	while ((old & LKL_OWNER_SLOW) &&
	       !try_cmpxchg(&cpu->owner_word, &old, old & ~LKL_OWNER_SLOW))
		;
}

static bool lkl_cpu_claim_locked(struct lkl_cpu *cpu, lkl_thread_t self)
{
	unsigned long old = READ_ONCE(cpu->owner_word);

	return !(old & ~LKL_OWNER_SLOW) &&
	       try_cmpxchg(&cpu->owner_word, &old, self | old);
}

static void lkl_cpu_mark_slow_locked(int requested)
{
	unsigned int nr;

	if (requested >= 0) {
		__atomic_fetch_or(&lkl_cpus[requested].owner_word, LKL_OWNER_SLOW,
				  __ATOMIC_SEQ_CST);
		return;
	}
	for (nr = 0; nr < lkl_ncpus(); nr++)
		__atomic_fetch_or(&lkl_cpus[nr].owner_word, LKL_OWNER_SLOW,
				  __ATOMIC_SEQ_CST);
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
	BUILD_BUG_ON(sizeof(cpu->owner_comm) != sizeof(task->comm));
	for (i = 0; i < sizeof(cpu->owner_comm); i += sizeof(u64))
		WRITE_ONCE(*(u64 *)&cpu->owner_comm[i],
			   get_unaligned((const u64 *)&task->comm[i]));
}

/* Kill switch of the redundant second lend (lkl_lend_once=0 on the guest command line, or /sys/module/kernel/parameters/lkl_lend_once): a get that made the real-time lend before its attempt and never
 * slept for the token holds it already, and nothing between the attempt and here can end it, so the second host-op call (a thread lookup and a priority test, ~100 cycles per syscall) is skipped.  After a
 * sleep the call stays: the lend may have been lost to the kernel meanwhile. */
static bool lkl_lend_once = true;
core_param(lkl_lend_once, lkl_lend_once, bool, 0644);

static void lkl_cpu_enter_lent(struct lkl_cpu *cpu, bool lent)
{
	/* Every first acquisition of the token (lkl_cpu_get / try_get / borrowed / the irq carrier's), whether the thread slept for it or took it free:
	 * the new holder runs at the real-time ceiling while it holds it (host op sleep_pri, site 6; the same self-lend the lease sleeps make, ended at the entry's
	 * LEAVE).  cpu.lock is not held here; the host op returns at once for a thread that is already lent or is not a guest endpoint. */
	if (lkl_ops->sleep_pri && !(lent && READ_ONCE(lkl_lend_once)))
		lkl_ops->sleep_pri(6);
	lkl_thread_token_enter(cpu->id);
	lkl_cpu_note_owner(cpu, current);
}

static void lkl_cpu_enter(struct lkl_cpu *cpu)
{
	lkl_cpu_enter_lent(cpu, false);
}

static void lkl_cpu_abort_reservation(struct lkl_cpu *cpu, lkl_thread_t self);

static bool lkl_cpu_deadline_expired(u64 deadline)
{
	return unlikely(deadline) && lkl_ops->time() >= deadline;
}

/* Reserve an untagged FREE slot. No owner-local state may be touched until
 * closure, online and rq validate. The reservation itself holds off the
 * teardown: either the shutdown's owner scan sees it, or this sees the
 * sentinel. With the primitives gone nobody can tag the slot any more, so
 * giving it back takes no lock.
 */
static bool lkl_cpu_try_fast_slot(int nr, lkl_thread_t self)
{
	struct lkl_cpu *cpu = &lkl_cpus[nr];

	if (READ_ONCE(cpu->owner_word) || !cpu_online(nr) ||
	    !READ_ONCE(cpu->idle_host) || lkl_sched_rq_busy(nr))
		return false;
	if (cmpxchg(&cpu->owner_word, 0UL, self) != 0)
		return false;
	if (unlikely(lkl_cpu_stopping() || !cpu_online(nr) || lkl_sched_rq_busy(nr))) {
		lkl_cpu_abort_reservation(cpu, self);
		return false;
	}
	return true;
}

/* Lock-free and read-only: is there a CPU slot a lease get would take at once (the first test of lkl_cpu_try_fast_slot: free, online, the idle carrier parked, nothing else runnable on its runqueue)?
 * The lease-free sched_yield (lkl_external_task_fast_yield) answers 0 only when the entry it replaces would run on such a CPU: a lone task's yield changes nothing. */
bool lkl_cpu_slot_free_quiet(void)
{
	int nr;

	for (nr = 0; nr < lkl_ncpus(); nr++) {
		struct lkl_cpu *cpu = &lkl_cpus[nr];

		if (!READ_ONCE(cpu->owner_word) && cpu_online(nr) && READ_ONCE(cpu->idle_host) &&
		    !lkl_sched_rq_busy(nr))
			return true;
	}
	return false;
}

static int lkl_cpu_try_fast(int requested, lkl_thread_t self, u64 deadline,
			    struct lkl_cpu **acquired)
{
	struct task_struct *bound;
	int nr = lkl_cpu_find(self), preferred;
	bool reentered = nr >= 0;

	if (reentered) {
		if (requested >= 0 && requested != nr)
			return 0;
	} else if (requested >= 0) {
		if (!lkl_cpu_try_fast_slot(requested, self))
			return 0;
		nr = requested;
	} else {
		bound = lkl_host_bound_task();
		preferred = bound ? task_cpu(bound) : -1;
		if (lkl_cpu_valid(preferred) && lkl_cpu_try_fast_slot(preferred, self)) {
			nr = preferred;
		} else {
			for (nr = 0; nr < lkl_ncpus(); nr++) {
				if (nr != preferred && lkl_cpu_try_fast_slot(nr, self))
					break;
			}
			if (nr == lkl_ncpus())
				return 0;
		}
	}
	if (unlikely(lkl_cpu_deadline_expired(deadline))) {
		if (!reentered)
			lkl_cpu_abort_reservation(&lkl_cpus[nr], self);
		return lkl_cpu_stopping() ? -2 : -EBUSY;
	}
	*acquired = &lkl_cpus[nr];
	lkl_cpu_commit_hold(*acquired, self, false);
	return 2;
}

/* The locked admission path's CAS is still needed: cpu_lock doesn't
 * exclude ordinary fast getters from claiming untagged FREE slots.
 */
static int lkl_cpu_get_locked(enum lkl_cpu_wake wake, int requested, bool nowait,
			      lkl_thread_t self, u64 deadline,
			      struct lkl_cpu **acquired)
{
	struct lkl_cpu *cpu = NULL;
	int nr = lkl_cpu_find(self);
	bool reentered = nr >= 0;
	bool woken = wake == LKL_CPU_HARD_WAKE;

	if (lkl_cpu_stopping())
		return -1;
	if (wake == LKL_CPU_ADVISORY_WAKE) {
		cpu_advisory_notified--;
		cpu_waiters_total--;
	}
	if (reentered) {
		if (requested >= 0 && requested != nr)
			return 0;
		cpu = &lkl_cpus[nr];
	} else if (requested >= 0) {
		cpu = &lkl_cpus[requested];
		if (!cpu_online(requested))
			return -1;
		if (cpu->handoffs || cpu->target_handoff != woken ||
		    (!woken && lkl_sched_rq_busy(requested)) ||
		    !lkl_cpu_claim_locked(cpu, self))
			return 0;
		if (woken) {
			cpu->target_handoff = false;
			cpu_waiters_total--;
		}
	} else {
		struct task_struct *bound = lkl_host_bound_task();
		int preferred = bound ? task_cpu(bound) : -1;
		int count = lkl_ncpus();

		/* Visit the bound preference first, then the whole configured set. */
		for (nr = -1; nr < count; nr++) {
			int id = nr < 0 ? preferred : nr;

			if (!lkl_cpu_valid(id) || (nr >= 0 && id == preferred))
				continue;
			cpu = &lkl_cpus[id];
			if (lkl_cpu_owner_tid(cpu) || cpu->target_handoff ||
			    !!cpu->handoffs != woken || !cpu_online(id) ||
			    (!woken && lkl_sched_rq_busy(id)))
				continue;
			if (lkl_cpu_claim_locked(cpu, self))
				break;
			if (nowait)
				return 0;
		}
		if (nr == count)
			return 0;
		if (woken) {
			cpu->handoffs--;
			cpu_waiters_total--;
		}
	}
	/* Only ordinary ctl retries have a deadline, never hard receivers. */
	if (unlikely(lkl_cpu_deadline_expired(deadline))) {
		lkl_ops->mutex_unlock(cpu_lock);
		if (!reentered)
			lkl_cpu_abort_reservation(cpu, self);
		return lkl_cpu_stopping() ? -2 : -EBUSY;
	}
	lkl_cpu_commit_hold(cpu, self, woken);
	lkl_cpu_clear_slow_locked(cpu);
	*acquired = cpu;
	return 1;
}

/*
 * 2 is a fast acquisition: neither cpu_lock nor a gate reference is held.
 * -2, -EAGAIN and -EBUSY don't hold cpu_lock. All results but 2 own the
 * requested gate references.
 */
static int __cpu_try_get_lock(int n, enum lkl_cpu_wake wake, int requested,
			      bool nowait, u64 deadline, struct lkl_cpu **acquired)
{
	struct lkl_mutex *lock;
	lkl_thread_t self = lkl_ops->thread_self();

	/* Without a deadline the attempt only takes or leaves the token. */
	if (wake == LKL_CPU_PROBE && !nowait && !deadline &&
	    !lkl_cpu_stopping() &&
	    lkl_cpu_try_fast(requested, self, 0, acquired) == 2)
		return 2;
	if (__sync_fetch_and_add(&cpu_shutdown_gate, n) >= MAX_THREADS)
		return -2;
	lock = READ_ONCE(cpu_lock);
	if (!lock)
		return -2;
	if (nowait) {
		if (!lkl_smp_ops.mutex_trylock(lock))
			return -EAGAIN;
	} else {
		if (wake == LKL_CPU_PROBE && deadline && !lkl_cpu_stopping()) {
			int ret;

			if (unlikely(lkl_cpu_deadline_expired(deadline)))
				return lkl_cpu_stopping() ? -2 : -EBUSY;
			ret = lkl_cpu_try_fast(requested, self, deadline, acquired);
			if (ret == 2)
				__sync_fetch_and_sub(&cpu_shutdown_gate, n);
			if (ret)
				return ret;
		}
		lkl_ops->mutex_lock(lock);
	}
	return lkl_cpu_get_locked(wake, requested, nowait, self, deadline, acquired);
}

static void __cpu_try_get_unlock(int lock_ret, int n)
{
	if (lock_ret == 2)
		return;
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
	PF_TOKEN_STAMP(pf_request);

	if (!lkl_cpu_valid(nr))
		return -EINVAL;
	if (__sync_fetch_and_add(&cpu_shutdown_gate, 1) >= MAX_THREADS)
		goto out;
	/* This CPU's targeted queue is allocated before running its Linux task. */
	sem = lkl_ops->sem_alloc(0);
	pf_token_tag_sem(sem);
	if (!sem) {
		ret = -ENOMEM;
		goto out;
	}
	cpu = &lkl_cpus[nr];
	lkl_ops->mutex_lock(cpu_lock);
	if (!lkl_cpu_stopping()) {
		ret = -EBUSY;
		if (!cpu->target_sem && lkl_cpu_find(self) < 0 &&
		    lkl_cpu_claim_locked(cpu, self)) {
			cpu->target_sem = sem;
			sem = NULL;
			lkl_cpu_commit_hold(cpu, self, false);
			lkl_cpu_clear_slow_locked(cpu);
			lkl_cpu_note_owner(cpu, current);
			ret = 0;
		}
	}
	lkl_ops->mutex_unlock(cpu_lock);
	if (!ret)
		pf_token_acquired(nr, cpu->count, PF_TOKEN_BOOT, 0, NULL,
				  pf_request, cpu->acct_start);
	if (sem)
		lkl_ops->sem_free(sem);
out:
	__sync_fetch_and_sub(&cpu_shutdown_gate, 1);
	return ret;
}

void lkl_cpu_switch_owner(lkl_thread_t owner, bool carrier)
{
	struct lkl_cpu *cpu = lkl_cpu_this();
	unsigned long old;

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
	if (!carrier && cpu->count == 1 &&
	    lkl_cpu_thread_equal(lkl_cpu_owner_tid(cpu), owner))
		return;
#endif
	lkl_ops->mutex_lock(cpu_lock);
	if (cpu->count > 1)
		LKL_CPU_PROTOCOL_BUG_LOCKED("bad count while changing owner\n");
#if defined(LKL_PF) && LKL_PF
	if (!lkl_cpu_thread_equal(lkl_cpu_owner_tid(cpu), owner))
		pf_token_handoff(cpu->id, lkl_sched_token_current(cpu->id), owner);
#endif
	LKL_CPU_TRACE(cpu, 2, lkl_cpu_owner_tid(cpu));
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
	old = READ_ONCE(cpu->owner_word);
	while (!try_cmpxchg(&cpu->owner_word, &old, owner | (old & LKL_OWNER_SLOW)))
		;
	lkl_cpu_clear_slow_locked(cpu);
	LKL_CPU_TRACE(cpu, 3, owner);
	lkl_ops->mutex_unlock(cpu_lock);
}

void lkl_cpu_change_owner(lkl_thread_t owner)
{
	lkl_cpu_switch_owner(owner, false);
}

static void lkl_cpu_acquire_cancel(void);

static __always_inline int lkl_cpu_get_on(int requested, unsigned long caller,
					 bool budgeted, bool resuming)
{
	struct lkl_cpu *cpu = NULL;
	int ret;
	bool blocked = false;
	u64 wait_start = 0;
	unsigned int advisory_losses = 0;
#if defined(LKL_PF) && LKL_PF
	unsigned int pf_queue = 0;
	unsigned int pf_origin = resuming ? PF_TOKEN_RESUME : PF_TOKEN_NEW;
	struct lkl_sem *pf_sem = NULL;
	PF_TOKEN_STAMP(pf_request);
#endif
#if defined(PS5_HOTPATH) && PS5_HOTPATH
	u64 started_ns = lkl_ops->time();
#endif

	if (lkl_ops->cpu_acquire)
		lkl_ops->cpu_acquire();
	/* Real-time BEFORE the attempt, not after it: a thread preempted between becoming the owner and a post-acquire lend would hold the token at its nice priority
	 * until it runs again (BL4: 250 ms holds at 746 behind 13 PSO threads).  A failed attempt ends the lend below (sleep_pri 7). */
	if (lkl_ops->sleep_pri)
		lkl_ops->sleep_pri(6);

	ret = __cpu_try_get_lock(1, LKL_CPU_PROBE, requested, false, 0, &cpu);

	if (budgeted && unlikely(ret == 0 && READ_ONCE(cpu_ctl_budget_ms))) {
		unsigned int budget = READ_ONCE(cpu_ctl_budget_ms)();

		if (budget) {
			u64 deadline = lkl_ops->time() + (u64)budget * 1000000ULL;
			bool gave_up = false;

			__cpu_try_get_unlock(ret, 1);	/* drop the lock and the gate count of the first probe */
#if defined(LKL_PF) && LKL_PF
			pf_queue = PF_TOKEN_CTL;
#endif
			__sync_fetch_and_add(&cpu_ctl_waiters, 1);
			for (;;) {
				unsigned int seen = READ_ONCE(cpu_ctl_seen)();
				u64 now;
				int w;

				ret = __cpu_try_get_lock(1, LKL_CPU_PROBE, requested,
							false, deadline, &cpu);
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
			if (gave_up) {
				if (lkl_ops->sleep_pri)
					lkl_ops->sleep_pri(7);
				return ret;	/* nothing held: the lock and the gate were given back before the wait */
			}
			goto got;
		}
	}
	while (ret == 0) {
		unsigned int waiters;
		struct lkl_sem *sem;
		enum lkl_cpu_wake wake = LKL_CPU_HARD_WAKE;

		/* A fast release ahead of the mark leaves FREE for this probe.
		 * A release behind it must serialize with our registration.
		 */
		lkl_cpu_mark_slow_locked(requested);
		ret = lkl_cpu_get_locked(LKL_CPU_PROBE, requested, false,
					 lkl_ops->thread_self(), 0, &cpu);
		if (ret) {
			if (ret < 0 && requested >= 0)
				lkl_cpu_clear_slow_locked(&lkl_cpus[requested]);
			break;
		}

		if (requested >= 0) {
			lkl_cpus[requested].target_sleepers++;
			sem = lkl_cpus[requested].target_sem;
		} else if (advisory_losses < LKL_CPU_ADVISORY_RETRIES) {
			cpu_advisory_sleepers++;
			sem = cpu_advisory_sem;
			wake = LKL_CPU_ADVISORY_WAKE;
		} else {
			cpu_sleepers++;
			sem = cpu_sem;
		}
#if defined(LKL_PF) && LKL_PF
		pf_queue = requested >= 0 ? PF_TOKEN_TARGET :
			wake == LKL_CPU_ADVISORY_WAKE ? PF_TOKEN_ADVISORY : PF_TOKEN_ANY;
		pf_sem = sem;
#endif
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
		ret = __cpu_try_get_lock(0, wake, requested, false, 0, &cpu);
		if (wake == LKL_CPU_ADVISORY_WAKE && ret == 0)
			advisory_losses++;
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
	if (ret > 0)
		pf_token_acquired(cpu->id, cpu->count, pf_origin, pf_queue, pf_sem,
				  pf_request, cpu->acct_start);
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
		lkl_cpu_enter_lent(cpu, !blocked);	/* made the lend before the attempt (sleep_pri 6 above) and never slept: nothing to re-assert */

	if (ret <= 0 && lkl_ops->sleep_pri)
		lkl_ops->sleep_pri(7);	/* not acquired: no lend without the token */
	return ret == 2 ? 1 : ret;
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

static __always_inline int lkl_cpu_get_for_origin(int nr, bool resuming,
						 unsigned long caller)
{
	int held = lkl_cpu_self();

	if (!lkl_cpu_valid(nr))
		return -EINVAL;
	if (held >= 0 && held != nr)
		return -EDEADLK;
	return lkl_cpu_get_on(nr, caller, false, resuming);
}

static int lkl_cpu_retry_parked(struct task_struct *p)
{
	int cpu = READ_ONCE(p->migration_disabled) ? task_cpu(p) :
		  cpumask_any_and(p->cpus_ptr, cpu_online_mask);

	/* TLS is still the idle carrier; no Linux continuation is dropped. */
	lkl_cpu_put_for_bind();
#if defined(LKL_PF) && LKL_PF
	return lkl_cpu_get_for_origin(cpu, true, (unsigned long)__builtin_return_address(0));
#else
	return lkl_cpu_get_for(cpu);
#endif
}

/* A thread from the line has the CPU: those who stepped aside for it are queued behind it. */
static void lkl_cpu_courtesy_wake(void)
{
	struct lkl_cpu *cpu = lkl_cpu_this();

	if (likely(!(READ_ONCE(cpu_courtesy) & BIT(cpu->id))))
		return;
	__atomic_fetch_and(&cpu_courtesy, ~BIT(cpu->id), __ATOMIC_RELAXED);
	wake_up_all(&cpu->courtesy_wait);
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
	ret = lkl_cpu_get_on(-1, caller, true, false);
	if (ret > 0 && task) {
		while (!control && READ_ONCE(task->thread.ext_user_parked)) {
			if (lkl_thread_enter_detached(task)) {
				lkl_cpu_note_owner(lkl_cpu_this(), task);
				lkl_cpu_courtesy_wake();
				return ret;
			}
			ret = lkl_cpu_retry_parked(task);
			if (ret < 0) {
				lkl_ops->thread_exit();
				unreachable();
			}
		}
		switch_to_host_task(task);
		lkl_cpu_courtesy_wake();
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
			      false, false);
}

int lkl_cpu_try_get_borrowed(void)
{
	struct lkl_cpu *cpu;
	int ret;

	PF_TOKEN_STAMP(pf_request);
	if (lkl_ops->sleep_pri)
		lkl_ops->sleep_pri(6);	/* before the attempt: see lkl_cpu_get_on */
	ret = __cpu_try_get_lock(1, LKL_CPU_PROBE, -1, true, 0, &cpu);
	if (ret > 0)
		pf_token_acquired(cpu->id, cpu->count, PF_TOKEN_TRY, 0, NULL,
				  pf_request, cpu->acct_start);

	__cpu_try_get_unlock(ret, 1);
	if (ret > 0 && cpu->count == 1)
		lkl_cpu_enter_lent(cpu, true);	/* sleep_pri 6 ran before the attempt */
	if (ret <= 0 && lkl_ops->sleep_pri)
		lkl_ops->sleep_pri(7);
	return ret == -EAGAIN ? 0 : ret;
}

int lkl_cpu_get_for(int nr)
{
	return lkl_cpu_get_for_origin(nr, false, (unsigned long)__builtin_return_address(0));
}

int lkl_cpu_try_get(void)
{
	struct lkl_cpu *cpu;
	int ret;
	struct task_struct *control = NULL;
	PF_TOKEN_STAMP(pf_request);

	if (!lkl_cpu_held_by_self() && !lkl_cpu_stopping()) {
		ret = lkl_host_control_lock(true,
			(unsigned long)__builtin_return_address(0), &control);
		if (ret)
			return 0;
	}

	if (lkl_ops->sleep_pri)
		lkl_ops->sleep_pri(6);	/* before the attempt: see lkl_cpu_get_on */
	ret = __cpu_try_get_lock(1, LKL_CPU_PROBE, -1, true, 0, &cpu);
	if (ret > 0)
		pf_token_acquired(cpu->id, cpu->count, PF_TOKEN_TRY, 0, NULL,
				  pf_request, cpu->acct_start);
	__cpu_try_get_unlock(ret, 1);
	if (ret > 0 && cpu->count == 1)
		lkl_cpu_enter_lent(cpu, true);	/* sleep_pri 6 ran before the attempt */
	else if (ret <= 0 && control)
		lkl_cpu_release_control();
	if (control && ret > 0)
		lkl_host_control_acct_enter();
	if (ret <= 0 && lkl_ops->sleep_pri)
		lkl_ops->sleep_pri(7);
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
	unsigned int any, advisory, target[NR_CPUS];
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
	cancelled->advisory = cpu_advisory_sleepers;
	cpu_advisory_sleepers = 0;
	/* Notifications already chosen still have a producer with a gate pin. */
	cpu_advisory_notified = 0;
	cpu_advisory_turn = 0;
	cpu_waiters_total = 0;
}

/* Never wake arbitrarily many host waiters under the transition lock. */
static void lkl_cpu_post_cancelled(const struct lkl_cpu_cancelled *cancelled)
{
	unsigned int nr, count;

	for (count = cancelled->any; count; count--)
		lkl_ops->sem_up(cpu_sem);
	for (count = cancelled->advisory; count; count--)
		lkl_ops->sem_up(cpu_advisory_sem);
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
	if (!(old & LKL_IDLE_CREDIT)) {
		lkl_ops->sem_up(sem);
	}
}

/* Event publication and owner clear are ordered against one another. A
 * producer can reserve a kick only while the carrier has armed its wait.
 */
static void lkl_cpu_maybe_wake_idle(struct lkl_cpu *cpu)
{
	struct task_struct *task;

	if (!cpu_online(cpu->id) || !READ_ONCE(cpu->events) ||
	    lkl_cpu_owner_tid(cpu) || READ_ONCE(cpu->handoffs) ||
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

/* An ordinary releaser must check the carrier before dismantling the
 * hold or pinning the lifetime gate: the panic path can enter DEAD.
 */
static void lkl_cpu_check_carrier(struct lkl_cpu *cpu)
{
	if (!lkl_cpu_stopping() && cpu_online(cpu->id) &&
	    (!READ_ONCE(cpu->idle_host) ||
	     lkl_sched_token_current(cpu->id) != READ_ONCE(cpu->idle_host) ||
	     !(READ_ONCE(cpu->carrier_wake) & LKL_IDLE_WAITING)))
		LKL_CPU_PROTOCOL_BUG("free token without idle carrier\n");
}

static bool lkl_cpu_release_work(struct lkl_cpu *cpu)
{
	if (lkl_cpu_stopping() || !cpu_online(cpu->id) ||
	    !lkl_sched_rq_busy(cpu->id))
		return false;
	__atomic_fetch_or(&cpu->events, LKL_CPU_EV_RESCHED, __ATOMIC_RELAXED);
	return true;
}

struct lkl_cpu_posts {
	struct lkl_sem *hard;
	bool advisory;
};

/* Choose wakeups before exposing FREE. Only a hard wake reserves the slot. */
static struct lkl_cpu_posts lkl_cpu_clear_owner_locked(struct lkl_cpu *cpu,
						      bool reservation)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(cpu);
	struct lkl_cpu_posts posts = {};
	unsigned long old;
	u64 stamp = 0;

	if (!lkl_cpu_release_work(cpu) && !lkl_cpu_stopping() &&
	    cpu_online(cpu->id)) {
		if (cpu->target_sleepers &&
		    (!cpu_sleepers || !cpu->last_grant_targeted)) {
			cpu->target_sleepers--;
			cpu->target_handoff = true;
			cpu->last_grant_targeted = true;
			posts.hard = cpu->target_sem;
		} else if (cpu_sleepers) {
			cpu_sleepers--;
			cpu->handoffs++;
			cpu->last_grant_targeted = false;
			posts.hard = cpu_sem;
		}
		if (cpu_advisory_sleepers &&
		    (!posts.hard || ++cpu_advisory_turn == LKL_CPU_ADVISORY_CADENCE)) {
			cpu_advisory_turn = 0;
			cpu_advisory_sleepers--;
			cpu_advisory_notified++;
			posts.advisory = true;
			lkl_sched_profile_event(LKL_SCHED_PROFILE_CPU_SEM_POST);
		}
	}
	if (reservation) {
		if (posts.hard)
			stamp = lkl_cpu_acct_tsc();
	} else if (cpu_sleepers || cpu->handoffs || posts.hard) {
		stamp = acct->hold_end_tsc;
	}
	if (posts.hard) {
		cpu->handoff_tsc = stamp;
		lkl_sched_profile_event(LKL_SCHED_PROFILE_CPU_SEM_POST);
	}
	if (!reservation || posts.hard)
		acct->idle_since = stamp;
	old = READ_ONCE(cpu->owner_word);
	while (!try_cmpxchg(&cpu->owner_word, &old, old & LKL_OWNER_SLOW))
		;
	lkl_cpu_clear_slow_locked(cpu);
	lkl_ops->mutex_unlock(cpu_lock);
	return posts;
}

/* Called after the owner-clear CAS, still holding the old holder's pin.
 * No writes to owner-local accounting or thread state are allowed here.
 */
static void lkl_cpu_wake_idle_mask(unsigned long targets);

static void lkl_cpu_release_notify(struct lkl_cpu *cpu, struct lkl_cpu_posts posts)
{
	void (*notify)(void);

	if (unlikely(READ_ONCE(cpu_shutdown_gate) >= MAX_THREADS &&
		     !smp_load_acquire(&cpu_shutdown_signalled))) {
		bool shutdown;

		lkl_ops->mutex_lock(cpu_lock);
		shutdown = lkl_cpu_finish_shutdown();
		lkl_ops->mutex_unlock(cpu_lock);
		if (shutdown)
			lkl_ops->sem_up(cpu_shutdown_sem);
	}
	if (unlikely(READ_ONCE(cpu_quiesced))) {
		notify = READ_ONCE(cpu_quiesce_notify);
		if (notify)
			notify();
	}
	if (unlikely(READ_ONCE(cpu_ctl_waiters))) {
		notify = READ_ONCE(cpu_ctl_notify);
		if (notify)
			notify();
	}
	if (posts.hard)
		lkl_ops->sem_up(posts.hard);
	if (posts.advisory)
		lkl_ops->sem_up(cpu_advisory_sem);
	if (!lkl_cpu_stopping()) {
		lkl_cpu_maybe_wake_idle(cpu);
		/*
		 * Wakes this CPU's Linux code deferred (lkl_cpu_kick with sender >= 0) are normally posted at a flush point, but the put-time flush is
		 * skipped with IRQs disabled / in an interrupt.  The token is gone now and no Linux lock of ours is held: post them here so a release can
		 * never strand a target CPU's idle carrier (tests/irq_kick_idle_model.py, mutant deferred_never_flushed).
		 */
		if (READ_ONCE(cpu->deferred_idle_wakes))
			lkl_cpu_wake_idle_mask(xchg(&cpu->deferred_idle_wakes, 0UL));
	}
}

static void lkl_cpu_clear_owner_pinned(struct lkl_cpu *cpu, lkl_thread_t self,
				       bool reservation)
{
	struct lkl_cpu_posts posts = {};

	if (!(READ_ONCE(cpu->owner_word) & LKL_OWNER_SLOW)) {
		lkl_cpu_release_work(cpu);
		if (!reservation)
			lkl_cpu_stats(cpu)->idle_since = 0;
		if (cmpxchg(&cpu->owner_word, self, 0UL) == self)
			goto notify;
	}
	lkl_ops->mutex_lock(cpu_lock);
	posts = lkl_cpu_clear_owner_locked(cpu, reservation);
notify:
	lkl_cpu_release_notify(cpu, posts);
}

/* Still the owner on entry: the count is up before the owner is cleared. */
static void lkl_cpu_clear_owner(struct lkl_cpu *cpu, lkl_thread_t self,
				bool reservation)
{
	__sync_fetch_and_add(&cpu->releasing, 1);
	lkl_cpu_clear_owner_pinned(cpu, self, reservation);
	__sync_fetch_and_sub(&cpu->releasing, 1);
}

static void lkl_cpu_abort_reservation(struct lkl_cpu *cpu, lkl_thread_t self)
{
	lkl_cpu_clear_owner(cpu, self, true);
}

/* Owners first: an owner raises `releasing` before it clears itself. */
static bool lkl_cpu_any_active(void)
{
	unsigned int nr;

	if (lkl_cpu_any_owned())
		return true;
	smp_rmb();
	for (nr = 0; nr < lkl_ncpus(); nr++)
		if (READ_ONCE(lkl_cpus[nr].releasing))
			return true;
	return false;
}

static void lkl_cpu_trace_release(struct lkl_cpu *cpu, lkl_thread_t self)
{
#if defined(PS5_HOTPATH) && PS5_HOTPATH
	lkl_cpu_stats(cpu)->profile.slots[cpu->profile_index].hold_ns +=
		lkl_ops->time() - cpu->hold_start_ns;
#endif
	LKL_CPU_TRACE(cpu, 2, self);
}

/* Idle, STOP and DEAD already own the transition lock. */
static void lkl_cpu_release_locked(struct lkl_cpu *cpu)
{
	struct lkl_cpu_posts posts;

	pf_token_release(cpu->id, PF_TOKEN_STOP);
	lkl_cpu_trace_release(cpu, lkl_cpu_owner_tid(cpu));
	__sync_fetch_and_add(&cpu_shutdown_gate, 1);
	posts = lkl_cpu_clear_owner_locked(cpu, false);
	lkl_cpu_release_notify(cpu, posts);
	__sync_fetch_and_sub(&cpu_shutdown_gate, 1);
}

static void lkl_cpu_release(struct lkl_cpu *cpu, struct task_struct *detached, bool keep_lend)
{
	lkl_thread_t self = lkl_cpu_owner_tid(cpu);

	lkl_cpu_trace_release(cpu, self);
	cpu->count = 0;
	/* The next holder may immediately set on_cpu=1 again. */
	if (detached)
		smp_store_release(&detached->on_cpu, 0);
	lkl_cpu_clear_owner(cpu, self, false);
	/* The token is released (every lkl_cpu_put, put_for_bind, put_blocked, hostop_release): the thread returns to the priority its own mapping gives it.  The host
	 * op ends the self-lend made at the acquisition or at a lease sleep (sleep_pri sites 1-3, 6); a thread that is not lent returns at once.
	 * Not around a host operation: that call still holds what it took (a socket, a kernel lock), so it finishes at the raised priority. */
	if (!keep_lend && lkl_ops->sleep_pri)
		lkl_ops->sleep_pri(7);
}

static void lkl_cpu_put_internal(bool release_control, unsigned int reason)
{
	lkl_thread_t self = lkl_ops->thread_self();
	int nr = lkl_cpu_find(self);
	struct lkl_cpu *cpu = nr < 0 ? NULL : &lkl_cpus[nr];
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
	if (unlikely(!cpu->count ||
	    !lkl_cpu_thread_equal(lkl_cpu_owner_tid(cpu), self)))
		LKL_CPU_PROTOCOL_BUG("%s: unbalanced put\n", __func__);

	/* Detached endpoints put directly; an attached task must jump out. */
	if (cpu->count == 1 && !lkl_cpu_stopping() &&
	    lkl_sched_token_current(cpu->id) != READ_ONCE(cpu->idle_host)) {
		struct thread_info *ti = current_thread_info();
		if (unlikely(lkl_sched_token_current(cpu->id) != ti->task))
			LKL_CPU_PROTOCOL_BUG("put of mismatched attached task\n");
		if (!test_ti_thread_flag(ti, TIF_HOST_THREAD))
			LKL_CPU_PROTOCOL_BUG("put of active kernel task\n");
		lkl_sched_profile_event(LKL_SCHED_PROFILE_FAIRNESS_PASS);
		if (in_interrupt())
			LKL_CPU_PROTOCOL_BUG("%s: in interrupt\n", __func__);
		lkl_thread_sched_jb();
		if (drop_control)
			lkl_cpu_release_control();
		return;
	}
	if (cpu->count > 1) {
		cpu->count--;
		LKL_CPU_TRACE(cpu, 4, lkl_cpu_owner_tid(cpu));
		return;
	}
	lkl_cpu_check_carrier(cpu);
	lkl_cpu_acct_hold_end(cpu);
	pf_token_release(cpu->id, reason);
	lkl_thread_token_leave(detached && !lkl_cpu_stopping());
	lkl_cpu_release(cpu, detached, reason == 3 /* hostop_release */);
	/* A detached task is on no runqueue: nothing can hand this thread a
	 * token before it asks for one. */
	if (detached)
		lkl_thread_set_outside(true);
	if (drop_control)
		lkl_cpu_release_control();
}

void lkl_cpu_put(void)
{
	lkl_cpu_put_internal(true, 0);
}

void lkl_cpu_put_for_bind(void)
{
	lkl_cpu_put_internal(false, 0);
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

	lkl_cpu_check_carrier(cpu);
	lkl_cpu_acct_hold_end(cpu);
	pf_token_release(cpu->id, PF_TOKEN_BLOCK);
	lkl_cpu_flush_idle_wakes(cpu->id);
	lkl_irq_enable_for_release(cpu->id);
	lkl_thread_set_current(NULL);

	lkl_cpu_release(cpu, NULL, false);
	/* A direct sleeper's wake only posts its semaphore: it is parked, not
	 * queued, and takes a token itself. */
	lkl_thread_set_outside(true);
}

int lkl_cpu_resume_detached(struct task_struct *p, int pinned_cpu)
{
	int cpu = pinned_cpu;
	int ret;

	if (cpu < 0 && !cpumask_test_cpu(task_cpu(p), p->cpus_ptr))
		cpu = cpumask_any_and(p->cpus_ptr, cpu_online_mask);
	if (cpu >= 0) {
#if defined(LKL_PF) && LKL_PF
		ret = lkl_cpu_get_for_origin(cpu, true, (unsigned long)__builtin_return_address(0));
#else
		ret = lkl_cpu_get_for(cpu);
#endif
	} else {
		ret = lkl_cpu_get_on(-1, (unsigned long)__builtin_return_address(0),
				     false, true);
	}
	while (ret > 0 && !lkl_thread_enter_detached(p))
		ret = lkl_cpu_retry_parked(p);
	if (ret > 0)
		lkl_cpu_note_owner(lkl_cpu_this(), p);
	return ret;
}

bool lkl_cpu_hostop_release(struct lkl_hostop_park *state)
{
	struct lkl_cpu *cpu = lkl_cpu_this();
	struct task_struct *p = current;

	/* A waitqueue can mark current TASK_INTERRUPTIBLE before its readiness
	 * probe. Keep the token until that probe completes: publishing on_cpu=0
	 * for a not-yet-scheduled sleeper lets an IRQ wake race its direct block.
	 */
	if (!cpu || !READ_ONCE(p->thread.ext_user_parked) ||
	    lkl_thread_detached_task(cpu->id) != p ||
	    !task_is_running(p) || !lkl_cpu_can_block() ||
	    irqs_disabled() || in_interrupt())
		return false;
	state->task = p;
	state->pinned_cpu = p->migration_disabled ? cpu->id : -1;
	state->acct_hint = cpu->acct_hint;
	state->acct_key = p->thread.acct_key;
	lkl_cpu_put_internal(false, 3);
	return true;
}

void lkl_cpu_hostop_reacquire(struct lkl_hostop_park *state)
{
	if (lkl_cpu_resume_detached(state->task, state->pinned_cpu) < 0) {
		lkl_ops->thread_exit();
		unreachable();
	}
	if (state->acct_hint)
		lkl_cpu_acct_hint(state->acct_hint - 1);
	state->task->thread.acct_key = state->acct_key;
}

void lkl_cpu_yield_detached(struct task_struct *p)
{
	struct lkl_cpu *cpu = lkl_cpu_this();
	struct lkl_hostop_park state;

	if (p != current || cpu->count != 1 ||
	    (!lkl_cpu_any_sleepers() && !READ_ONCE(cpu->target_sleepers)))
		return;
	if (unlikely(!lkl_cpu_hostop_release(&state)))
		return;
	if (lkl_ops->sleep_pri)
		lkl_ops->sleep_pri(7);		/* a yield: not a host operation that must finish first */
	lkl_cpu_hostop_reacquire(&state);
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
#if defined(LKL_PF) && LKL_PF
	if (cpu.count == 0)
		lkl_cpu_pf_task_snapshot();
#endif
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
#if defined(LKL_PF) && LKL_PF
	if (!lkl_ops->thread_equal(cpu.owner, owner))
		pf_token_handoff(0, current, owner);
#endif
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
#if defined(LKL_PF) && LKL_PF
	/* The new owner has not yet reached a poll; do not attribute the old
	 * holder's cached task to it. */
	WRITE_ONCE(cpu.pf_owner_pid, 0);
	WRITE_ONCE(cpu.pf_owner_state, 0);
	WRITE_ONCE(cpu.pf_owner_key, 0);
	WRITE_ONCE(cpu.pf_owner_comm[0], 0);
#endif
	LKL_CPU_TRACE(3, owner);
	lkl_ops->mutex_unlock(cpu.lock);
}



int lkl_cpu_get(void)
{
	int ret;
	bool blocked = false;
	u64 wait_start = 0;
#if defined(LKL_PF) && LKL_PF
	unsigned int pf_queue = 0;
	struct lkl_sem *pf_sem = NULL;
	PF_TOKEN_STAMP(pf_request);
#endif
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
#if defined(LKL_PF) && LKL_PF
			pf_queue = PF_TOKEN_CTL;
#endif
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
#if defined(LKL_PF) && LKL_PF
		pf_queue = PF_TOKEN_ANY;
		pf_sem = cpu.sem;
#endif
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
	if (ret > 0)
		pf_token_acquired(0, cpu.count, PF_TOKEN_NEW, pf_queue, pf_sem,
				  pf_request, lkl_cpu_acct_acquired_tsc());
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
	PF_TOKEN_STAMP(pf_request);

	ret = __cpu_try_get_lock(1, false);
	if (ret > 0)
		pf_token_acquired(0, cpu.count, PF_TOKEN_TRY, 0, NULL,
				  pf_request, lkl_cpu_acct_acquired_tsc());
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
	pf_token_release(0, PF_TOKEN_FINAL);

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









