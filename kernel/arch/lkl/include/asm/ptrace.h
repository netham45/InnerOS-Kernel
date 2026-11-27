/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_PTRACE_H
#define _ASM_LKL_PTRACE_H

#include <linux/errno.h>
#include <linux/types.h>

struct task_struct;

/* Native x86-64 ordering, matching arch/x86/include/asm/ptrace.h. */
struct pt_regs {
	unsigned long r15;
	unsigned long r14;
	unsigned long r13;
	unsigned long r12;
	unsigned long bp;
	unsigned long bx;
	unsigned long r11;
	unsigned long r10;
	unsigned long r9;
	unsigned long r8;
	unsigned long ax;
	unsigned long cx;
	unsigned long dx;
	unsigned long si;
	unsigned long di;
	unsigned long orig_ax;
	unsigned long ip;
	unsigned long cs;
	unsigned long flags;
	unsigned long sp;
	unsigned long ss;
};

static inline int user_mode(const struct pt_regs *regs)
{
	return (regs->cs & 3) == 3;
}

#define kernel_mode(regs) (!user_mode(regs))
#define profile_pc(regs) ((regs)->ip)
#define instruction_pointer(regs) ((regs)->ip)
#define instruction_pointer_set(regs, value) ((regs)->ip = (value))
#define user_stack_pointer(regs) ((regs)->sp)
#define kernel_stack_pointer(regs) ((regs)->sp)
#define regs_return_value(regs) ((regs)->ax)
#define regs_set_return_value(regs, value) ((regs)->ax = (value))

/* PTRACE_SINGLESTEP: TF in the user register image; the native #DB arrives as a hardware SIGTRAP (T_TRCTRAP) and takes the ordinary fault route to Linux
 * (kernel/arch/lkl/kernel/ext_user/ptrace.c, docs/KERNEL_LKL_SEGMENT_ABI.md). */
#define arch_has_single_step()	(1)
extern void user_enable_single_step(struct task_struct *);
extern void user_disable_single_step(struct task_struct *);

/* x86 request numbers that uapi/linux/ptrace.h leaves to the architecture. */
#ifndef PTRACE_GETREGS
#define PTRACE_GETREGS		12
#define PTRACE_SETREGS		13
#define PTRACE_GETFPREGS	14
#define PTRACE_SETFPREGS	15
#define PTRACE_GETFPXREGS	18
#define PTRACE_SETFPXREGS	19
#define PTRACE_GET_THREAD_AREA	25
#define PTRACE_SET_THREAD_AREA	26
#define PTRACE_ARCH_PRCTL	30
#endif

#endif /* _ASM_LKL_PTRACE_H */
