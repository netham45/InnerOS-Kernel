/*
 * uaccess_fair.h - how the external-user uaccess takes mmap_lock for ATOMIC accesses, and the barrier that follows an atomic miss (included by
 * uaccess.c; tests/uaccess_fair_host.c compiles THIS file against an rwsem simulator, so it may use only the names the test stubs: mmap_*lock,
 * atomic_long_read, READ_ONCE/WRITE_ONCE, likely, current->nvcsw/nivcsw, IS_ENABLED, BUILD_BUG_ON, u64).
 *
 * SMP cannot walk a changing VMA without mmap_lock. A queued writer makes
 * mmap_read_trylock() fail, but mmap_read_lock() can steal the lock ahead of
 * that writer. schedule() on a TASK_RUNNING futex caller does not necessarily
 * give up its native CPU lease: a parked writer waiting for that lease never
 * gets to acquire mmap_lock. Pass the lease to a native waiter, then rebind
 * this endpoint before retrying the atomic access.
 *
 * The livelock (slot3 Chrome wedge: futex_wait_setup() spinning 1000+ s with the single LKL CPU lease held):
 *   - Linux's atomic user access (pagefault_disable) used mmap_read_trylock().  rwsem_read_trylock() FAILS whenever ANY waiter is queued
 *     (RWSEM_READ_FAILED_MASK contains RWSEM_FLAG_WAITERS) even if nobody holds the lock;
 *   - the caller then does a sleeping fault-in, which passes the barrier below.  mmap_read_lock() is no barrier against a queued writer:
 *     rwsem_down_read_slowpath() lets a reader steal the lock when it is not write-held or in HANDOFF, so it returns without sleeping; the unlock
 *     only makes the writer runnable.  (A write-lock barrier would not help either: rwsem_try_write_lock() lets ANY woken writer take a free lock,
 *     not just the first waiter, so it steals past the queued one without sleeping.)
 *   - this kernel is UP (arch/lkl/Kconfig: depends on !SMP) and nothing preempts the lease holder, so the woken writer never runs, the queued waiter
 *     never leaves, the trylock fails again and the caller retries for ever.
 * FIX: the atomic access does not need to FAIL because a writer is merely QUEUED.  mmap_lock protects the maps against a writer that is INSIDE its
 * critical section (it may be asleep in the middle of splitting a VMA); a queued, not-yet-started writer has changed nothing, and with the lease held
 * and no sleeping nothing else can run: the page-table walk is safe without the lock.  So: trylock; if it fails and the lock is not WRITE-held
 * (only waiters, handoff, readers) proceed lockless; if a writer holds it, fail - the sleeping access that follows takes the barrier, which blocks
 * behind the holder (and behind a HANDOFF writer) and hands the lease on (event-driven: the rwsem's own wait queue).  No timers, no polling.
 *
 * Premises of the lockless path, each guarded:
 *   P1 UP (!SMP), P2 nothing preempts the lease holder (PREEMPT_NONE; no PREEMPT_DYNAMIC/RT), P3 no per-VMA locking (PER_VMA_LOCK needs SMP):
 *      BUILD_BUG_ON in lkl_ext_user_atomic_lock().
 *   P4 the rw_semaphore count layout (bit0 = RWSEM_WRITER_LOCKED, a copy: the constant is private to kernel/locking/rwsem.c): the boot self-test
 *      lkl_ext_user_rwsem_selftest() fails BOOT with an error code if the layout is not what is assumed, and until it has passed the lockless
 *      branch is off (the atomic access fails exactly as v16.0 did).
 *   P5 the walk between the decision and the unmap never sleeps: counted, never printed - lockless_maps / lockless_switch_violations in the ext-user
 *      snapshot compare current->nvcsw+nivcsw across the window; test blobs fail the run if violations != 0.
 */
#ifndef LKL_EXT_USER_UACCESS_FAIR_H
#define LKL_EXT_USER_UACCESS_FAIR_H

#ifndef CONFIG_LKL_SMP
/* RWSEM_WRITER_LOCKED: bit 0 of rw_semaphore.count (kernel/locking/rwsem.c:117 in the pinned 6.12; the layout has been this since the 5.3 rewrite). */
#define LKL_RWSEM_WRITER_LOCKED 1UL

/* Set only by a passing lkl_ext_user_rwsem_selftest(); until then (and after a failing one) atomic accesses never run lockless. */
static bool lkl_ext_user_lockless_ok;

static inline unsigned long lkl_ext_user_switch_count(void)
{
	return current->nvcsw + current->nivcsw;
}

static inline bool lkl_ext_user_mmap_write_held(struct mm_struct *mm)
{
	return (unsigned long)atomic_long_read(&mm->mmap_lock.count) & LKL_RWSEM_WRITER_LOCKED;
}
#endif

/* UP alone can update these counters; they remain zero on SMP. */
static u64 lkl_ext_user_lockless_maps, lkl_ext_user_lockless_violations;

/* The mmap_lock step of an ATOMIC access: 0 = proceed (*locked tells whether mmap_lock is read-held and must be released with
 * lkl_ext_user_atomic_unlock(); when it is not, *stamp holds the context-switch count at the start of the lockless window), -EFAULT = a writer is
 * inside its critical section (or the lockless branch is not validated). */
static inline int lkl_ext_user_atomic_lock(struct mm_struct *mm, bool *locked, unsigned long *stamp)
{
#ifndef CONFIG_LKL_SMP
	BUILD_BUG_ON(IS_ENABLED(CONFIG_SMP) || IS_ENABLED(CONFIG_PREEMPT) || IS_ENABLED(CONFIG_PREEMPT_DYNAMIC) ||
		     IS_ENABLED(CONFIG_PREEMPT_RT) || IS_ENABLED(CONFIG_PER_VMA_LOCK));
#endif

	if (mmap_read_trylock(mm)) {
		*locked = true;
		return 0;
	}
#ifdef CONFIG_LKL_SMP
	WRITE_ONCE(current->thread.ext_user_atomic_miss_mm, mm);
	return -EFAULT;
#else
#ifdef LKL_TEST_NO_LOCKLESS
	/* Test-only build knob (KCFLAGS=-DLKL_TEST_NO_LOCKLESS=1, private blobs, never in a published build): the v16.0 behaviour (a failed trylock fails the atomic
	 * access) so the slot3 livelock can be reproduced on a blob that has the DEAD check points. */
	return -EFAULT;
#endif
	if (!READ_ONCE(lkl_ext_user_lockless_ok) || lkl_ext_user_mmap_write_held(mm))
		return -EFAULT;
	*locked = false;	/* a queued waiter / handoff / readers only: UP, nothing runs while we do not sleep */
	*stamp = lkl_ext_user_switch_count();
	lkl_ext_user_lockless_maps++;
	return 0;
#endif
}

/* The release step, for the unmap and for every error path of a map: closes the lockless window (canary) or drops the read lock. */
static inline void lkl_ext_user_atomic_unlock(struct mm_struct *mm, bool locked, unsigned long stamp)
{
	if (locked) {
		mmap_read_unlock(mm);
		return;
	}
#ifndef CONFIG_LKL_SMP
	if (stamp != lkl_ext_user_switch_count())
		lkl_ext_user_lockless_violations++;
#endif
}

/* Boot self-test of the layout (P4).  Run once from the kernel-side init, uncontended, on init_mm (the real wrappers and type).  0 = layout as
 * assumed (enables the lockless branch), -EINVAL = not: BOOT must fail with this code. */
static inline int lkl_ext_user_rwsem_selftest(struct mm_struct *mm)
{
#ifdef CONFIG_LKL_SMP
	return 0;
#else
	unsigned long w, r;
	bool ok;

	WRITE_ONCE(lkl_ext_user_lockless_ok, false);
	mmap_write_lock(mm);
	w = (unsigned long)atomic_long_read(&mm->mmap_lock.count);
	mmap_write_unlock(mm);
	mmap_read_lock(mm);
	r = (unsigned long)atomic_long_read(&mm->mmap_lock.count);
	mmap_read_unlock(mm);
	ok = (w & LKL_RWSEM_WRITER_LOCKED) && !(r & LKL_RWSEM_WRITER_LOCKED) &&
	     !atomic_long_read(&mm->mmap_lock.count) && mmap_read_trylock(mm);
	if (ok) {
		mmap_read_unlock(mm);
		ok = !atomic_long_read(&mm->mmap_lock.count);
	}
	if (!ok)
		return -EINVAL;
	WRITE_ONCE(lkl_ext_user_lockless_ok, true);
	return 0;
#endif
}

#ifdef CONFIG_LKL_SMP
/* mmap_read_lock() can steal past a queued writer. If the atomic access
 * failed and the sleeping read did not switch tasks, hand off the native
 * lease: schedule() on a runnable task alone need not give a parked writer
 * a CPU. The paired get rebinds this endpoint before its next user access.
 */
static inline void lkl_ext_user_atomic_miss_barrier_task(struct mm_struct *mm,
						 struct mm_struct **slot)
{
	unsigned long switches;
	bool contended;

	if (likely(READ_ONCE(*slot) != mm))
		return;
	WRITE_ONCE(*slot, NULL);
	switches = current->nvcsw + current->nivcsw;
	mmap_read_lock(mm);
	contended = rwsem_is_contended(&mm->mmap_lock);
	mmap_read_unlock(mm);
	if (contended && switches == current->nvcsw + current->nivcsw) {
		lkl_cpu_put_for_bind();
		if (unlikely(lkl_cpu_get() < 0)) {
			lkl_ops->thread_exit();
			unreachable();
		}
	}
}
#else
/* Remember (per task, keyed by the mm the failed access used) that an atomic access failed.  The key is an identity token, never dereferenced:
 * a stale key (freed and reused mm address) costs at most one harmless extra barrier cycle, while a bare flag could run the barrier on an
 * unrelated mm whose lock this task holds (a HANDOFF writer then blocks the read lock for ever on itself). */
static inline void lkl_ext_user_note_atomic_miss(struct mm_struct **slot, struct mm_struct *mm)
{
	WRITE_ONCE(*slot, mm);
}

/* The sleeping access after an atomic miss on this mm: the miss can have been a WRITE-HELD (or HANDOFF) lock; the sleeping access is served from the
 * uaccess cache without touching the lock, so without this round trip it would never sleep behind the holder and the retry would spin with the lease
 * held.  A blocking read lock waits behind a write holder / handoff (event-driven) and hands the lease through the normal scheduler path.
 * (Pre-existing, unchanged since v16.0: a caller that holds mmap_lock itself for write would block on itself here.) */
static inline void lkl_ext_user_atomic_miss_barrier_task(struct mm_struct *mm, struct mm_struct **slot)
{
	if (likely(READ_ONCE(*slot) != mm))
		return;
	WRITE_ONCE(*slot, NULL);
	mmap_read_lock(mm);
	mmap_read_unlock(mm);
}
#endif

#endif
