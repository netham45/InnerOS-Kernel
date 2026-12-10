/*
 * entry.S - blob entry points and the static-PIE style self-relocator.
 *
 * Nothing here touches memory through the GOT: every reference is a direct
 * RIP-relative lea/cmp or a rel32 call/jmp to a hidden symbol, so the code
 * runs correctly at any base before a single relocation has been applied.
 *
 *   lkl_core_relocate(base)   pure: validates the header at `base` and applies
 *                             the R_X86_64_RELATIVE table.  Idempotent (each
 *                             entry is *(base+off) = base+addend), returns 0 or
 *                             EINVAL; on EINVAL header.relocated_base stays 0.
 *   lkl_reloc_gate            once-only gate on lkl_keep.reloc_state
 *                             (0 = not done, 1 = in progress, 2 = done).
 *   lkl_ctl_entry, lkl_blob_ctl
 *                             public entries; relocate on first use, then
 *                             tail-jump into the C dispatcher.
 *
 * lkl_blob_header field offsets are pinned by _Static_asserts in
 * blob_header.c; lkl_keep.reloc_state is at offset 0 (asserted in keep.c).
 */
#define EINVAL_ 22
#define H_MAGIC       0
#define H_VERSION     8
#define H_IMAGE_SIZE  32
#define H_TOTAL_SIZE  40
#define H_RELOC_OFF   112
#define H_RELOC_COUNT 120
#define H_RELOCATED   152
#include "lkl_target.h"
#define BLOB_ALIGN_MASK (LKL_TARGET_BLOB_ALIGN - 1)
#define HDR_MIN       512

	.text

	.globl	lkl_core_relocate
	.hidden	lkl_core_relocate
	.type	lkl_core_relocate, @function
/* int lkl_core_relocate(void *base): rdi = base.  Clobbers caller-saved only. */
lkl_core_relocate:
	movl	$EINVAL_, %eax
	movabsq	$0x0045524F434C4B4C, %rcx	/* LKL_BLOB_MAGIC */
	cmpq	%rcx, H_MAGIC(%rdi)
	jne	.Lreloc_ret
	cmpl	$2, H_VERSION(%rdi)		/* LKL_CORE_ABI_VERSION */
	jne	.Lreloc_ret
	testq	$BLOB_ALIGN_MASK, %rdi
	jnz	.Lreloc_ret
	movq	H_IMAGE_SIZE(%rdi), %rsi
	movq	H_TOTAL_SIZE(%rdi), %r8
	cmpq	$HDR_MIN, %rsi			/* image_size >= header */
	jb	.Lreloc_ret
	cmpq	%r8, %rsi			/* image_size <= total_size */
	ja	.Lreloc_ret
	movq	H_RELOC_OFF(%rdi), %rdx
	cmpq	%rsi, %rdx			/* reloc_off <= image_size */
	ja	.Lreloc_ret
	movq	H_RELOC_COUNT(%rdi), %rcx
	movq	%rsi, %r9
	subq	%rdx, %r9
	shrq	$4, %r9				/* (image_size - reloc_off) / 16 */
	cmpq	%r9, %rcx			/* count fits inside the image */
	ja	.Lreloc_ret
	addq	%rdi, %rdx			/* rdx = table */
	subq	$8, %r8				/* r8 = max legal target offset */
1:	testq	%rcx, %rcx
	jz	2f
	movq	(%rdx), %r10			/* offset */
	cmpq	%r8, %r10
	ja	.Lreloc_ret			/* offset + 8 > total_size */
	movq	8(%rdx), %r11			/* addend */
	leaq	8(%r8), %r9			/* addend <= total_size (one-past-end pointers are legal) */
	cmpq	%r9, %r11
	ja	.Lreloc_ret
	addq	%rdi, %r11
	movq	%r11, (%rdi,%r10)
	addq	$16, %rdx
	decq	%rcx
	jmp	1b
2:	movq	%rdi, H_RELOCATED(%rdi)
	xorl	%eax, %eax
.Lreloc_ret:
	ret
	.size	lkl_core_relocate, .-lkl_core_relocate

	.type	lkl_reloc_gate, @function
/* eax = 0 once the image is relocated, else errno.  Clobbers caller-saved.
 * One-shot relocation guarded by the atomic word lkl_keep.reloc_state (0 none, 1 relocating, 2 done): the caller that wins
 * the 0 -> 1 exchange relocates; a caller that finds it 1 never waits (no spin, no sleep) and returns EBUSY (16) so the
 * controller retries; 2 means done. */
lkl_reloc_gate:
	leaq	lkl_keep(%rip), %rsi
	xorl	%eax, %eax
	movl	$1, %ecx
	lock cmpxchgl	%ecx, (%rsi)
	jz	3f				/* we own the relocation */
	cmpl	$2, %eax
	je	4f
	movl	$16, %eax			/* LKL_EBUSY: another caller is relocating */
	ret
3:	leaq	lkl_blob_header(%rip), %rdi
	call	lkl_core_relocate
	leaq	lkl_keep(%rip), %rsi
	testl	%eax, %eax
	jnz	5f
	movl	$2, (%rsi)
	ret
5:	movl	$0, (%rsi)			/* allow a retry; nothing else changed */
	ret
4:	xorl	%eax, %eax
	ret
	.size	lkl_reloc_gate, .-lkl_reloc_gate

	.macro	LKL_ENTRY name, cfun
	.globl	\name
	.type	\name, @function
\name:
	cmpl	$2, lkl_keep(%rip)
	jne	10f
	jmp	\cfun
10:	pushq	%rdi
	pushq	%rsi
	pushq	%rdx
	pushq	%rcx
	subq	$8, %rsp
	call	lkl_reloc_gate
	addq	$8, %rsp
	popq	%rcx
	popq	%rdx
	popq	%rsi
	popq	%rdi
	testl	%eax, %eax
	jnz	11f
	jmp	\cfun
11:	ret
	.size	\name, .-\name
	.endm

	.hidden	lkl_keep, lkl_blob_header, lkl_ctl_entry_c, lkl_blob_ctl_c, lkl_ctl_entry, lkl_blob_ctl
	LKL_ENTRY lkl_ctl_entry, lkl_ctl_entry_c
	LKL_ENTRY lkl_blob_ctl, lkl_blob_ctl_c

	.section .note.GNU-stack,"",@progbits
