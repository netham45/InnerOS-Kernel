/*
 * Test-only witness, not a replacement setjmp/longjmp implementation.
 * rdi: actual struct lkl_host_jb; rsi: six expected register values;
 * rdx: result words (iface_jmp_result_word in iface_jmp.c); ecx: jump value.
 *
 * The original host_jmp.S does not touch r8-r10.  Use those caller-saved
 * registers for witness bookkeeping, independently of every register under
 * test.  There are no other callees.  In particular, recover the native rsp
 * before accessing the stack even if the observed longjmp rsp is wrong.
 * The caller's six callee-saved registers and original frame are always
 * restored before this witness returns.  No per-thread state is changed.
 */
	.text
	.globl	iface_jmp_witness
	.type	iface_jmp_witness, @function
iface_jmp_witness:
	pushq	%rbx
	pushq	%rbp
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	subq	$8, %rsp		/* Align both original-assembly calls. */
	movl	%ecx, (%rsp)
	movq	%rdx, %r8
	movq	%rsi, %r9
	movq	%rsp, %r10
	movq	%rsp, 32(%r8)		/* EXPECTED_RSP */
	leaq	.Liface_jmp_resume(%rip), %rax
	movq	%rax, 48(%r8)		/* EXPECTED_RIP */

	movq	0(%r9), %rbx
	movq	8(%r9), %rbp
	movq	16(%r9), %r12
	movq	24(%r9), %r13
	movq	32(%r9), %r14
	movq	40(%r9), %r15
	call	host_setjmp
.Liface_jmp_resume:
	movq	%rsp, 40(%r8)		/* OBSERVED_RSP, before recovery */
	movq	%r10, %rsp
	incq	16(%r8)			/* VISITS */
	cmpq	$1, 16(%r8)
	je	.Liface_jmp_initial

	movslq	%eax, %rax
	movq	%rax, 8(%r8)		/* RESUMED */
	xorl	%ecx, %ecx
	cmpq	0(%r9), %rbx
	je	1f
	orl	$1, %ecx
1:
	cmpq	8(%r9), %rbp
	je	2f
	orl	$2, %ecx
2:
	cmpq	16(%r9), %r12
	je	3f
	orl	$4, %ecx
3:
	cmpq	24(%r9), %r13
	je	4f
	orl	$8, %ecx
4:
	cmpq	32(%r9), %r14
	je	5f
	orl	$16, %ecx
5:
	cmpq	40(%r9), %r15
	je	6f
	orl	$32, %ecx
6:
	movq	%rcx, 24(%r8)		/* BAD_REGS */
	jmp	.Liface_jmp_done

.Liface_jmp_initial:
	movslq	%eax, %rax
	movq	%rax, 0(%r8)		/* INITIAL */
	testl	%eax, %eax
	jnz	.Liface_jmp_done		/* Bad initial return cannot loop. */
	xorl	%ebx, %ebx
	xorl	%ebp, %ebp
	xorl	%r12d, %r12d
	xorl	%r13d, %r13d
	xorl	%r14d, %r14d
	xorl	%r15d, %r15d
	movl	(%rsp), %esi
	subq	$32, %rsp		/* Restoration must discard this frame. */
	call	host_longjmp
	movq	%r10, %rsp
	movq	$1, 56(%r8)		/* RETURNED: forbidden normal return. */

.Liface_jmp_done:
	addq	$8, %rsp
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbp
	popq	%rbx
	ret
	.size	iface_jmp_witness, .-iface_jmp_witness

	.section .note.GNU-stack, "", @progbits
