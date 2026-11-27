/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_SYSCALL_H
#define _ASM_LKL_SYSCALL_H

#include <linux/err.h>
#include <linux/sched.h>
#include <uapi/linux/audit.h>
#include <asm/external_tasks.h>
#include <asm/ptrace.h>

static inline bool lkl_regs_are_external_user(struct task_struct *task,
					       struct pt_regs *regs)
{
	return task && task->thread.ext_user_active &&
		regs == task_pt_regs(task);
}

static inline int syscall_get_nr(struct task_struct *task, struct pt_regs *regs)
{
	return lkl_regs_are_external_user(task, regs) ? (int)regs->orig_ax :
		(int)lkl_external_syscall_get_nr();
}

static inline void syscall_rollback(struct task_struct *task,
			    struct pt_regs *regs)
{
	if (lkl_regs_are_external_user(task, regs))
		regs->ax = regs->orig_ax;
}

static inline long syscall_get_error(struct task_struct *task,
			     struct pt_regs *regs)
{
	long result = lkl_regs_are_external_user(task, regs) ? regs->ax :
		lkl_external_syscall_get_result();
	if (task->thread.ia32_syscall)
		result = (s32)result;

	return IS_ERR_VALUE(result) ? result : 0;
}

static inline long syscall_get_return_value(struct task_struct *task,
				    struct pt_regs *regs)
{
	return lkl_regs_are_external_user(task, regs) ? regs->ax :
		lkl_external_syscall_get_result();
}

static inline void syscall_set_return_value(struct task_struct *task,
				    struct pt_regs *regs,
				    int error, long value)
{
	if (lkl_regs_are_external_user(task, regs))
		regs->ax = error ? error : value;
	else
		lkl_external_syscall_set_result(error, value);
}

static inline void syscall_get_arguments(struct task_struct *task,
				 struct pt_regs *regs,
				 unsigned long *args)
{
	if (!lkl_regs_are_external_user(task, regs)) {
		lkl_external_syscall_get_arguments(args);
		return;
	}
	if (task->thread.ia32_syscall) {
		args[0] = (u32)regs->bx;
		args[1] = (u32)regs->cx;
		args[2] = (u32)regs->dx;
		args[3] = (u32)regs->si;
		args[4] = (u32)regs->di;
		args[5] = (u32)regs->bp;
		return;
	}
	args[0] = regs->di;
	args[1] = regs->si;
	args[2] = regs->dx;
	args[3] = regs->r10;
	args[4] = regs->r8;
	args[5] = regs->r9;
}

static inline void syscall_set_arguments(struct task_struct *task,
				 struct pt_regs *regs,
				 const unsigned long *args)
{
	if (!lkl_regs_are_external_user(task, regs))
		return;
	if (task->thread.ia32_syscall) {
		regs->bx = (u32)args[0];
		regs->cx = (u32)args[1];
		regs->dx = (u32)args[2];
		regs->si = (u32)args[3];
		regs->di = (u32)args[4];
		regs->bp = (u32)args[5];
		return;
	}
	regs->di = args[0];
	regs->si = args[1];
	regs->dx = args[2];
	regs->r10 = args[3];
	regs->r8 = args[4];
	regs->r9 = args[5];
}

static inline int syscall_get_arch(struct task_struct *task)
{
	return task->thread.ia32_syscall ? AUDIT_ARCH_I386 : AUDIT_ARCH_X86_64;
}

#endif /* _ASM_LKL_SYSCALL_H */
