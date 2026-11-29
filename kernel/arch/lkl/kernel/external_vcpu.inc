/* SPDX-License-Identifier: GPL-2.0 */
/*
 * external_vcpu.inc - the host CPU view of the guest: the core's registered ops (host CPU of the caller, native-thread affinity) and the owner lookup of a task.
 * Included by external_tasks.c (it walks `external_tasks`); the guest-visible side is kernel/vcpu.c.
 */
#include <asm/vcpu.h>

static const struct lkl_ext_user_cpu_ops *lkl_vcpu_ops;

int lkl_ext_user_register_cpu_ops(const struct lkl_ext_user_cpu_ops *ops)
{
	/* BOOT thread, no CPU lease: a compiler store (KPI 'Host-called Linux helpers') */
	__atomic_store_n(&lkl_vcpu_ops, ops, __ATOMIC_RELEASE);
	return 0;
}

unsigned int lkl_vcpu_host_cpu(void)
{
	const struct lkl_ext_user_cpu_ops *ops = __atomic_load_n(&lkl_vcpu_ops, __ATOMIC_ACQUIRE);

	return ops && ops->host_cpu ? ops->host_cpu() : 0;
}

/* CPU lease held.  -ENOSYS: nothing to apply to (no host op, or the task has no native thread: a kernel thread). */
int lkl_vcpu_apply_affinity(struct task_struct *p, u64 mask)
{
	const struct lkl_ext_user_cpu_ops *ops = __atomic_load_n(&lkl_vcpu_ops, __ATOMIC_ACQUIRE);
	struct lkl_external_task *handle;
	lkl_thread_t owner = 0;
	unsigned long flags;

	if (!ops || !ops->set_affinity)
		return -ENOSYS;
#ifdef CONFIG_LKL_SMP
	if (!ops->owner_tid)
		return -ENOSYS;
#endif
	external_registry_lock_irqsave(flags);
	list_for_each_entry(handle, &external_tasks, list) {
		if (handle->task == p) {
			owner = READ_ONCE(handle->owner);
#ifdef CONFIG_LKL_SMP
			owner = ops->owner_tid(owner);
#endif
			break;
		}
	}
	external_registry_unlock_irqrestore(flags);
	if (!owner)
		return -ENOSYS;
	return ops->set_affinity(owner, mask);
}
