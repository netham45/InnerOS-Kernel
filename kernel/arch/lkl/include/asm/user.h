/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_USER_H
#define _ASM_LKL_USER_H

#include <linux/types.h>

/* x86-64 user ABI register image (PTRACE_GETREGS, NT_PRSTATUS). */
struct user_regs_struct {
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
	unsigned long fs_base;
	unsigned long gs_base;
	unsigned long ds;
	unsigned long es;
	unsigned long fs;
	unsigned long gs;
};

/* FXSAVE image: the first 512 bytes of the XSAVE area (PTRACE_GETFPREGS). */
struct user_i387_struct {
	unsigned char bytes[512];
};

/* struct user offset of u_debugreg[8] on x86-64 (PTRACE_PEEKUSR/POKEUSR). */
#define LKL_USER_DEBUGREG_OFFSET	848
#define LKL_USER_DEBUGREG_BYTES		(8 * sizeof(unsigned long))

#endif /* _ASM_LKL_USER_H */
