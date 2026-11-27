// SPDX-License-Identifier: GPL-2.0
/*
 * vcpu.c - the CPU count the guest reports (asm/vcpu.h), sched_{get,set}affinity and getcpu over it.
 *
 * Linux is one CPU (!SMP, one lease); the guest's native threads run on the host's N CPUs in parallel.  N comes from the kernel command line (`lkl_vcpus=N`, set by the core
 * from mp_ncpus, 1 with --one-host-cpu).  Affinity is a per-task N-bit mask (thread.vcpu_mask, 0 = all): getaffinity reports it, setaffinity validates it, stores it and
 * confines the native thread through the core's optional host op (FreeBSD cpuset_setthread); without that op it is recorded and not enforced.
 */
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <asm/vcpu.h>
#include <asm/cpu.h>

static unsigned int lkl_vcpus = 1;

static int __init lkl_vcpus_setup(char *str)
{
	unsigned int n;

	if (kstrtouint(str, 10, &n) || n < 1)
		return 0;
	lkl_vcpus = min_t(unsigned int, n, LKL_VCPU_MAX);
	return 0;
}
early_param("lkl_vcpus", lkl_vcpus_setup);

unsigned int lkl_vcpu_count(void)
{
	return lkl_vcpus;
}

u64 lkl_vcpu_all_mask(void)
{
	return lkl_vcpus >= 64 ? ~0ULL : (1ULL << lkl_vcpus) - 1;
}

unsigned int lkl_vcpu_current(void)
{
	unsigned int cpu = lkl_vcpu_host_cpu();

	return cpu < lkl_vcpus ? cpu : cpu % lkl_vcpus;
}

u64 lkl_vcpu_task_mask(struct task_struct *p)
{
	u64 all = lkl_vcpu_all_mask(), m = READ_ONCE(p->thread.vcpu_mask) & all;

	return m ? m : all;
}

static long lkl_vcpu_getaffinity(pid_t pid, u64 *mask)
{
	struct task_struct *p;

	rcu_read_lock();
	p = pid ? find_task_by_vpid(pid) : current;
	if (!p) {
		rcu_read_unlock();
		return -ESRCH;
	}
	*mask = lkl_vcpu_task_mask(p);
	rcu_read_unlock();
	return 0;
}

/* Linux's rule: the caller's own thread group, a task whose euid/uid is the caller's euid, or CAP_SYS_NICE. */
static bool lkl_vcpu_may_set(struct task_struct *p)
{
	const struct cred *cred = current_cred(), *tcred;
	bool ok;

	if (same_thread_group(p, current))
		return true;
	rcu_read_lock();
	tcred = __task_cred(p);
	ok = uid_eq(cred->euid, tcred->euid) || uid_eq(cred->euid, tcred->uid);	/* kernel/sched/syscalls.c check_same_owner() */
	rcu_read_unlock();
	return ok || ns_capable(tcred->user_ns, CAP_SYS_NICE);
}

static long lkl_vcpu_setaffinity(pid_t pid, u64 mask)
{
	struct task_struct *p;
	u64 all = lkl_vcpu_all_mask();
	long ret;

	mask &= all;
	if (!mask)
		return -EINVAL;
	rcu_read_lock();
	p = pid ? find_task_by_vpid(pid) : current;
	if (p)
		get_task_struct(p);
	rcu_read_unlock();
	if (!p)
		return -ESRCH;
	if (!lkl_vcpu_may_set(p)) {
		put_task_struct(p);
		return -EPERM;
	}
	/* kernel threads and tasks without a native thread have nothing to confine: record only */
	ret = lkl_vcpu_apply_affinity(p, mask);
	if (ret == -ENOSYS)
		ret = 0;
	if (!ret)
		WRITE_ONCE(p->thread.vcpu_mask, mask == all ? 0 : mask);
	put_task_struct(p);
	return ret;
}

/* ---- native (64-bit unsigned long bitmap) ---- */
asmlinkage long lkl_sys_sched_getaffinity(pid_t pid, unsigned int len, unsigned long __user *user_mask_ptr)
{
	u64 mask;
	long ret;

	if ((len * BITS_PER_BYTE) < lkl_vcpus)
		return -EINVAL;
	if (len & (sizeof(unsigned long) - 1))
		return -EINVAL;
	ret = lkl_vcpu_getaffinity(pid, &mask);
	if (ret)
		return ret;
	len = min_t(unsigned int, len, sizeof(u64));
	return copy_to_user(user_mask_ptr, &mask, len) ? -EFAULT : (long)len;
}

asmlinkage long lkl_sys_sched_setaffinity(pid_t pid, unsigned int len, unsigned long __user *user_mask_ptr)
{
	u64 mask = 0;

	if (len > sizeof(u64))
		len = sizeof(u64);
	if (copy_from_user(&mask, user_mask_ptr, len))
		return -EFAULT;
	return lkl_vcpu_setaffinity(pid, mask);
}

/* ---- ia32 (32-bit unsigned long bitmap: the same bits, little endian) ---- */
asmlinkage long lkl_compat_sys_sched_getaffinity(pid_t pid, unsigned int len, unsigned int __user *user_mask_ptr)
{
	u64 mask;
	long ret;

	if ((len * BITS_PER_BYTE) < lkl_vcpus)
		return -EINVAL;
	if (len & (sizeof(unsigned int) - 1))
		return -EINVAL;
	ret = lkl_vcpu_getaffinity(pid, &mask);
	if (ret)
		return ret;
	len = min_t(unsigned int, len, sizeof(u64));
	return copy_to_user(user_mask_ptr, &mask, len) ? -EFAULT : (long)len;
}

asmlinkage long lkl_compat_sys_sched_setaffinity(pid_t pid, unsigned int len, unsigned int __user *user_mask_ptr)
{
	u64 mask = 0;

	if (len & (sizeof(unsigned int) - 1))
		return -EINVAL;
	if (len > sizeof(u64))
		len = sizeof(u64);
	if (copy_from_user(&mask, user_mask_ptr, len))
		return -EFAULT;
	return lkl_vcpu_setaffinity(pid, mask);
}

asmlinkage long lkl_sys_getcpu(unsigned __user *cpup, unsigned __user *nodep, void __user *unused)
{
	int err = 0;

	if (cpup)
		err |= put_user(lkl_vcpu_current(), cpup);
	if (nodep)
		err |= put_user(0, nodep);
	return err ? -EFAULT : 0;
}
