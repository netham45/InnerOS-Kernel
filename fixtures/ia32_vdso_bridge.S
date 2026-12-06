/* SPDX-License-Identifier: GPL-2.0 */
/* No libc and no int80: every syscall (including the default signal
 * restorer) goes through the vDSO. The handler releases a restarted read. */
.section .text
.globl _start
_start:
	movl (%esp), %eax
	leal 8(%esp,%eax,4), %edi
1:
	cmpl $0, (%edi)
	leal 4(%edi), %edi
	jne 1b
2:
	movl (%edi), %eax
	testl %eax, %eax
	jz no_gate
	cmpl $32, %eax			/* AT_SYSINFO */
	je 3f
	addl $8, %edi
	jmp 2b
3:
	movl 4(%edi), %edi
	testl %edi, %edi
	jz no_gate
	movl %edi, gate

	movl $331, %eax			/* pipe2(fds, 0) */
	movl $fds, %ebx
	xorl %ecx, %ecx
	call *gate
	testl %eax, %eax
	jnz failed

	movl $67, %eax			/* sigaction(SIGALRM, &action, NULL) */
	movl $14, %ebx
	movl $action, %ecx
	xorl %edx, %edx
	call *gate
	testl %eax, %eax
	jnz failed

	movl $104, %eax			/* setitimer(ITIMER_REAL, &timer, NULL) */
	xorl %ebx, %ebx
	movl $timer, %ecx
	xorl %edx, %edx
	call *gate
	testl %eax, %eax
	jnz failed

	movl %esp, %ebp
	movl $3, %eax			/* read(fds[0], &received, 1) */
	movl fds, %ebx
	movl $received, %ecx
	movl $1, %edx
	call *gate
	cmpl $1, %eax
	jne failed
	cmpl %esp, %ebp
	jne failed
	cmpl $received, %ecx
	jne failed
	cmpb $0x58, received
	jne failed

	movl $4, %eax
	movl $1, %ebx
	movl $message, %ecx
	movl $message_size, %edx
	call *gate
	cmpl $message_size, %eax
	jne failed
	xorl %ebx, %ebx
	jmp exit

release_read:
	movl $4, %eax
	movl fds+4, %ebx
	movl $payload, %ecx
	movl $1, %edx
	call *gate
	cmpl $1, %eax
	jne failed
	/* The interrupted Linux frame describes the i386 syscall, not the
	 * transport's 64-bit RIP or its private far-call stack. */
	movl gate, %eax
	cmpl %eax, 64(%esp)		/* sigcontext.ip */
	jne failed
	leal -4(%ebp), %eax
	cmpl %eax, 36(%esp)		/* sigcontext.sp (includes near return) */
	jne failed
	cmpw $0x23, 68(%esp)		/* sigcontext.cs, Linux selector */
	jne failed
	ret

failed:
	movl $1, %ebx
exit:
	movl $1, %eax
	call *gate
no_gate:
	ud2

.section .rodata
message: .ascii "ia32 vDSO-only signal/restart PASS\n"
.set message_size, . - message
payload: .byte 'X'
.balign 4
/* compat_old_sigaction: handler, mask, flags (SA_RESTART), restorer. */
action: .long release_read, 0, 0x10000000, 0
timer: .long 0, 0, 0, 50000
.section .bss
.balign 4
gate: .skip 4
fds: .skip 8
received: .skip 1
.section .note.GNU-stack,"",@progbits
