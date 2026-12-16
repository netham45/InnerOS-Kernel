/*
 * ps5_panicdump_pad.S - the panic landing pad that tools/ps5-panicdump-pad.py assembles at kernel image offset PAD_BASE (0x24030, inside the stripped 0xcc hole 0x24030..0x244b0)
 * into ps5_panicdump_pad.inc.  This file is NOT linked into the core.  Intel syntax, position dependent only through the two absolute stock addresses below.
 *
 * Entered by CALL (return address on the stack):
 *   pad_vpanic  from 0x7fd94c (vpanic's `call 0x802be0`, patched P3 = jmp pad_vpanic at 0x802be0), rdi = 0x38b5030, esi = 0
 *   pad_df      from 0x42ce46 (the double-fault handler's `call panic`, patched P4 = call pad_df), edi = 0xb, rsi = format
 * Scratch (dead at both call sites, so clobbered without being saved): rax, rcx, rdx, r8-r11.  Every other register arrives in the core's frame untouched.
 *
 * pad_slot (8 bytes after the code) holds the address of the core's descriptor D, or 0.  D: +0 magic, +8 entry(frame*), +16 static stack top (16-aligned), +24 claim (u32: cpu+1),
 * +32 recursion stack top, +40 recursion entry.  The pad falls back to STOCK behaviour (replay the replaced prologue, or `panic`) when the slot is 0, the magic does not match
 * (core gone, memory reused) or an entry/stack field is 0; FINI zeroes the slot before anything else.  It never touches the kernel stack except for the pushes below.
 *
 * Claim: lock cmpxchg D->claim 0 -> cpu+1.  Won: switch to the static stack and call entry.  Lost to the SAME cpu: a fault/panic inside the dump path - run recursion entry on the
 * recursion stack.  Lost to another cpu: park (sti; hlt) so IPIs keep being served.
 *
 * Frame handed to the core (lowest address first, 19 qwords): r15 r14 r13 r12 r11 r10 r9 r8 rdi rsi rbp rbx rdx rcx rax rsp_old rip rflags kind
 *   r8 = old rsp (scratch use), r9 = D, r10 = entry, r11 = kind (1 vpanic, 2 df); rsp_old points at the return address; rip = that return address.
 */
	.intel_syntax noprefix
	.set	STOCK_VPANIC, 0x802be6		/* 0x802be0 + 6: after `push rbp; mov rbp,rsp; push r15` */
	.set	STOCK_PANIC, 0xc951a0		/* panic() */
	.set	PD_DESC_MAGIC, 0x43534544504c4b4c	/* "LKLPDESC" */
	.text
	.globl	pad_vpanic, pad_df, pad_slot, pad_end
pad_vpanic:
	mov	r11d, 1
	jmp	pad_common
pad_df:
	mov	r11d, 2
pad_common:
	mov	r9, [rip + pad_slot]
	test	r9, r9
	jz	stock
	movabs	rcx, PD_DESC_MAGIC
	cmp	[r9], rcx
	jne	stock
	mov	rdx, [r9 + 16]
	test	rdx, rdx
	jz	stock
	mov	r10, [r9 + 8]
	test	r10, r10
	jz	stock
	mov	ecx, gs:[0x34]
	inc	ecx
	xor	eax, eax
	lock cmpxchg [r9 + 24], ecx
	jz	build
	cmp	eax, ecx
	jne	loser
	mov	rdx, [r9 + 32]
	test	rdx, rdx
	jz	loser
	mov	r10, [r9 + 40]
	test	r10, r10
	jz	loser
build:
	mov	r8, rsp
	mov	rsp, rdx
	push	r11
	pushfq
	push	qword ptr [r8]
	push	r8
	push	rax
	push	rcx
	push	rdx
	push	rbx
	push	rbp
	push	rsi
	push	rdi
	push	r8
	push	r9
	push	r10
	push	r11
	push	r12
	push	r13
	push	r14
	push	r15
	mov	rdi, rsp
	and	rsp, -16
	call	r10
loser:
	sti
1:	hlt
	jmp	1b
stock:
	cmp	r11d, 2
	je	stock_df
	push	rbp
	mov	rbp, rsp
	push	r15
	jmp	STOCK_VPANIC
stock_df:
	xor	eax, eax
	jmp	STOCK_PANIC
	.balign	8
pad_slot:
	.quad	0
pad_end:
