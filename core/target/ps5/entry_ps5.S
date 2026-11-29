/*
 * entry_ps5.S - the two entry shims the user's loader calls (syscalls 500 and 504) and the FINI entry.
 *
 * Position independent and relocation free: every reference is RIP-relative to a hidden symbol, nothing goes through the
 * GOT, so the code is correct at the loader's base before a single relocation was applied (entry.S rule).
 *
 *   ps5_init(ctx, 0, 0)            validate the module context, return 0 (loader: one shot)
 *   ps5_dispatch(ctx, op, td, uap) op 2 = hello/stage run, op 3 = FINI; results in td_retval[0] (0x408) and [1] (0x410)
 *
 * PS5_CORE_STAGES = 0 (milestone M1): the shims are byte-for-byte the semantics of the user's proven demonstration blob
 * (phase3_hello_blob.S): init returns 0, dispatch(op 2) stores 0x0301060a11 at td+0x408 and returns 0, any other op returns
 * EINVAL; FINI (op 3) stores 0x0301060a1f and returns 0 (nothing ran, nothing to quiesce).  The only stores of the whole image are the ones into td_retval[0].  No C code is reachable.
 *
 * PS5_CORE_STAGES = 1 (M2): op 2 with the loader's core-mode magic in uap[5] enters ps5_stage_main (ps5_stage.c); without
 * the magic (an unpatched loader leaves r9 unspecified) it is the same plain hello as M1.  op 3 enters ps5_fini_main.
 * After a successful FINI the sealed word makes every entry return ENXIO without touching anything else.
 */
#include "ps5_abi.h"

#ifndef PS5_CORE_STAGES
#define PS5_CORE_STAGES 0
#endif

	.text

	.globl	ps5_init
	.hidden	ps5_init
	.type	ps5_init, @function
	.p2align 4
ps5_init:
#if PS5_CORE_STAGES
	testq	%rdi, %rdi
	jz	.Linit_bad
	cmpl	$PS5_CTX_ABI, 0(%rdi)
	jne	.Linit_bad
	cmpl	$PS5_CTX_SIZE, 4(%rdi)
	jb	.Linit_bad
#endif
	xorl	%eax, %eax
	ret
#if PS5_CORE_STAGES
.Linit_bad:
	movl	$22, %eax
	ret
#endif
	.size	ps5_init, .-ps5_init

	.globl	ps5_dispatch
	.hidden	ps5_dispatch
	.type	ps5_dispatch, @function
	.p2align 4
ps5_dispatch:
#if PS5_CORE_STAGES
	/* x86 load-acquire paired with FINI's release. In SMP the C stage/FINI
	 * wrappers recheck after taking exclusive admission; this is only the
	 * fast rejection, also covering the plain, nonmutating hello. */
	cmpl	$0, ps5_sealed(%rip)
	jne	.Ldisp_sealed
#endif
	cmpl	$PS5_OP_HELLO, %esi
	je	.Ldisp_op2
	cmpl	$PS5_OP_FINI, %esi
	je	.Ldisp_fini
	movl	$22, %eax
	ret
.Ldisp_op2:
#if PS5_CORE_STAGES
	movabsq	$PS5_ARG_MAGIC, %rax
	cmpq	%rax, (PS5_UAP_MAGIC * 8)(%rcx)
	jne	.Ldisp_hello
	jmp	ps5_stage_main			/* tail call: (ctx, op, td, uap) already in rdi, esi, rdx, rcx */
.Ldisp_hello:
#endif
	movabsq	$PS5_HELLO_RESULT, %rax
	movq	%rax, PS5_TD_RETVAL0(%rdx)
	xorl	%eax, %eax
	ret
.Ldisp_fini:
#if PS5_CORE_STAGES
	jmp	ps5_fini_main
#else
	movabsq	$PS5_FINI_RESULT, %rax		/* the loader accepts FINI only with this exact value: a bare 0 is not "quiesced" */
	movq	%rax, PS5_TD_RETVAL0(%rdx)
	xorl	%eax, %eax
	ret
#endif
#if PS5_CORE_STAGES
.Ldisp_sealed:
	movl	$6, %eax			/* ENXIO */
	ret
#endif
	.size	ps5_dispatch, .-ps5_dispatch

	.section .note.GNU-stack,"",@progbits
