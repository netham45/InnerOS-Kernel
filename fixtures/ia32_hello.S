/* SPDX-License-Identifier: GPL-2.0 */
/* as --32; ld -m elf_i386 -static: no libc, interpreter or vDSO dependency. */
.section .rodata
message: .ascii "ia32 static hello\n"
.set message_size, . - message
.section .text
.globl _start
_start:
	movl $4, %eax
	movl $1, %ebx
	movl $message, %ecx
	movl $message_size, %edx
	int $0x80
	cmpl $message_size, %eax
	jne failed
	xorl %ebx, %ebx
	jmp exit
failed:
	movl $1, %ebx
exit:
	movl $1, %eax
	int $0x80
.section .note.GNU-stack,"",@progbits
