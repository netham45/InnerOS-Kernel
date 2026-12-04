/* SPDX-License-Identifier: GPL-2.0 */
#include <asm/lkl_vdso32_bridge.h>
.code32
.section .text
.globl __kernel_vsyscall
.type __kernel_vsyscall,@function
__kernel_vsyscall:
	.globl __lkl_vdso32_syscall
	.hidden __lkl_vdso32_syscall
__lkl_vdso32_syscall:
	/* BOOT can replace this int80 with a two-byte jump to the far call.
	 * Linux restarts by backing EIP up from the following ret. */
	int $0x80
	.org __kernel_vsyscall + LKL_VDSO32_RETURN
	ret
	.org __kernel_vsyscall + LKL_VDSO32_FARCALL, 0x90
	pushl %ecx
	.byte 0x68			/* push imm32: native CS (patched at boot) */
	.org __kernel_vsyscall + LKL_VDSO32_CS_IMMEDIATE
	.long 0
	call 1f
1:	movl (%esp), %ecx
	leal .Llong-1b(%ecx), %ecx
	movl %ecx, (%esp)
	movl 8(%esp), %ecx
	lcall *(%esp)
	leal 12(%esp), %esp
	ret

	.org __kernel_vsyscall + LKL_VDSO32_LONG, 0x90
	.code64
.Llong:
	movl %ecx, %r10d		/* SYSCALL clobbers RCX; FreeBSD saves R10 */
	.org __kernel_vsyscall + LKL_VDSO32_SYSCALL
	syscall
	.org __kernel_vsyscall + LKL_VDSO32_LRET
	lretl				/* 32-bit offset and selector from lcall */
	.code32
.size __kernel_vsyscall,.-__kernel_vsyscall
.globl __kernel_sigreturn
.type __kernel_sigreturn,@function
__kernel_sigreturn:
	popl %eax
	movl $119,%eax
	.org __kernel_sigreturn + LKL_VDSO32_SIGRETURN_INT
	int $0x80
.size __kernel_sigreturn,.-__kernel_sigreturn
.globl __kernel_rt_sigreturn
.type __kernel_rt_sigreturn,@function
__kernel_rt_sigreturn:
	movl $173,%eax
	.org __kernel_rt_sigreturn + LKL_VDSO32_RT_SIGRETURN_INT
	int $0x80
.size __kernel_rt_sigreturn,.-__kernel_rt_sigreturn
.section .note.GNU-stack,"",@progbits
