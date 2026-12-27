/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_SYSCALL_H
#define _ASM_LKL_SYSCALL_H

#include <linux/err.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <uapi/linux/audit.h>
#include <asm/external_tasks.h>
#include <asm/ptrace.h>
#include <asm/lkl_x64_unistd.h>

typedef long (*lkl_x64_syscall_fn)(unsigned long, unsigned long,
				  unsigned long, unsigned long,
				  unsigned long, unsigned long);

#ifdef CONFIG_FTRACE_SYSCALLS
#define NR_syscalls __NR_lkl_x64_syscalls
extern const lkl_x64_syscall_fn sys_call_table[NR_syscalls];

#define ARCH_HAS_SYSCALL_MATCH_SYM_NAME
static inline bool arch_syscall_match_sym_name(const char *sym, const char *name)
{
	/* Kallsyms can choose the alias or the implementation at the same PC. */
	if (!strncmp(sym, "__se_", 5))
		sym += 5;
	else if (!strncmp(sym, "lkl_x64_", 8))
		return !strcmp(sym + 8, name + 4);
	else if (!strncmp(sym, "lkl_sys_", 8))
		sym += 4;
	return !strcmp(sym, name);
}

/*
 * A named event's number and argument metadata describe x86-64 only.
 * The raw events retain the numeric syscall and the actual ABI arguments.
 */
#ifdef CONFIG_COMPAT
#define ARCH_TRACE_IGNORE_COMPAT_SYSCALLS
static inline bool arch_trace_is_compat_syscall(struct pt_regs *regs)
{
	return current->thread.ia32_syscall;
}
#endif
#endif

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

/* The i386 vDSO's sigreturn is the kernel's own code: syscall user dispatch lets it through (arch/x86/entry/vdso/vma.c). */
bool arch_syscall_is_vdso_sigreturn(struct pt_regs *regs);

#endif /* _ASM_LKL_SYSCALL_H */
