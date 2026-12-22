#ifndef _ASM_LKL_HOST_OPS_H
#define _ASM_LKL_HOST_OPS_H

#include "irq.h"
#include <uapi/asm/host_ops.h>

extern struct lkl_host_operations *lkl_ops;
#ifdef CONFIG_LKL_SMP
extern struct lkl_smp_host_operations lkl_smp_ops;
#endif

static inline void lkl_sched_profile_event(
	enum lkl_sched_profile_reason reason)
{
	if (lkl_ops->sched_profile_event)
		lkl_ops->sched_profile_event(reason);
}

#define lkl_puts(text) lkl_ops->print(text, strlen(text))

/* A diagnostic for the host's log, whatever the guest's console state (console.c): before a console is registered printk only buffers, and a panic there loses it. */
__printf(1, 2) void lkl_host_report(const char *fmt, ...);

#endif
