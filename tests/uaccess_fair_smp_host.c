// SPDX-License-Identifier: GPL-2.0-only
/* Compile on kvmhost: cc -O2 -o uaccess_fair_smp_host tests/uaccess_fair_smp_host.c */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#define CONFIG_LKL_SMP 1
#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#define READ_ONCE(x) (*(volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v) (*(volatile __typeof__(x) *)&(x) = (v))
#define IS_ENABLED(x) (x)
#define BUILD_BUG_ON(x) _Static_assert(!(x), #x)
#define EFAULT 14

typedef unsigned long long u64;
struct mm_struct {
	struct { long count; } mmap_lock;
	bool writer_waiting;
	bool writer_held;
	bool word_ready;
};
struct task_struct {
	struct { struct mm_struct *ext_user_atomic_miss_mm; } thread;
	unsigned long nvcsw, nivcsw;
};
static struct task_struct caller, *current = &caller;
static unsigned int handoffs, runnable_schedules, writer_runs, blocked_reads;
static bool lease_held = true;
static struct mm_struct *queued_writer_mm;

#define atomic_long_read(p) (*(volatile long *)(p))
static bool mmap_read_trylock(struct mm_struct *mm)
{
	if (mm->mmap_lock.count & 3)
		return false;
	mm->mmap_lock.count += 0x100;
	return true;
}
static void mmap_read_lock(struct mm_struct *mm)
{
	if (mm->mmap_lock.count & 1) {
		if (!mm->writer_held)
			abort();
		/* The reader really slept: its previous writer has run, but
		 * another writer can still be queued when it wakes. */
		mm->writer_held = false;
		mm->writer_waiting = true;
		mm->word_ready = true;
		mm->mmap_lock.count = 2;
		current->nvcsw++;
		blocked_reads++;
	}
	/* Linux's rwsem read slowpath can steal ahead of a queued writer. */
	mm->mmap_lock.count += 0x100;
}
static void mmap_read_unlock(struct mm_struct *mm)
{
	mm->mmap_lock.count -= 0x100;
}
static bool rwsem_is_contended(void *lock)
{
	return ((struct mm_struct *)lock)->writer_waiting;
}
static void schedule(void)
{
	/* TASK_RUNNING schedule doesn't relinquish an uncontended CPU lease. */
	runnable_schedules++;
}
static void lkl_cpu_put_for_bind(void)
{
	if (!lease_held)
		abort();
	lease_held = false;
	handoffs++;
}
static int lkl_cpu_get(void)
{
	struct mm_struct *mm = queued_writer_mm;

	if (lease_held)
		abort();
	/* The first FIFO lease waiter is the parked mmap writer. */
	if (mm && mm->writer_waiting) {
		mm->writer_waiting = false;
		mm->word_ready = true;
		mm->mmap_lock.count = 0;
		writer_runs++;
	}
	lease_held = true;
	return 1;
}
static void thread_exit(void) { abort(); }
static const struct { void (*thread_exit)(void); } host_ops = { thread_exit };
#define lkl_ops (&host_ops)
#define unreachable() __builtin_unreachable()

#include "../kernel/arch/lkl/kernel/ext_user/uaccess_fair.h"

int main(void)
{
	static struct mm_struct mm = { .mmap_lock.count = 2, .writer_waiting = true };
	static struct mm_struct blocked = { .mmap_lock.count = 3,
					  .writer_waiting = true, .writer_held = true };
	static struct mm_struct next = { .mmap_lock.count = 2,
				       .writer_waiting = true };
	static struct mm_struct other = { 0 };
	bool locked = false;
	unsigned long stamp = 0;
	queued_writer_mm = &mm;

	if (lkl_ext_user_atomic_lock(&mm, &locked, &stamp) != -EFAULT ||
	    caller.thread.ext_user_atomic_miss_mm != &mm)
		return 1;
	/* The old TASK_RUNNING schedule never passes the lease to the writer. */
	schedule();
	if (writer_runs || !lease_held || mm.mmap_lock.count != 2)
		return 2;
	lkl_ext_user_atomic_miss_barrier_task(&mm,
					 &caller.thread.ext_user_atomic_miss_mm);
	if (!lease_held || handoffs != 1 || writer_runs != 1 ||
	    runnable_schedules != 1 || mm.mmap_lock.count || !mm.word_ready)
		return 3;
	if (lkl_ext_user_atomic_lock(&mm, &locked, &stamp) || !locked ||
	    !mm.word_ready)
		return 4;
	lkl_ext_user_atomic_unlock(&mm, locked, stamp);
	if (mm.mmap_lock.count)
		return 5;
	/* A blocking read has already yielded to a writer; don't hand off
	 * again merely because a second writer is in the rwsem wait list. */
	if (lkl_ext_user_atomic_lock(&blocked, &locked, &stamp) != -EFAULT)
		return 6;
	lkl_ext_user_atomic_miss_barrier_task(&blocked,
					 &caller.thread.ext_user_atomic_miss_mm);
	if (blocked_reads != 1 || handoffs != 1 || !blocked.word_ready ||
	    blocked.mmap_lock.count != 2)
		return 7;

	/* A miss from one mm cannot make another mm relinquish a CPU lease.
	 * The matching barrier must run once, and only once. */
	queued_writer_mm = &next;
	if (lkl_ext_user_atomic_lock(&next, &locked, &stamp) != -EFAULT)
		return 8;
	lkl_ext_user_atomic_miss_barrier_task(&other,
					 &caller.thread.ext_user_atomic_miss_mm);
	if (handoffs != 1 || caller.thread.ext_user_atomic_miss_mm != &next)
		return 9;
	lkl_ext_user_atomic_miss_barrier_task(&next,
					 &caller.thread.ext_user_atomic_miss_mm);
	if (handoffs != 2 || writer_runs != 2 || !next.word_ready ||
	    caller.thread.ext_user_atomic_miss_mm)
		return 10;
	lkl_ext_user_atomic_miss_barrier_task(&next,
					 &caller.thread.ext_user_atomic_miss_mm);
	if (handoffs != 2)
		return 11;
	printf("SMP queued mmap writer: native lease handed off, futex retry completed; blocked and unrelated-mm branches unchanged\n");
	return 0;
}
