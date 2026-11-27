/*
 * host_jmp.S - setjmp/longjmp for the in-kernel host layer.
 *
 * Saves only the SysV callee-saved integer registers + rsp + return address
 * (struct lkl_host_jb, 8 words).  No x87/SSE state, no signal mask, no
 * shadow-stack handling: the kernel never enables CET shadow stacks for these
 * threads, and the jump is always taken on the thread that made it.
 */
	.text

	.globl	host_setjmp
	.type	host_setjmp, @function
host_setjmp:
	movq	%rbx, 0(%rdi)
	movq	%rbp, 8(%rdi)
	movq	%r12, 16(%rdi)
	movq	%r13, 24(%rdi)
	movq	%r14, 32(%rdi)
	movq	%r15, 40(%rdi)
	leaq	8(%rsp), %rdx		/* rsp as it will be after our ret */
	movq	%rdx, 48(%rdi)
	movq	(%rsp), %rdx		/* return address */
	movq	%rdx, 56(%rdi)
	xorl	%eax, %eax
	ret
	.size	host_setjmp, .-host_setjmp

	.globl	host_longjmp
	.type	host_longjmp, @function
host_longjmp:
	movl	%esi, %eax
	testl	%eax, %eax
	jnz	1f
	incl	%eax			/* val 0 -> 1: setjmp must see non-zero */
1:
	movq	0(%rdi), %rbx
	movq	8(%rdi), %rbp
	movq	16(%rdi), %r12
	movq	24(%rdi), %r13
	movq	32(%rdi), %r14
	movq	40(%rdi), %r15
	movq	56(%rdi), %rdx		/* the target BEFORE the stack switch: after it an interrupt pushes its frame below rsp, i.e. over the jump buffer (it lives in the frame being abandoned) */
	movq	48(%rdi), %rsp
	jmp	*%rdx
	.size	host_longjmp, .-host_longjmp

	.section .note.GNU-stack, "", @progbits
