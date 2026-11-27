/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_VCPU_H
#define _ASM_LKL_VCPU_H

#include <linux/types.h>
#include <linux/compiler.h>
#include <linux/linkage.h>

/*
 * The CPUs the guest REPORTS.  Linux itself stays a one-CPU kernel (one CPU lease, !SMP: num_online_cpus() == 1 for Linux's own code), but the guest's
 * native threads run in parallel on the host's CPUs; software must see that count (nproc, sched_getaffinity, /sys/devices/system/cpu, /proc/cpuinfo,
 * getcpu), or it picks uniprocessor code paths (CoreCLR, HotSpot, glibc heuristics) that are wrong for threads that really run concurrently.
 * N = the host CPUs the core's native threads may use (the core passes it as `lkl_vcpus=N` on the kernel command line: mp_ncpus, 1 with
 * --one-host-cpu), 1 <= N <= LKL_VCPU_MAX.  Virtual CPU i is host CPU i.
 */
#define LKL_VCPU_MAX 64

unsigned int lkl_vcpu_count(void);
u64 lkl_vcpu_all_mask(void);
/* The virtual CPU the calling thread runs on right now (the host CPU its native thread is on, mapped into 0..N-1); 0 without the host op. */
unsigned int lkl_vcpu_current(void);

/* sched_getaffinity / sched_setaffinity / getcpu for the native and the ia32 syscall tables (kernel/vcpu.c).  Masks are N-bit: bit i = virtual CPU i. */
asmlinkage long lkl_sys_sched_getaffinity(pid_t pid, unsigned int len, unsigned long __user *user_mask_ptr);
asmlinkage long lkl_sys_sched_setaffinity(pid_t pid, unsigned int len, unsigned long __user *user_mask_ptr);
asmlinkage long lkl_sys_getcpu(unsigned __user *cpup, unsigned __user *nodep, void __user *unused);
asmlinkage long lkl_compat_sys_sched_getaffinity(pid_t pid, unsigned int len, unsigned int __user *user_mask_ptr);
asmlinkage long lkl_compat_sys_sched_setaffinity(pid_t pid, unsigned int len, unsigned int __user *user_mask_ptr);

/* external_vcpu.inc: the core's host ops (the caller's host CPU; confining a task's native thread, -ENOSYS = nothing to confine). */
struct task_struct;
unsigned int lkl_vcpu_host_cpu(void);
int lkl_vcpu_apply_affinity(struct task_struct *p, u64 mask);

/* The task's virtual affinity mask (all N CPUs unless sched_setaffinity restricted it). */
u64 lkl_vcpu_task_mask(struct task_struct *p);

#endif
