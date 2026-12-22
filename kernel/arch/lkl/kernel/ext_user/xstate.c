// SPDX-License-Identifier: GPL-2.0
/*
 * Lifetime of the per-task XSAVE image (thread_struct.xstate).
 *
 * It is its own allocation: embedded in task_struct (16 KiB for the largest image the transport allows) it made every
 * fork and thread creation need 32 KiB of contiguous memory, and the guest OOM-killed for it under fragmentation.
 *
 * Its size is this CPU's standard-format XSAVE size, read the way the host transport reads it (core/proc/proc_xstate.c
 * probe()): xstate_ops.get writes that many bytes.  kvzalloc: an image of up to a page comes from a kmalloc cache
 * (order-0 fallback), a larger one (AMX) may fall back to vmalloc.
 */
#include <linux/cache.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/slab.h>

#include "xstate.h"

/* Room for the 512-byte legacy area and the XSAVE header, the image exec builds. */
#define LKL_XSTATE_MIN_CAPACITY 576U

unsigned int lkl_xstate_capacity __ro_after_init;

static unsigned int __init lkl_xstate_host_size(void)
{
	u32 a, b, c, d;

	asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(1), "2"(0));
	if (!(c & BIT(27)))		/* no OSXSAVE: the 512-byte FXSAVE image */
		return 512;
	asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(0xd), "2"(0));
	return b;			/* save size of the features XCR0 enables */
}

/* fork_init(): the allocator is up and only the static init_task exists, which never runs user code. */
void __init arch_task_cache_init(void)
{
	lkl_xstate_capacity = clamp(lkl_xstate_host_size(), LKL_XSTATE_MIN_CAPACITY,
				    LKL_EXT_USER_XSAVE_MAX_SIZE);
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
}
