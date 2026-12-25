/*
 * entry_ps5.S - the two entry shims the user's loader calls (syscalls 500 and 504) and the FINI entry.
 *
 * Position independent and relocation free: every reference is RIP-relative to a hidden symbol, nothing goes through the
 * GOT, so the code is correct at the loader's base before a single relocation was applied (entry.S rule).
 *
 *   ps5_init(ctx, 0, 0)            validate the module context, return 0 (loader: one shot)
 *   ps5_dispatch(ctx, op, td, uap) op 2 = hello/stage run, op 3 = FINI, op 4 = FINI beside a newer core;
 *   the C stage uses the validated wire table for td_retval[0..1].
 * An old loader without the wire-table contract is rejected without writing
 * td_retval, since its location is not known until the table is validated.
 * After a successful FINI the sealed word rejects every entry with ENXIO.
 */
#include "ps5_abi.h"

#if PS5_CORE_STAGES != 1 && PS5_CORE_STAGES != 2
#error PS5_CORE_STAGES must be 1 or 2 for a firmware-independent PS5 blob
#endif

	.text

	.globl	ps5_init
	.hidden	ps5_init
	.type	ps5_init, @function
	.p2align 4
ps5_init:
	testq	%rdi, %rdi
	jz	.Linit_bad
	cmpl	$PS5_CTX_ABI, 0(%rdi)
	jne	.Linit_bad
	cmpl	$PS5_CTX_SIZE, 4(%rdi)
	jb	.Linit_bad
	xorl	%eax, %eax
	ret
.Linit_bad:
	movl	$22, %eax
	ret
	.size	ps5_init, .-ps5_init

	.globl	ps5_dispatch
	.hidden	ps5_dispatch
	.type	ps5_dispatch, @function
	.p2align 4
ps5_dispatch:
	/* x86 load-acquire paired with FINI's release. In SMP the C stage/FINI
	 * wrappers recheck after taking exclusive admission; this is only the
	 * fast rejection, also covering the plain, nonmutating hello. */
	cmpl	$0, ps5_sealed(%rip)
	jne	.Ldisp_sealed
	cmpl	$PS5_OP_HELLO, %esi
	je	.Ldisp_op2
	cmpl	$PS5_OP_FINI, %esi
	je	.Ldisp_fini
	cmpl	$PS5_OP_FINI_BESIDE, %esi
	je	.Ldisp_fini
	movl	$22, %eax
	ret
.Ldisp_op2:
	movabsq	$PS5_ARG_MAGIC, %rax
	cmpq	%rax, (PS5_UAP_MAGIC * 8)(%rcx)
	jne	.Ldisp_fwtab_bad
	jmp	ps5_stage_main			/* tail call: (ctx, op, td, uap) already in rdi, esi, rdx, rcx */
.Ldisp_fwtab_bad:
	movl	$22, %eax			/* old loader: no valid wire-table contract */
	ret
.Ldisp_fini:
	jmp	ps5_fini_main
.Ldisp_sealed:
	movl	$6, %eax			/* ENXIO */
	ret
	.size	ps5_dispatch, .-ps5_dispatch

	.section .note.GNU-stack,"",@progbits
