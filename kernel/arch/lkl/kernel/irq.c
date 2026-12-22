#include <linux/kernel.h>
#include <linux/cache.h>
#include <linux/init.h>
#include <linux/irq.h>
#include <linux/hardirq.h>
#include <asm/irq_regs.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/tick.h>
#include <linux/interrupt.h>
#include <asm/irqflags.h>
#include <asm/host_ops.h>
#include <asm/cpu.h>
#include <linux/cpu.h>
#include <linux/smp.h>
#ifdef CONFIG_LKL_SMP
#include <linux/irq_work.h>
#include <asm/spinlock.h>
#include <asm/irq_claim.h>
#endif

/*
 * To avoid much overhead we use an indirect approach: the irqs are marked using
 * a bitmap (array of longs) and a summary of the modified bits is kept in a
 * separate "index" long - one bit for each word in the bitmap. Thus we can
 * support 4096 irqs on 64-bit platforms and 1024 irqs on 32-bit platforms.
 *
 * The producer sets a bit in both the bitmap and the index; the token holder
 * consumes the index first, then the indicated words.
 */
/* Core profiling may update a token-local slot only while this thread owns it. */
int lkl_mm_counter_cpu(void)
{
#ifdef CONFIG_LKL_SMP
	return lkl_cpu_self_host();
#else
	return lkl_cpu_held_by_self() ? 0 : -1;
#endif
}
EXPORT_SYMBOL(lkl_mm_counter_cpu);

#ifdef CONFIG_LKL_SMP
struct lkl_irq_cpu {
	unsigned long status[NR_IRQS / IRQ_STATUS_BITS];
	unsigned long index;
	bool enabled;
	bool draining;
	u64 relax_return_tsc, relax_start_tsc;
	unsigned int relax_since_sleep, sleep_us;
	/* Published around a host yield/sleep while retaining this CPU's token. */
	bool host_napping;
} ____cacheline_aligned_in_smp;

static struct lkl_irq_cpu irq_cpus[NR_CPUS];

bool lkl_vcpu_is_preempted(int cpu)
{
	/* A free token or a sleeping carrier cannot advance a lock owner. */
	if ((unsigned int)cpu >= lkl_ncpus())
		return true;
	return !lkl_cpu_owner(cpu) || READ_ONCE(irq_cpus[cpu].host_napping);
}
#if defined(LKL_MM_DIAG) && LKL_MM_DIAG
#define LKL_NAP_SITE_SLOTS 128
struct lkl_nap_site {
	unsigned long caller;
	const void *lock;
	u64 naps, unsafe, cycles, max_cycles;
	u64 held_naps, held_unsafe, held_cycles;
};
static struct {
	struct lkl_nap_site slots[LKL_NAP_SITE_SLOTS];
	struct lkl_nap_site overflow;
} ____cacheline_aligned_in_smp lkl_nap_sites[NR_CPUS];
static struct lkl_nap_site lkl_nap_unowned;

static void lkl_nap_site_record(unsigned int cpu, unsigned long caller,
				const void *lock, u64 cycles, unsigned int depth)
{
	struct lkl_nap_site *site = NULL;
	unsigned int i, index = ((caller >> 4) ^ ((unsigned long)lock >> 4)) &
				(LKL_NAP_SITE_SLOTS - 1);

	if (unlikely(!lkl_cpu_held_by_self())) {
		u64 old;

		if (cycles == ~0ULL) {
			__atomic_fetch_add(&lkl_nap_unowned.unsafe, 1, __ATOMIC_RELAXED);
			if (depth)
				__atomic_fetch_add(&lkl_nap_unowned.held_unsafe, 1,
						   __ATOMIC_RELAXED);
			return;
		}
		__atomic_fetch_add(&lkl_nap_unowned.naps, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&lkl_nap_unowned.cycles, cycles, __ATOMIC_RELAXED);
		if (depth) {
			__atomic_fetch_add(&lkl_nap_unowned.held_naps, 1,
					   __ATOMIC_RELAXED);
			__atomic_fetch_add(&lkl_nap_unowned.held_cycles, cycles,
					   __ATOMIC_RELAXED);
		}
		old = __atomic_load_n(&lkl_nap_unowned.max_cycles, __ATOMIC_RELAXED);
		while (cycles > old &&
		       !__atomic_compare_exchange_n(&lkl_nap_unowned.max_cycles,
						    &old, cycles, false,
						    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
			;
		return;
	}
	for (i = 0; i < LKL_NAP_SITE_SLOTS; i++) {
		struct lkl_nap_site *candidate =
			&lkl_nap_sites[cpu].slots[(index + i) & (LKL_NAP_SITE_SLOTS - 1)];

		if (!candidate->caller ||
		    (candidate->caller == caller && candidate->lock == lock)) {
			site = candidate;
			break;
		}
	}
	if (!site)
		site = &lkl_nap_sites[cpu].overflow;
	if (site != &lkl_nap_sites[cpu].overflow) {
		site->caller = caller;
		site->lock = lock;
	}
	if (cycles == ~0ULL) {
		site->unsafe++;
		if (depth)
			site->held_unsafe++;
		return;
	}
	site->naps++;
	site->cycles += cycles;
	site->max_cycles = max(site->max_cycles, cycles);
	if (depth) {
		site->held_naps++;
		site->held_cycles += cycles;
	}
}

void lkl_cpu_relax_nap_sites(struct seq_file *m)
{
	unsigned int cpu, i;

	for (cpu = 0; cpu < nr_cpu_ids; cpu++)
		for (i = 0; i <= LKL_NAP_SITE_SLOTS; i++) {
			const struct lkl_nap_site *site = i == LKL_NAP_SITE_SLOTS ?
				&lkl_nap_sites[cpu].overflow : &lkl_nap_sites[cpu].slots[i];

			if (!READ_ONCE(site->naps) && !READ_ONCE(site->unsafe))
				continue;
			seq_printf(m, "nap_site cpu=%u caller=%pS pc=%px lock=%px naps=%llu unsafe=%llu cycles=%llu max_cycles=%llu held_naps=%llu held_unsafe=%llu held_cycles=%llu\n",
				   cpu, (void *)site->caller, (void *)site->caller,
				   site->lock, READ_ONCE(site->naps), READ_ONCE(site->unsafe),
				   READ_ONCE(site->cycles), READ_ONCE(site->max_cycles),
				   READ_ONCE(site->held_naps), READ_ONCE(site->held_unsafe),
				   READ_ONCE(site->held_cycles));
		}
	if (READ_ONCE(lkl_nap_unowned.naps) || READ_ONCE(lkl_nap_unowned.unsafe))
		seq_printf(m, "nap_site cpu=unowned naps=%llu unsafe=%llu cycles=%llu max_cycles=%llu held_naps=%llu held_unsafe=%llu held_cycles=%llu\n",
			   READ_ONCE(lkl_nap_unowned.naps),
			   READ_ONCE(lkl_nap_unowned.unsafe),
			   READ_ONCE(lkl_nap_unowned.cycles),
			   READ_ONCE(lkl_nap_unowned.max_cycles),
			   READ_ONCE(lkl_nap_unowned.held_naps),
			   READ_ONCE(lkl_nap_unowned.held_unsafe),
			   READ_ONCE(lkl_nap_unowned.held_cycles));
}
#endif


static inline struct lkl_irq_cpu *this_irq_cpu(void)
{
	return &irq_cpus[raw_smp_processor_id()];
}

void lkl_irq_enable_for_release(int cpu)
{
	/* The next token holder runs pending IRQs, not the sleeping task. */
	WRITE_ONCE(irq_cpus[cpu].enabled, ARCH_IRQ_ENABLED);
}
#line 45

static void irq_mark_pending(struct lkl_irq_cpu *state, int irq)
{
	int index = irq / IRQ_STATUS_BITS;
	int bit = irq % IRQ_STATUS_BITS;

	__sync_fetch_and_or(&state->status[index], BIT(bit));
	__sync_fetch_and_or(&state->index, BIT(index));
}

/* Host producer: publish the bitmap before announcing its event. */
void lkl_irq_queue(int cpu, int irq)
{
	irq_mark_pending(&irq_cpus[cpu], irq);
	lkl_cpu_kick(cpu, LKL_CPU_EV_IRQ);
}
#else
#line 62
static unsigned long irq_status[NR_IRQS/IRQ_STATUS_BITS];
static unsigned long irq_index_status;

static inline unsigned long test_and_clear_irq_index_status(void)
{
	return __sync_fetch_and_and(&irq_index_status, 0);
}

static inline unsigned long test_and_clear_irq_status(int index)
{
	return __sync_fetch_and_and(&irq_status[index], 0);
}

void set_irq_pending(int irq)
{
	int index = irq / IRQ_STATUS_BITS;
	int bit = irq % IRQ_STATUS_BITS;

	__sync_fetch_and_or(&irq_status[index], BIT(bit));
	__sync_fetch_and_or(&irq_index_status, BIT(index));
}
#endif

static struct irq_info {
	const char *user;
} irqs[NR_IRQS];

#ifdef CONFIG_LKL_SMP
/* Read by native IRQ producers without entering Linux. Zero means the
 * default affinity of all online vCPUs. */
static unsigned long irq_target_masks[NR_IRQS];
static struct irq_chip lkl_irq_chip;

unsigned long lkl_irq_target_mask(int irq)
{
	unsigned long online = READ_ONCE(*cpumask_bits(cpu_online_mask));
	unsigned long mask = READ_ONCE(irq_target_masks[irq]) & online;

	return mask ? mask : online;
}

static int lkl_irq_set_affinity(struct irq_data *data,
				const struct cpumask *mask, bool force)
{
	unsigned long targets = *cpumask_bits(mask) &
		READ_ONCE(*cpumask_bits(cpu_online_mask));

	(void)force;
	if (!targets)
		return -EINVAL;
	WRITE_ONCE(irq_target_masks[data->irq], targets);
	return IRQ_SET_MASK_OK;
}
#endif

#ifdef CONFIG_LKL_SMP
static arch_spinlock_t irq_slots_lock = __ARCH_SPIN_LOCK_UNLOCKED;

static void lock_irq_slots(void)
{
	/* Host callers may have no Linux task. Do not poll IRQs in this lock. */
	while (!arch_spin_trylock(&irq_slots_lock))
		asm volatile("pause" ::: "memory");
}

static void unlock_irq_slots(void)
{
	arch_spin_unlock(&irq_slots_lock);
}
#else
static inline void lock_irq_slots(void) { }
static inline void unlock_irq_slots(void) { }
#endif

#ifndef CONFIG_LKL_SMP
static bool irqs_enabled;
#endif

static struct pt_regs dummy;

static void run_irq(int irq)
{
	unsigned long flags;
#ifdef CONFIG_LKL_SMP
	struct pt_regs *old_regs;
#else
	struct pt_regs *old_regs = set_irq_regs((struct pt_regs *)&dummy);
#endif

	/* interrupt handlers need to run with interrupts disabled */
	u64 t0, t1, t2;

	local_irq_save(flags);
#ifdef CONFIG_LKL_SMP
	old_regs = set_irq_regs(&dummy);
#endif
	irq_enter();
	t0 = lkl_cpu_acct_tsc();
	generic_handle_irq(irq);
	t1 = lkl_cpu_acct_tsc();
	irq_exit();
	t2 = lkl_cpu_acct_tsc();
	lkl_cpu_acct_irq_add(irq, t1 - t0);
	lkl_cpu_acct_irq_exit_add(t2 - t1);
	set_irq_regs(old_regs);
	local_irq_restore(flags);
}

/**
 * This function can be called from arbitrary host threads, so do not
 * issue any Linux calls (e.g. prink) if lkl_cpu_get() was not issued
 * before.
 */
int lkl_trigger_irq(int irq)
{
	int ret;

#ifdef CONFIG_LKL_SMP
	if (irq <= 0 || irq >= NR_IRQS)
#else
	if (!irq || irq > NR_IRQS)
#endif
		return -EINVAL;

	ret = lkl_cpu_try_run_irq(irq);
	if (ret <= 0)
		return ret;

	/*
	 * Since this can be called from Linux context (e.g. lkl_trigger_irq ->
	 * IRQ -> softirq -> lkl_trigger_irq) make sure we are actually allowed
	 * to run irqs at this point
	 */
#ifdef CONFIG_LKL_SMP
	if (!this_irq_cpu()->enabled) {
		lkl_irq_queue(lkl_cpu_self(), irq);
#else
	if (!irqs_enabled) {
		set_irq_pending(irq);
#endif
		lkl_cpu_put();
		return 0;
	}

	run_irq(irq);

	lkl_cpu_put();

	return 0;
}

#ifdef CONFIG_LKL_SMP
static void drain_device_irqs(struct lkl_irq_cpu *state, unsigned long index)
{
	while (index) {
		unsigned int i = __ffs(index);
		unsigned long word = __sync_fetch_and_and(&state->status[i], 0);

		index &= index - 1;
		while (word) {
			run_irq(i * IRQ_STATUS_BITS + __ffs(word));
			word &= word - 1;
		}
	}
}

static void resteer_one(int irq, void *arg)
{
	/* Same delivery as a host-raised IRQ: a free token in the affinity mask
	 * runs it, else it is queued again. */
	if (lkl_trigger_irq(irq) < 0)
		/* Core quiesced or dead: nobody can run it; leave it queued where it was. */
		irq_mark_pending(arg, irq);
}

/*
 * Re-deliver the device IRQs queued to @cpu. For a host thread (the lease
 * sampler) when the CPU's holder has not polled for too long: a descheduled
 * or asleep holder would otherwise keep them for as long as it stays off the
 * CPU (one wedged token held 891 s with IRQs pending). CPU events (timer,
 * resched, call IPIs) stay with their CPU.
 */
unsigned int lkl_irq_resteer_cpu(int cpu)
{
	struct lkl_irq_cpu *state;

	if ((unsigned int)cpu >= lkl_ncpus())
		return 0;
	state = &irq_cpus[cpu];
	return lkl_irq_claim_pending(state->status, READ_ONCE(state->index),
				     resteer_one, state);
}

static void run_cpu_events(int cpu, unsigned long events)
{
	struct pt_regs *old_regs = set_irq_regs(&dummy);

	irq_enter();
	if (events & LKL_CPU_EV_RESCHED)
		scheduler_ipi();
	/* This kernel implements both call IPIs with the same CSD queue. */
	if (events & LKL_CPU_EV_CALL)
		generic_smp_call_function_interrupt();
	else if (events & LKL_CPU_EV_CALL_SINGLE)
		generic_smp_call_function_single_interrupt();
	if (events & LKL_CPU_EV_IRQ_WORK)
		irq_work_run();
	if (events & LKL_CPU_EV_TIMER)
		lkl_clockevent_run(cpu);
	irq_exit();
	set_irq_regs(old_regs);
}

/*
 * Synchronous cross-CPU calls can wait with IRQs enabled. Service a local
 * notification while spinning, but don't enter Linux for a host-only caller.
 */
void lkl_cpu_relax_irq(void)
{
	struct thread_info *ti;
	struct lkl_irq_cpu *state;
	unsigned int cpu, duration = 0, depth;
	bool slept = false;
	bool held;
	u64 entry, cycles;

	if (unlikely(!lkl_smp_ops.version))
		return;
	ti = current_thread_info();
	if (!ti)
		return;
	cpu = READ_ONCE(ti->cpu);
	if (unlikely(cpu >= nr_cpu_ids))
		return;
	state = &irq_cpus[cpu];
	depth = READ_ONCE(ti->spinlock_depth);
	entry = __builtin_ia32_rdtsc();
	/* Measure the gap from the previous return: IRQ work below is not a gap. */
	if (!state->relax_return_tsc ||
	    entry - state->relax_return_tsc > 31980) {
		state->relax_start_tsc = entry;
		state->sleep_us = 0;
	}
	++state->relax_since_sleep;
	/*
	 * A sleeping waiter holding another lock stalls all its own waiters.
	 * Still relinquish the physical core periodically: PS5 FIFO threads
	 * cannot spin forever when the holder is runnable on that same core.
	 */
	if (depth) {
		if (state->relax_since_sleep >= 4096 ||
		    entry - state->relax_start_tsc >= 319800)
			duration = 5;
	} else if (state->relax_since_sleep >= 4096) {
		duration = 50;
	} else if (entry - state->relax_start_tsc >= 31980) {
		duration = state->sleep_us ? min(state->sleep_us * 2, 1000U) : 50;
	}
	if (duration) {
		held = lkl_cpu_self() == cpu;
		if (held)
			WRITE_ONCE(state->host_napping, true);
		cycles = lkl_smp_ops.thread_yield(duration);
		if (held)
			WRITE_ONCE(state->host_napping, false);
#if defined(LKL_MM_DIAG) && LKL_MM_DIAG
		lkl_nap_site_record(cpu,
				    ti->contended_lock_ip ? ti->contended_lock_ip :
				    (unsigned long)__builtin_return_address(0),
				    ti->contended_lock, cycles, depth);
#endif
		if (cycles != ~0ULL) {
			state->relax_since_sleep = 0;
			state->sleep_us = depth ? 0 : duration;
			slept = true;
		}
	}
	if (!READ_ONCE(state->enabled) || READ_ONCE(state->draining) ||
	    in_interrupt())
		goto done;
	/* IRQ restore handles wakes deferred while nested in spinlocks. */
	if (preempt_count() <= PREEMPT_DISABLE_OFFSET)
		lkl_cpu_flush_idle_wakes(cpu);
	if (lkl_cpu_events_pending(cpu))
		lkl_cpu_poll_irqs();
done:
	state->relax_return_tsc = __builtin_ia32_rdtsc();
	/* A sleep bounds the preceding spin burst. Give the same waiter a new
	 * bounded spin burst before another graded sleep; keep its sleep grade
	 * until the gap between calls actually ends the wait episode. */
	if (slept)
		state->relax_start_tsc = state->relax_return_tsc;
}

void run_irqs(void)
{
	int cpu = raw_smp_processor_id();
	struct lkl_irq_cpu *state = &irq_cpus[cpu];

	unsigned long events, flags;

	/* IRQ exits and softirqs may restore IRQs while a batch is in flight. */
	if (state->draining)
		return;
	events = lkl_cpu_events_take(cpu);
	if (!events)
		return;

	state->draining = true;
	local_irq_save(flags);
	do {
		if (events & LKL_CPU_EV_STOP)
			lkl_smp_stop_this_cpu();
		if (events & ~LKL_CPU_EV_IRQ)
			run_cpu_events(cpu, events);
		if (events & LKL_CPU_EV_IRQ)
			drain_device_irqs(state, __sync_fetch_and_and(&state->index, 0));
	} while ((events = lkl_cpu_events_take(cpu)));
	local_irq_restore(flags);
	state->draining = false;
}
#else
static inline void for_each_bit(unsigned long word, void (*f)(int, int), int j)
{
	int i = 0;

	while (word) {
		if (word & 1)
			f(i, j);
		word >>= 1;
		i++;
	}
}

static inline void deliver_irq(int bit, int index)
{
	run_irq(index * IRQ_STATUS_BITS + bit);
}

static inline void check_irq_status(int i, int unused)
{
	for_each_bit(test_and_clear_irq_status(i), deliver_irq, i);
}

void run_irqs(void)
{
	unsigned long pending;

	while ((pending = test_and_clear_irq_index_status()))
		for_each_bit(pending, check_irq_status, 0);
}
#endif

int show_interrupts(struct seq_file *p, void *v)
{
	return 0;
}

int lkl_get_free_irq(const char *user)
{
	int i;
	int ret = -EBUSY;

	lock_irq_slots();
	for (i = 1; i < NR_IRQS; i++) {
		if (!irqs[i].user) {
			irqs[i].user = user;
#ifndef CONFIG_LKL_SMP
			if (lkl_is_running())
				irq_set_chip_and_handler(i, &dummy_irq_chip,
							 handle_simple_irq);
#endif
			ret = i;
			break;
		}
	}
	unlock_irq_slots();
#ifdef CONFIG_LKL_SMP
	if (ret >= 0 && lkl_is_running())
		irq_set_chip_and_handler(ret, &lkl_irq_chip, handle_edge_irq);
#endif

	return ret;
}

int lkl_get_free_irq_block(const char *user, int nr_irqs)
{
	int i, j;
	int ret = -EBUSY;

	if (nr_irqs <= 0 || nr_irqs >= NR_IRQS)
		return -EINVAL;

	lock_irq_slots();
	for (i = 1; i + nr_irqs <= NR_IRQS; i++) {
		for (j = 0; j < nr_irqs; j++)
			if (irqs[i + j].user)
				break;
		if (j != nr_irqs)
			continue;

		for (j = 0; j < nr_irqs; j++) {
			irqs[i + j].user = user;
#ifndef CONFIG_LKL_SMP
			if (lkl_is_running())
				irq_set_chip_and_handler(i + j, &dummy_irq_chip,
							 handle_simple_irq);
#endif
		}

		ret = i;
		break;
	}

	unlock_irq_slots();
#ifdef CONFIG_LKL_SMP
	if (ret >= 0 && lkl_is_running())
		for (j = 0; j < nr_irqs; j++)
			irq_set_chip_and_handler(ret + j, &lkl_irq_chip,
						 handle_edge_irq);
#endif
	return ret;
}

void lkl_put_irq(int i, const char *user)
{
	const char *owner;

	lock_irq_slots();
	owner = irqs[i].user;
	if (!owner || strcmp(owner, user) != 0) {
		unlock_irq_slots();
		WARN("%s tried to release %s's irq %d", user, owner, i);
		return;
	}

	irqs[i].user = NULL;
#ifdef CONFIG_LKL_SMP
	WRITE_ONCE(irq_target_masks[i], 0);
#endif
	unlock_irq_slots();
}

void lkl_put_irq_block(int irq, int nr_irqs, const char *user)
{
	int i;

	for (i = 0; i < nr_irqs; i++)
		lkl_put_irq(irq + i, user);
}

unsigned long arch_local_save_flags(void)
{
#ifdef CONFIG_LKL_SMP
	return this_irq_cpu()->enabled;
#else
	return irqs_enabled;
#endif
}

#ifdef LKL_IRQ_AUDIT
/*
 * Diagnostic (KCFLAGS=-DLKL_IRQ_AUDIT=1, default off): last 64 IRQ flag
 * transitions, including whether the caller held the token.
 */
static struct lkl_irq_audit_entry {
	unsigned long caller, from_to;
	int pid, count;
} lkl_irq_audit_ring[64];
static unsigned int lkl_irq_audit_next;

void lkl_irq_audit_dump(void (*emit)(const char *fmt, ...))
{
	unsigned int n = READ_ONCE(lkl_irq_audit_next), i;

	for (i = 0; i < 64; i++) {
		struct lkl_irq_audit_entry *e = &lkl_irq_audit_ring[(n + i) % 64];

		if (e->caller)
			emit("lkl: irq_audit %02u pid %d %lu->%lu owner %d from %pS\n", i, e->pid, e->from_to >> 8,
			     e->from_to & 0xff, e->count, (void *)e->caller);
	}
}
#endif

/*
 * Native test builds check token ownership at the bottom of IRQ save/restore
 * (also used by UP atomic primitives). Record violations without printing.
 */
/*
 * lkl_irq_slow: ONE word read by every arch_local_irq_restore() (and the other DEAD check points, asm/cpu.h): zero on the fast path.
 *   LKL_IRQ_SLOW_LEASE_CHECK  the lease-owner check above (test blobs)
 *   LKL_IRQ_SLOW_DEAD         the core is DEAD (lkl_cpu_dead_mark(), called from core/host/host_dead.c).  A lease holder that never sleeps
 *                             and never calls a host op (a livelocked retry loop: the slot3 futex_wait_setup wedge) learns it here and
 *                             unwinds to its entry frame through the callback the core handed over; DEAD already woke every sleeper.
 */
unsigned long lkl_irq_slow;
static void (*lkl_dead_unwind_cb)(void);
static struct {
	u64 total, concurrent, lease_free;
	unsigned long caller;
} lkl_irq_lease_viol;

void lkl_irq_lease_check_enable(bool on)
{
	if (on)
		__atomic_fetch_or(&lkl_irq_slow, LKL_IRQ_SLOW_LEASE_CHECK, __ATOMIC_SEQ_CST);
	else
		__atomic_fetch_and(&lkl_irq_slow, ~LKL_IRQ_SLOW_LEASE_CHECK, __ATOMIC_SEQ_CST);
}

/* Core DEAD: publish the unwind callback, then the flag (lock-free, any context; first caller's callback wins, they are all the same). */
void lkl_cpu_dead_mark(void (*unwind)(void))
{
	WRITE_ONCE(lkl_dead_unwind_cb, unwind);
	__atomic_fetch_or(&lkl_irq_slow, LKL_IRQ_SLOW_DEAD, __ATOMIC_SEQ_CST);
}

/* RESET: the core left DEAD. */
void lkl_cpu_dead_clear(void)
{
	__atomic_fetch_and(&lkl_irq_slow, ~LKL_IRQ_SLOW_DEAD, __ATOMIC_SEQ_CST);
	WRITE_ONCE(lkl_dead_unwind_cb, NULL);
}

/* The core callback may unwind this token holder to its host entry frame. */
void lkl_cpu_dead_point(void)
{
	void (*cb)(void) = READ_ONCE(lkl_dead_unwind_cb);

#ifdef CONFIG_LKL_SMP
	if (cb && lkl_cpu_held_by_self())
#else
	if (cb && lkl_cpu_lease_owner() == (unsigned long)lkl_ops->thread_self())
#endif
		cb();
}

void lkl_irq_lease_check_get(u64 *total, u64 *concurrent, u64 *lease_free, unsigned long *caller)
{
	*total = READ_ONCE(lkl_irq_lease_viol.total);
	*concurrent = READ_ONCE(lkl_irq_lease_viol.concurrent);
	*lease_free = READ_ONCE(lkl_irq_lease_viol.lease_free);
	*caller = READ_ONCE(lkl_irq_lease_viol.caller);
}

static noinline void lkl_irq_lease_check_restore(unsigned long caller)
{
#ifdef CONFIG_LKL_SMP
	unsigned long owner = 0;
	int cpu;

	if (lkl_cpu_held_by_self())
		return;
	for (cpu = 0; cpu < lkl_ncpus() && !owner; cpu++)
		owner = lkl_cpu_owner(cpu);
#else
	unsigned long owner = lkl_cpu_lease_owner();

	if (owner == (unsigned long)lkl_ops->thread_self())
		return;
#endif
	__atomic_add_fetch(&lkl_irq_lease_viol.total, 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(owner ? &lkl_irq_lease_viol.concurrent : &lkl_irq_lease_viol.lease_free, 1, __ATOMIC_RELAXED);
	WRITE_ONCE(lkl_irq_lease_viol.caller, caller);
}

static noinline void lkl_irq_slow_path(unsigned long caller)
{
	unsigned long slow = READ_ONCE(lkl_irq_slow);

	if (slow & LKL_IRQ_SLOW_LEASE_CHECK)
		lkl_irq_lease_check_restore(caller);
	if (slow & LKL_IRQ_SLOW_DEAD)
		lkl_cpu_dead_point();
}

void arch_local_irq_restore(unsigned long flags)
{
#ifdef CONFIG_LKL_SMP
	struct lkl_irq_cpu *state;

#endif
	if (unlikely(READ_ONCE(lkl_irq_slow)))
		lkl_irq_slow_path((unsigned long)__builtin_return_address(0));
#ifdef CONFIG_LKL_SMP
	state = this_irq_cpu();
#ifdef LKL_IRQ_AUDIT
	if (flags != state->enabled) {
		unsigned int i = __atomic_fetch_add(&lkl_irq_audit_next, 1, __ATOMIC_RELAXED);
		struct lkl_irq_audit_entry *e = &lkl_irq_audit_ring[i % 64];

		e->caller = (unsigned long)__builtin_return_address(0);
		e->from_to = ((unsigned long)state->enabled << 8) | flags;
		e->pid = current ? task_pid_nr(current) : -1;
		e->count = lkl_cpu_held_by_self();
	}
#endif
	if (flags == ARCH_IRQ_ENABLED && state->enabled == ARCH_IRQ_DISABLED &&
	    !in_interrupt()) {
		run_irqs();
		state->enabled = flags;
		lkl_cpu_flush_idle_wakes(state - irq_cpus);
		return;
	}
	state->enabled = flags;
#else
#ifdef LKL_IRQ_AUDIT
	if (flags != irqs_enabled) {
		struct lkl_irq_audit_entry *e = &lkl_irq_audit_ring[lkl_irq_audit_next++ % 64];

		e->caller = (unsigned long)__builtin_return_address(0);
		e->from_to = ((unsigned long)irqs_enabled << 8) | flags;
		e->pid = current ? task_pid_nr(current) : -1;
		e->count = lkl_cpu_lease_owner() == (unsigned long)lkl_ops->thread_self();
	}
#endif
	if (flags == ARCH_IRQ_ENABLED && irqs_enabled == ARCH_IRQ_DISABLED &&
	    !in_interrupt())
		run_irqs();
	irqs_enabled = flags;
#endif
}

void init_IRQ(void)
{
	int i;

#ifdef CONFIG_LKL_SMP
	lkl_irq_chip = dummy_irq_chip;
	lkl_irq_chip.name = "InnerOS";
	lkl_irq_chip.irq_set_affinity = lkl_irq_set_affinity;
#endif
	for (i = 0; i < NR_IRQS; i++)
#ifdef CONFIG_LKL_SMP
		irq_set_chip_and_handler(i, &lkl_irq_chip, handle_edge_irq);
#else
		irq_set_chip_and_handler(i, &dummy_irq_chip, handle_simple_irq);
#endif

	pr_info("InnerOS: IRQs initialized\n");
}

void cpu_yield_to_irqs(void)
{
	cpu_relax();
}
