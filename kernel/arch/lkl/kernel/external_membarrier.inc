/* SPDX-License-Identifier: GPL-2.0 */
/*
 * external_membarrier.inc - the host barrier behind membarrier(2).  Included by external_tasks.c; see struct lkl_ext_user_membarrier_ops (asm/ext_user.h) and the overlay
 * kernel/sched/membarrier.c.
 */
#include <asm/cpu.h>

static const struct lkl_ext_user_membarrier_ops *lkl_membarrier_ops;

int lkl_ext_user_register_membarrier_ops(const struct lkl_ext_user_membarrier_ops *ops)
{
	/* BOOT thread, no CPU lease: a compiler store (kernel atomics flip the global irqs_enabled; KPI 'Host-called Linux helpers') */
	__atomic_store_n(&lkl_membarrier_ops, ops, __ATOMIC_RELEASE);
	return 0;
}

bool lkl_host_membarrier_available(void)
{
	const struct lkl_ext_user_membarrier_ops *ops = __atomic_load_n(&lkl_membarrier_ops, __ATOMIC_ACQUIRE);

	return ops && ops->host_barrier;
}

void lkl_host_membarrier(void)
{
	const struct lkl_ext_user_membarrier_ops *ops = __atomic_load_n(&lkl_membarrier_ops, __ATOMIC_ACQUIRE);

	if (ops && ops->host_barrier)
		ops->host_barrier();
}
