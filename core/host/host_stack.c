/*
 * host_stack.c - the stacks of Linux's threads (plan 4.4).
 *
 * Every thread that runs Linux code of a task does so on a stack of guest memory: struct lkl_task_stack (asm/host_ops.h), allocated by Linux where the task is created
 * (kernel/arch/lkl/kernel/task_stack.c) and handed over with the thread: thread_create_on() for a kernel thread, lkl_external_task_take_stack() for a user task.  The page below
 * it is unmapped, so an overflow faults.  Nothing of it comes from the host's own memory, and the host never waits for one: what is here is the switch onto such a stack, the
 * account of the ones in use (the guest's RAM is not released under a thread) and the watermark.
 *
 * lkl_call_on_stack() (core/entry/fault.c) switches onto [base, base+size) and the vector dispatcher reports it to thread_stack() via lkl_host_stack_set().
 *
 * Watermark (K1 measurement): with LKL_HOST_CFG_STACK_PAINT a user task's stack is painted when it is taken; lkl_host_stack_free() folds the deepest use into the task-stack
 * high water before the stack goes back.
 */
#include "host_internal.h"
#include "host_ops_decl.h"
#include "host_life.h"

/* int lkl_call_on_stack(void *top, int (*fn)(void *), void *arg): run fn(arg) with rsp at top (16-byte aligned down) and return its result on the caller's stack. */
__asm__(
    "	.pushsection .text\n"
    "	.globl	lkl_call_on_stack\n"
    "	.hidden	lkl_call_on_stack\n"
    "	.type	lkl_call_on_stack, @function\n"
    "lkl_call_on_stack:\n"
    "	pushq	%rbp\n"
    "	movq	%rsp, %rbp\n"
    "	andq	$-16, %rdi\n"
    "	movq	%rdi, %rsp\n"
    "	movq	%rdx, %rdi\n"
    "	call	*%rsi\n"
    "	movq	%rbp, %rsp\n"
    "	popq	%rbp\n"
    "	ret\n"
    "	.size	lkl_call_on_stack, .-lkl_call_on_stack\n"
    "	.popsection\n");

static unsigned long hw_task_max;
static u32 nlive;                       /* stacks of user tasks taken and not yet given back */
static u32 nkthread;                    /* stacks of kernel threads, likewise */
static u64 nstk_created, nstk_destroyed;    /* HL1 (host_life.h): cumulative handouts / returns, never reset */
static u32 abandoned;                  /* lkl_host_stack_abandon(): the proc layer proved no endpoint can use a handed-out stack, so the count is leaked accounting and no longer blocks host_fini */

u32
host_stack_live(void)
{
    return H_LOAD(&abandoned) ? 0 : H_LOAD(&nlive);
}

int
host_stack_busy(void)
{
    return H_LOAD(&nkthread) != 0 || host_stack_live() != 0;
}

void
host_stack_life(lkl_u64 *created, lkl_u64 *destroyed)
{
    *destroyed = H_LOAD(&nstk_destroyed);
    *created = H_LOAD(&nstk_created);
}

/* HALT/teardown only (core/entry/boot.c, after lkl_proc_fini returned 0 and before the guest's RAM is released): forget the stacks still counted as handed out.  Their memory goes with the
 * guest's RAM; nobody can free one later, because lkl_proc_fini proved that no endpoint that could hold it exists.  Returns how many were forgotten. */
u32
lkl_host_stack_abandon(void)
{
    u32 n = H_LOAD(&nlive);

    H_STORE(&abandoned, 1);
    return n;
}

void
host_stack_init(void)
{
    H_STORE(&nlive, 0);
    H_STORE(&nkthread, 0);
    H_STORE(&abandoned, 0);
    H_STORE(&hw_task_max, 0);
}

/* A kernel thread's stack is the host's from here to host_stack_kthread_give(). */
void
host_stack_kthread_take(void)
{
    H_ADD(&nkthread, 1);
}

/* From a thread that no longer runs on it, or for one that never did.  The count goes last: put() writes to the guest's RAM. */
void
host_stack_kthread_give(struct lkl_task_stack *s)
{
    s->put(s);
    H_SUB(&nkthread, 1);
}

void
lkl_host_stack_take(const struct lkl_task_stack *s)
{
    H_ADD(&nlive, 1);
    H_ADD(&nstk_created, 1);
    if (host_cfg.flags & LKL_HOST_CFG_STACK_PAINT)
        lkl_host_stack_paint((void *)s->base, s->size);
}

static void
hw_note(unsigned long used)
{
    unsigned long cur = H_LOAD(&hw_task_max);

    while (used > cur)
        if (__atomic_compare_exchange_n(&hw_task_max, &cur, used, 0, __ATOMIC_SEQ_CST,
                                        __ATOMIC_SEQ_CST))
            break;
}

void
lkl_host_stack_note(const struct lkl_task_stack *s)
{
    if (host_cfg.flags & LKL_HOST_CFG_STACK_PAINT)
        hw_note(s->size - lkl_host_stack_untouched((const void *)s->base, s->size));
}

void
lkl_host_stack_free(struct lkl_task_stack *s)
{
    lkl_host_stack_note(s);
    s->put(s);
    H_ADD(&nstk_destroyed, 1);
    H_SUB(&nlive, 1);
}

unsigned long
lkl_host_task_stack_high_water(unsigned long *stack_bytes)
{
    if (stack_bytes != NULL)
        *stack_bytes = LKL_TASK_STACK_SIZE;
    return H_LOAD(&hw_task_max);
}
