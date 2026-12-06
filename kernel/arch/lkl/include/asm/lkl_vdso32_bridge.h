/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_VDSO32_BRIDGE_H
#define _ASM_LKL_VDSO32_BRIDGE_H

/* Offsets from __kernel_vsyscall, shared with vdso32.S. */
#define LKL_VDSO32_RETURN       2
#define LKL_VDSO32_FARCALL      3
#define LKL_VDSO32_CS_IMMEDIATE 5
#define LKL_VDSO32_LONG        48
#define LKL_VDSO32_SYSCALL     51
#define LKL_VDSO32_LRET        53
#define LKL_VDSO32_STACK       20 /* near pointer, saved ecx, far return frame */

/* Offsets of the int80 instructions from the respective restorer symbols. */
#define LKL_VDSO32_SIGRETURN_INT      6
#define LKL_VDSO32_RT_SIGRETURN_INT   5

#endif
