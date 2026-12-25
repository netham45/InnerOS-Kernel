// SPDX-License-Identifier: GPL-2.0
/*
 * The stacks host threads run Linux code on: guest memory, taken when a task is
 * created and given back when its thread has left.
 *
 * vmalloc maps the pages and leaves an unmapped page behind each stack.  The
 * thread that needs a stack cannot allocate it: it is taken by the creator, in
 * copy_thread() for a kernel thread and with the external handle for a user
 * task, both of which may sleep.  The host returns a stack from a thread that is no
 * Linux task any more, without the CPU lease and possibly after Linux died, so
 * put() is one lockless push onto the idle list.  A few idle stacks are kept
 * for the next task; the rest goes back a second after the last task did, and
 * all of it when memory is short.
 */
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/shrinker.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <asm/host_ops.h>
#include <asm/task_stack.h>

#define IDLE_KEEP	32U
#define STACK_PAGES	(LKL_TASK_STACK_SIZE >> PAGE_SHIFT)

/* Compiler atomics: atomic_t and cmpxchg() of a !SMP kernel flip the interrupt flag of whoever holds the lease. */
static struct lkl_task_stack *idle;
static unsigned int nr_idle;
/* One popper at a time, so that the head cannot go and come back under it. */
static DEFINE_SPINLOCK(idle_pop_lock);

void lkl_task_stack_put(struct lkl_task_stack *stack)
{
	struct lkl_task_stack *head;

	if (!stack)
		return;
	__atomic_fetch_add(&nr_idle, 1, __ATOMIC_RELAXED);
	head = __atomic_load_n(&idle, __ATOMIC_RELAXED);
	do {
		stack->next = head;
	} while (!__atomic_compare_exchange_n(&idle, &head, stack, true,
					      __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

static unsigned int idle_count(void)
{
	return __atomic_load_n(&nr_idle, __ATOMIC_RELAXED);
}

static struct lkl_task_stack *idle_pop(void)
{
	struct lkl_task_stack *stack;

	spin_lock(&idle_pop_lock);
	stack = __atomic_load_n(&idle, __ATOMIC_ACQUIRE);
	while (stack && !__atomic_compare_exchange_n(&idle, &stack, stack->next, true,
						     __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE))
		;
	spin_unlock(&idle_pop_lock);
	if (stack)
		__atomic_fetch_sub(&nr_idle, 1, __ATOMIC_RELAXED);
	return stack;
}

static bool idle_free_one(void)
{
	struct lkl_task_stack *stack = idle_pop();

	if (!stack)
		return false;
	vfree((void *)stack->base);
	kfree(stack);
	return true;
}

int lkl_task_stack_get(struct lkl_task_stack **out)
{
	struct lkl_task_stack *stack;

	*out = NULL;
	if (!lkl_ops->thread_create_on)
		return 0;
	stack = idle_pop();
	if (!stack) {
		stack = kmalloc(sizeof(*stack), GFP_KERNEL);
		if (!stack)
			return -ENOMEM;
		stack->base = (unsigned long)__vmalloc(LKL_TASK_STACK_SIZE, GFP_KERNEL);
		if (!stack->base) {
			kfree(stack);
			return -ENOMEM;
		}
		stack->size = LKL_TASK_STACK_SIZE;
		stack->put = lkl_task_stack_put;
	}
	stack->next = NULL;
	*out = stack;
	return 0;
}

static void idle_trim(struct work_struct *work)
{
	while (idle_count() > IDLE_KEEP && idle_free_one())
		cond_resched();
}
static DECLARE_DELAYED_WORK(idle_trim_work, idle_trim);

void lkl_task_stack_trim(void)
{
	if (idle_count() > IDLE_KEEP)
		schedule_delayed_work(&idle_trim_work, HZ);
}

static unsigned long idle_shrink_count(struct shrinker *shrinker, struct shrink_control *sc)
{
	return idle_count() * STACK_PAGES ?: SHRINK_EMPTY;
}

static unsigned long idle_shrink_scan(struct shrinker *shrinker, struct shrink_control *sc)
{
	unsigned long freed = 0;

	while (freed < sc->nr_to_scan && idle_free_one())
		freed += STACK_PAGES;
	return freed ?: SHRINK_STOP;
}

static int __init task_stack_init(void)
{
	struct shrinker *shrinker = shrinker_alloc(0, "lkl-task-stack");

	if (!shrinker)
		return -ENOMEM;
	shrinker->count_objects = idle_shrink_count;
	shrinker->scan_objects = idle_shrink_scan;
	shrinker->batch = STACK_PAGES;
	shrinker_register(shrinker);
	return 0;
}
core_initcall(task_stack_init);
