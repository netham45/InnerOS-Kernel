/* SPDX-License-Identifier: GPL-2.0 */
/* Exercise both Linux i386 entry ABIs without libc. */
.section .text
.globl _start
_start:
	/* Check the hardware selector before libc or any syscall can hide exec state. */
	movw %fs, %ax
	testw %ax, %ax
	jnz fs_failed
	movl %esp, %edi
	movl $20, %eax
	movl $0x13579bdf, %ebx
	movl $0x2468ace0, %ecx
	movl $0x10203040, %edx
	movl $0x50607080, %esi
	movl $0x31415926, %ebp
	int $0x80
	testl %eax, %eax
	jle failed
	cmpl $0x13579bdf, %ebx
	jne failed
	cmpl $0x2468ace0, %ecx
	jne failed
	cmpl $0x10203040, %edx
	jne failed
	cmpl $0x50607080, %esi
	jne failed
	cmpl $0x31415926, %ebp
	jne failed
	movl %eax, %ebp
	/* Skip argv and envp, then find AT_SYSINFO (32) and EHDR (33). */
	movl (%edi), %eax
	leal 8(%edi,%eax,4), %edi
1:
	movl (%edi), %eax
	addl $4, %edi
	testl %eax, %eax
	jnz 1b
	xorl %esi, %esi
	xorl %edx, %edx
2:
	movl (%edi), %eax
	testl %eax, %eax
	jz 3f
	cmpl $32, %eax
	jne 4f
	movl 4(%edi), %esi
4:
	cmpl $33, %eax
	jne 5f
	movl 4(%edi), %edx
5:
	addl $8, %edi
	jmp 2b
3:
	testl %esi, %esi
	jz failed
	testl %edx, %edx
	jz failed
	cmpl $0x464c457f, (%edx)
	jne failed
	cmpb $1, 4(%edx)
	jne failed
	movl $20, %eax
	call *%esi
	cmpl %ebp, %eax
	jne failed
	movl $-1, %eax
	call *%esi
	cmpl $-38, %eax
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
fs_failed:
	movl $2, %ebx
	jmp exit
failed:
	movl $1, %ebx
exit:
	movl $1, %eax
	int $0x80
.section .rodata
message: .ascii "ia32 initial FS0, int80 and AT_SYSINFO PASS\n"
.set message_size, . - message
.section .note.GNU-stack,"",@progbits
