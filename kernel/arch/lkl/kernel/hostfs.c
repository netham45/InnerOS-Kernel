// SPDX-License-Identifier: GPL-2.0
/*
 * The guest's side of the host file tree (fs/innerhostfs) and host program (fs/binfmt_host.c) host ops.  Like host_socket.c: a host call made with the CPU
 * lease held stalls every guest CPU for as long as the host takes, so a sleepable caller on an SMP kernel releases the lease around it (lkl_cpu_hostop_release);
 * a UP kernel has no other CPU to run and keeps it.
 */
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/sched.h>
#include <asm/cpu.h>
#include <asm/cpu_acct.h>
#include <asm/host_ops.h>
#include <asm/hostfs.h>

#ifdef CONFIG_LKL_SMP
#define HOST_PARKED(call) ({							\
	struct lkl_hostop_park __state;						\
	int __result;								\
										\
	if (task_is_running(current) && READ_ONCE(current->thread.ext_user_parked)) \
		might_sleep();							\
	if (!lkl_cpu_hostop_release(&__state)) {				\
		__result = LKL_CPU_HOSTOP(101, call);				\
	} else {								\
		__result = call;						\
		lkl_cpu_hostop_reacquire(&__state);				\
	}									\
	__result; })
#else
#define HOST_PARKED(call) LKL_CPU_HOSTOP(101, call)
#endif

int lkl_host_fs_call(int operation, struct lkl_host_fs_request *request)
{
	if (!lkl_ops->host_fs)
		return -ENODEV;
	return HOST_PARKED(lkl_ops->host_fs(lkl_ops->host_fs_opaque, operation, request));
}
EXPORT_SYMBOL_GPL(lkl_host_fs_call);

int lkl_host_exec_call(int operation, struct lkl_host_exec_request *request)
{
	if (!lkl_ops->host_exec)
		return -ENODEV;
	return HOST_PARKED(lkl_ops->host_exec(lkl_ops->host_fs_opaque, operation, request));
}
EXPORT_SYMBOL_GPL(lkl_host_exec_call);
