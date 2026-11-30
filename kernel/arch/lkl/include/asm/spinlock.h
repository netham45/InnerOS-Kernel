/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_SPINLOCK_H
#define _ASM_LKL_SPINLOCK_H

#ifdef CONFIG_LKL_SMP
#include <asm/processor.h>
#include <asm/thread_info.h>
#include <linux/atomic.h>

/*
 * A ticket holder can be host-descheduled, so the next ticket can leave
 * the lock idle while everyone behind it waits.  Let a running vCPU claim
 * an unlocked word instead.  Read before retrying the RMW to avoid cache
 * line bouncing while the holder runs; cpu_relax() also applies LKL's
 * bounded host nap policy.
 */
static __always_inline void lkl_spinlock_acquired(void)
{
	struct thread_info *ti;

	if (likely(lkl_smp_ops.thread_cur_slot)) {
		ti = current_thread_info();
		if (likely(ti))
			ti->spinlock_depth++;
	}
}

static __always_inline void lkl_spinlock_released(void)
{
	struct thread_info *ti;

	if (likely(lkl_smp_ops.thread_cur_slot)) {
		ti = current_thread_info();
		if (likely(ti) && ti->spinlock_depth)
			ti->spinlock_depth--;
	}
}

static __always_inline void arch_spin_lock(arch_spinlock_t *lock)
{
	for (;;) {
		if (!atomic_read(lock) &&
		    likely(atomic_cmpxchg_acquire(lock, 0, 1) == 0)) {
			lkl_spinlock_acquired();
			return;
		}
		cpu_relax();
	}
}

static __always_inline bool arch_spin_trylock(arch_spinlock_t *lock)
{
	if (atomic_read(lock) || atomic_cmpxchg_acquire(lock, 0, 1))
		return false;
	lkl_spinlock_acquired();
	return true;
}

static __always_inline void arch_spin_unlock(arch_spinlock_t *lock)
{
	smp_store_release(&lock->counter, 0);
	lkl_spinlock_released();
}

static __always_inline int arch_spin_value_unlocked(arch_spinlock_t lock)
{
	return !lock.counter;
}

static __always_inline int arch_spin_is_locked(arch_spinlock_t *lock)
{
	return atomic_read(lock);
}

/* The lock word does not record the number of competing vCPUs. */
static __always_inline int arch_spin_is_contended(arch_spinlock_t *lock)
{
	(void)lock;
	return 0;
}

#include <asm/qrwlock.h>
#endif

#endif /* _ASM_LKL_SPINLOCK_H */
