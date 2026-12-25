// SPDX-License-Identifier: GPL-2.0
/*
 * Lifetime of the per-task XSAVE image (thread_struct.xstate).
 *
 * It is its own allocation: embedded in task_struct (16 KiB for the largest image the transport allows) it made every
 * fork and thread creation need 32 KiB of contiguous memory, and the guest OOM-killed for it under fragmentation.
 *
 * Its size is the host's own figure (lkl_host_operations.xstate_size), the number of bytes its xstate_ops.get writes:
 * the kernel does not ask the CPU itself, so the buffer and the writes into it cannot disagree.  kvzalloc: an image of
 * up to a page comes from a kmalloc cache (order-0 fallback), a larger one (AMX) may fall back to vmalloc.
 */
#include <linux/cache.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <asm/host_ops.h>
#include <asm/task_stack.h>

#include "xstate.h"

/* Room for the 512-byte legacy area and the XSAVE header, the image exec builds. */
#define LKL_XSTATE_MIN_CAPACITY 576U

unsigned int lkl_xstate_capacity __ro_after_init;

/* fork_init(): the allocator is up and only the static init_task exists, which never runs user code. */
void __init arch_task_cache_init(void)
{
	unsigned int image = lkl_ops->xstate_size ? lkl_ops->xstate_size() : LKL_EXT_USER_XSAVE_MAX_SIZE;

	if (image < 512 || image > LKL_EXT_USER_XSAVE_MAX_SIZE) {
		/* No console is registered yet: printk, and so panic()'s message, would never leave the guest. */
		lkl_host_report("lkl: cannot start: the host's XSAVE image is %u bytes, a task's buffer holds 512..%u\n",
				image, LKL_EXT_USER_XSAVE_MAX_SIZE);
		panic("lkl: XSAVE image size");
	}
	lkl_xstate_capacity = max(image, LKL_XSTATE_MIN_CAPACITY);
	lkl_ptrace_set_xstate_size(lkl_xstate_capacity);
	pr_info("lkl: task_struct %zu bytes, XSAVE image %u bytes allocated apart\n",
		sizeof(struct task_struct), lkl_xstate_capacity);
}

int arch_dup_task_struct(struct task_struct *dst, struct task_struct *src)
{
	*dst = *src;
	/* copy_thread() gives the child its own; a fork that fails before that must free nothing. */
	dst->thread.xstate = NULL;
	return 0;
}

int lkl_xstate_alloc(struct task_struct *task)
{
	task->thread.xstate = kvzalloc(struct_size(task->thread.xstate, data, lkl_xstate_capacity),
				       GFP_KERNEL_ACCOUNT);
	return task->thread.xstate ? 0 : -ENOMEM;
}

/* free_task(): the image lives exactly as long as the task_struct (ptrace and coredump hold task references). */
void arch_release_task_struct(struct task_struct *task)
{
	kvfree(task->thread.xstate);
	lkl_task_stack_trim();
}
