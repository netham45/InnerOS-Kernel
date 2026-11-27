#include <linux/kernel.h>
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

/*
 * To avoid much overhead we use an indirect approach: the irqs are marked using
 * a bitmap (array of longs) and a summary of the modified bits is kept in a
 * separate "index" long - one bit for each sizeof(long). Thus we can support
 * 4096 irqs on 64bit platforms and 1024 irqs on 32bit platforms.
 *
 * Whenever an irq is trigger both the array and the index is updated. To find
 * which irqs were triggered we first search the index and then the
 * corresponding part of the arrary.
 */
static unsigned long irq_status[NR_IRQS/IRQ_STATUS_BITS];
static unsigned long irq_index_status;
/* Only the LKL CPU owner drains this bitmap. Nested IRQ restores must leave
 * the current batch in charge of all pending bits and its single budget. */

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

static struct irq_info {
	const char *user;
} irqs[NR_IRQS];

static bool irqs_enabled;

static struct pt_regs dummy;

static void run_irq(int irq)
{
	unsigned long flags;
	struct pt_regs *old_regs = set_irq_regs((struct pt_regs *)&dummy);

	/* interrupt handlers need to run with interrupts disabled */
	u64 t0, t1, t2;

	local_irq_save(flags);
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

	if (!irq || irq > NR_IRQS)
		return -EINVAL;

	ret = lkl_cpu_try_run_irq(irq);
	if (ret <= 0)
		return ret;

	/*
	 * Since this can be called from Linux context (e.g. lkl_trigger_irq ->
	 * IRQ -> softirq -> lkl_trigger_irq) make sure we are actually allowed
	 * to run irqs at this point
	 */
	if (!irqs_enabled) {
		set_irq_pending(irq);
		lkl_cpu_put();
		return 0;
	}

	run_irq(irq);

	lkl_cpu_put();

	return 0;
}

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




	/* Preserve the untouched default-off IRQ release behavior. */
	while ((pending = test_and_clear_irq_index_status()))
		for_each_bit(pending, check_irq_status, 0);
}

int show_interrupts(struct seq_file *p, void *v)
{
	return 0;
}

int lkl_get_free_irq(const char *user)
{
	int i;
	int ret = -EBUSY;

	for (i = 1; i < NR_IRQS; i++) {
		if (!irqs[i].user) {
			irqs[i].user = user;
			if (lkl_is_running())
				irq_set_chip_and_handler(i, &dummy_irq_chip,
							 handle_simple_irq);
			ret = i;
			break;
		}
	}

	return ret;
}

int lkl_get_free_irq_block(const char *user, int nr_irqs)
{
	int i, j;

	if (nr_irqs <= 0 || nr_irqs >= NR_IRQS)
		return -EINVAL;

	for (i = 1; i + nr_irqs <= NR_IRQS; i++) {
		for (j = 0; j < nr_irqs; j++)
			if (irqs[i + j].user)
				break;
		if (j != nr_irqs)
			continue;

		for (j = 0; j < nr_irqs; j++) {
			irqs[i + j].user = user;
			if (lkl_is_running())
				irq_set_chip_and_handler(i + j, &dummy_irq_chip,
							 handle_simple_irq);
		}

		return i;
	}

	return -EBUSY;
}

void lkl_put_irq(int i, const char *user)
{
	if (!irqs[i].user || strcmp(irqs[i].user, user) != 0) {
		WARN("%s tried to release %s's irq %d", user, irqs[i].user, i);
		return;
	}

	irqs[i].user = NULL;
}

void lkl_put_irq_block(int irq, int nr_irqs, const char *user)
{
	int i;

	for (i = 0; i < nr_irqs; i++)
		lkl_put_irq(irq + i, user);
}

unsigned long arch_local_save_flags(void)
{
	return irqs_enabled;
}

#ifdef LKL_IRQ_AUDIT
/* Diagnostic (KCFLAGS=-DLKL_IRQ_AUDIT=1; default off; the PS5 R4g check_irqs_on panic blob turns it on): the last 64 transitions of the single global
 * irqs_enabled flag with the caller, the task and whether the transition was made by the lease-owner host thread (owner 1) or another thread (owner 0). check_irqs_on() panics (1 boot in 8
 * natively) print this ring, which names the path that left interrupts disabled. */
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
 * Lease-owner check (native test builds; the core enables it with lkl_irq_lease_check_enable() after BOOT).  LKL is a
 * uniprocessor kernel: the single global irqs_enabled flag, generic atomic64_t (lib/atomic64.c, local_irq_save/restore), the
 * spinlocks and every other "atomic" primitive are only correct while ONE host thread runs Linux code, i.e. holds the CPU
 * lease.  A host thread that calls any of them without the lease flips the global flag under the lease holder (a check_irqs_on()
 * BUG in __find_get_block, found in K6).  Every arch_local_irq_restore() is the common bottom of those primitives, so one
 * comparison of the caller's host thread against cpu.owner catches the whole class.  Counters only, never printed.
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
unsigned long lkl_cpu_lease_owner(void);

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

/* A DEAD check point (slow path: only reached once DEAD is set).  Only the lease owner can be running Linux; the core callback decides whether
 * its host thread may be unwound right now (entry frame, no host lock / critical section held) and returns only when it may not. */
void lkl_cpu_dead_point(void)
{
	void (*cb)(void) = READ_ONCE(lkl_dead_unwind_cb);

	if (cb && lkl_cpu_lease_owner() == (unsigned long)lkl_ops->thread_self())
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
	unsigned long owner = lkl_cpu_lease_owner();

	if (owner == (unsigned long)lkl_ops->thread_self())
		return;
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
	if (unlikely(READ_ONCE(lkl_irq_slow)))
		lkl_irq_slow_path((unsigned long)__builtin_return_address(0));
#ifdef LKL_IRQ_AUDIT
	if (flags != irqs_enabled) {
		struct lkl_irq_audit_entry *e = &lkl_irq_audit_ring[lkl_irq_audit_next++ % 64];

		e->caller = (unsigned long)__builtin_return_address(0);
		e->from_to = ((unsigned long)irqs_enabled << 8) | flags;
		e->pid = current ? task_pid_nr(current) : -1;
		e->count = lkl_cpu_lease_owner() == (unsigned long)lkl_ops->thread_self();	/* 1: the lease owner made the transition, 0: another host thread (the violation) */
	}
#endif
	if (flags == ARCH_IRQ_ENABLED && irqs_enabled == ARCH_IRQ_DISABLED &&
	    !in_interrupt())
		run_irqs();
	irqs_enabled = flags;
}

void init_IRQ(void)
{
	int i;

	for (i = 0; i < NR_IRQS; i++)
		irq_set_chip_and_handler(i, &dummy_irq_chip, handle_simple_irq);

	pr_info("lkl: irqs initialized\n");
}

void cpu_yield_to_irqs(void)
{
	cpu_relax();
}
