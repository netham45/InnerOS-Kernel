/* SPDX-License-Identifier: GPL-2.0 */
/* Linux /bin/true is ELF64 in the Ubuntu guest: an i386 process must exec it. */
.section .rodata
path: .asciz "/bin/true"
.align 4
argv: .long path, 0
.section .text
.globl _start
_start:
	movl $11, %eax
	movl $path, %ebx
	movl $argv, %ecx
	xorl %edx, %edx
	int $0x80
	/* execve never returns on success; any error fails the fixture. */
	movl $1, %eax
	movl $1, %ebx
	int $0x80
.section .note.GNU-stack,"",@progbits
