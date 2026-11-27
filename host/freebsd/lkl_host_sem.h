#ifndef LKL_HOST_SEM_H
#define LKL_HOST_SEM_H

/*
 * LKL host semaphores (lkl_host_operations.sem_*) for the supervisor:
 * a counting semaphore on one malloc-owned 64-bit word that sleeps with
 * UMTX_OP_WAIT_UINT_PRIVATE and wakes with UMTX_OP_WAKE_PRIVATE.
 * All users are threads in this supervisor process; unlike the runner's
 * shared control page, these words never cross a process boundary.
 *
 * Layout. Bits 0-31 of `state` hold the available units and are the umtx
 * word (offset 0 on little-endian x86-64). Bits 32-63 count the threads
 * registered in the slow path of lkl_host_sem_down: from their registration
 * until they take a unit, whether running or asleep in the kernel.
 *
 * Ordering argument (no lost wakeup). Units and waiters share one atomic
 * object, so every up (fetch_add of 1) and every registration (fetch_add of
 * LKL_HOST_SEM_WAITER) is a read-modify-write in that object's single
 * modification order, and each reads the value the other left. This is the
 * Dekker pairing of "publish my side, then read the other side" done by one
 * locked instruction, so no seq_cst fence is needed:
 * - If the up comes after the registration, it reads waiters != 0 and
 *   calls UMTX_OP_WAKE.
 * - If the up comes first, the registration reads the unit (count > 0)
 *   unless another down already took it. In that case the unit is gone and
 *   no wakeup is owed.
 * A registered waiter sleeps only through
 * UMTX_OP_WAIT_UINT_PRIVATE(word, 0). The
 * kernel queues the thread under its umtx chain lock, then reads the word
 * and sleeps only if it is still 0. An up's increment is sequenced before
 * its WAKE, and WAKE takes the same chain lock. So either WAKE finds the
 * queued waiter and dequeues it, or WAKE ran first, the waiter's later
 * kernel read sees the increment (or a later decrement by a thread that
 * consumed that unit), and the waiter does not sleep. Each WAKE dequeues
 * a different sleeper. A registered waiter stays registered until it takes
 * a unit, so every up while it re-checks still wakes someone. Spurious
 * returns, EINTR and EWOULDBLOCK only send the waiter back to re-read the
 * word.
 *
 * Data handoff. The up's RMW is a release, and a successful down's CAS is an
 * acquire. Every later access to `state` is an RMW, so it continues the
 * release sequence of each earlier up. A down therefore synchronizes with
 * every up that precedes its unit in modification order.
 *
 * ABA. The CAS compares the whole word. A value restored by an interleaved
 * up+down is still the current count and waiter total, so the
 * decrement it publishes is correct.
 *
 * Lifetime. After its RMW, lkl_host_sem_up reads nothing from the semaphore.
 * Only the address goes to UMTX_OP_WAKE_PRIVATE. A down that this up
 * satisfied may free the semaphore at once (setup.c init_sem, cpu.c
 * shutdown_sem). WAKE on
 * a freed or reused address at worst returns an error, which is ignored, or
 * wakes another umtx sleeper spuriously, which every umtx user tolerates.
 *
 * The waker makes no syscall unless a thread is registered. Nothing spins:
 * a CAS retries only after another thread changed the word, and an
 * unexpected umtx failure, which retrying would turn into a spin, aborts
 * the supervisor. The count must stay below 2^32, which LKL's counts (0..2)
 * never approach. Errno is preserved, so a successful operation never
 * changes it.
 *
 * Offline tests define LKL_HOST_SEM_OFFLINE and supply lkl_host_sem_umtx,
 * UMTX_OP_WAIT_UINT_PRIVATE and UMTX_OP_WAKE_PRIVATE.
 */

#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>

#ifndef LKL_HOST_SEM_OFFLINE
#include <sys/types.h>
#include <sys/umtx.h>
#include "lkl_wake_audit.h"

static inline int
lkl_host_sem_umtx(void *word, int operation, unsigned long value)
{
	return (_umtx_op(word, operation, value, NULL, NULL));
}
#endif

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "lkl_host_sem.h: the umtx word must be the low half of the state"
#endif

struct lkl_sem;

/* Handoff counters (memory only), slow paths only: a fast-path up/down is one atomic RMW on the semaphore itself and is not counted
 * here, so these count exactly the operations that cost a system call or a sleep: [0] ups that issued UMTX_OP_WAKE_PRIVATE,
 * [1] downs that registered as waiters (slow path), [2] UMTX_OP_WAIT_UINT_PRIVATE sleeps entered. Read by the owner periodic dump
 * as lkl_handoff_counters, next to the guest task switch count of lkl_acct "sw". */
static _Atomic uint64_t lkl_host_sem_stat[3];

struct lkl_host_sem {
	_Atomic uint64_t state;
};

#define LKL_HOST_SEM_COUNT_MASK UINT64_C(0xffffffff)
#define LKL_HOST_SEM_WAITER (UINT64_C(1) << 32)

static void __attribute__((noinline, cold, noreturn))
lkl_host_sem_fatal(void)
{
	abort();
}

static struct lkl_sem *
lkl_host_sem_alloc(int count)
{
	struct lkl_host_sem *sem;

	/* posix-host.c's sem_init rejects these too (above SEM_VALUE_MAX). */
	if (count < 0)
		return (NULL);
	sem = malloc(sizeof(*sem));
	if (sem == NULL)
		return (NULL);
	atomic_init(&sem->state, (uint64_t)(unsigned)count);
	return ((struct lkl_sem *)sem);
}

static void
lkl_host_sem_free(struct lkl_sem *sem)
{
	free(sem);
}

static void
lkl_host_sem_up(struct lkl_sem *handle)
{
	struct lkl_host_sem *sem = (struct lkl_host_sem *)handle;
	uint64_t old = atomic_fetch_add_explicit(&sem->state, 1,
	    memory_order_release);

	if (__builtin_expect((old & LKL_HOST_SEM_COUNT_MASK) ==
	    LKL_HOST_SEM_COUNT_MASK, 0))
		lkl_host_sem_fatal();
	if (old >= LKL_HOST_SEM_WAITER) {
		int saved_errno = errno;

		atomic_fetch_add_explicit(&lkl_host_sem_stat[0], 1, memory_order_relaxed);
		(void)lkl_host_sem_umtx(sem, UMTX_OP_WAKE_PRIVATE, 1);
		errno = saved_errno;
	}
}

static void
lkl_host_sem_down(struct lkl_sem *handle)
{
	struct lkl_host_sem *sem = (struct lkl_host_sem *)handle;
	uint64_t state = atomic_load_explicit(&sem->state, memory_order_relaxed);
	int saved_errno;

	while ((state & LKL_HOST_SEM_COUNT_MASK) != 0) {
		if (atomic_compare_exchange_weak_explicit(&sem->state, &state,
		    state - 1, memory_order_acquire, memory_order_relaxed))
			return;
	}
	saved_errno = errno;
	atomic_fetch_add_explicit(&lkl_host_sem_stat[1], 1, memory_order_relaxed);
	state = atomic_fetch_add_explicit(&sem->state, LKL_HOST_SEM_WAITER,
	    memory_order_relaxed) + LKL_HOST_SEM_WAITER;
	for (;;) {
		while ((state & LKL_HOST_SEM_COUNT_MASK) != 0) {
			if (atomic_compare_exchange_weak_explicit(&sem->state,
			    &state, state - 1 - LKL_HOST_SEM_WAITER,
			    memory_order_acquire, memory_order_relaxed)) {
				errno = saved_errno;
				return;
			}
		}
		atomic_fetch_add_explicit(&lkl_host_sem_stat[2], 1, memory_order_relaxed);
#ifndef LKL_HOST_SEM_OFFLINE
		/* Missed-wake audit: registered for the sleep, the periodic dump reports it if the count is nonzero after
		 * WAKE_AUDIT_STALE_MS (a sem_up whose wake did not reach this sleeper). Record only. */
		uint32_t audit_slot = lkl_wake_audit_sleep_enter(WA_HSEM_DOWN, WAKE_AUDIT_WORD_HSEM, sem, 0);
#endif
		if (lkl_host_sem_umtx(sem, UMTX_OP_WAIT_UINT_PRIVATE, 0) == -1 &&
		    errno != EINTR && errno != EWOULDBLOCK)
			lkl_host_sem_fatal();
#ifndef LKL_HOST_SEM_OFFLINE
		lkl_wake_audit_sleep_leave(audit_slot);
#endif
		state = atomic_load_explicit(&sem->state, memory_order_relaxed);
	}
}

#endif
