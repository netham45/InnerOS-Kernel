/* SPDX-License-Identifier: GPL-2.0 */
/* Legacy sigaction/sigreturn, including integer, x87 and SSE restoration. */
.section .rodata
message: .ascii "ia32 legacy signal and FPU PASS\n"
.set message_size, . - message
.align 16
vector: .long 0x12345678, 0x23456789, 0x3456789a, 0x456789ab
.section .data
/* compat_old_sigaction: handler, old_sigset_t, flags, restorer. */
action: .long handler, 0, 0, 0
.section .bss
.align 16
saved_vector: .skip 16
integer: .skip 4
pid: .skip 4
deliveries: .skip 4
.section .text
.globl _start
_start:
	movl $67, %eax
	movl $10, %ebx
	movl $action, %ecx
	xorl %edx, %edx
	int $0x80
	testl %eax, %eax
	jnz failed
	movl $20, %eax
	int $0x80
	movl %eax, pid
	movl %eax, %ebx
	movl $10, %ecx
	fld1
	movdqa vector, %xmm0
	movl $37, %eax
	int $0x80
	testl %eax, %eax
	jnz failed
	cmpl pid, %ebx
	jne failed
	cmpl $1, deliveries
	jne failed
	fistpl integer
	cmpl $1, integer
	jne failed
	movdqa %xmm0, saved_vector
	movl $vector, %esi
	movl $saved_vector, %edi
	movl $4, %ecx
	cld
	repe cmpsl
	jne failed
	movl $4, %eax
	movl $1, %ebx
	movl $message, %ecx
	movl $message_size, %edx
	int $0x80
	cmpl $message_size, %eax
	jne failed
	xorl %ebx, %ebx
	jmp exit
handler:
	incl deliveries
	movl $0xdeadbeef, %ebx
	pxor %xmm0, %xmm0
	fninit
	ret
failed:
	movl $1, %ebx
exit:
	movl $1, %eax
	int $0x80
.section .note.GNU-stack,"",@progbits
