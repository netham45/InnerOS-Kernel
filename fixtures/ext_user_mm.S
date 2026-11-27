/* SPDX-License-Identifier: GPL-2.0 */
/*
 * External-user-mode projection acceptance fixture.  It uses only x86-64
 * Linux syscalls so every assertion is about the Linux mm projected into the
 * native worker, never about a supervisor-side memory emulator.
 */

.equ SYS_mmap, 9
.equ SYS_mprotect, 10
.equ SYS_munmap, 11
.equ SYS_fork, 57
.equ SYS_exit, 60
.equ SYS_wait4, 61

.equ PROT_READ, 1
.equ PROT_WRITE, 2
.equ MAP_SHARED, 1
.equ MAP_PRIVATE, 2
.equ MAP_ANONYMOUS, 0x20
.equ PAGE_SIZE, 4096
.equ SIGSEGV, 11

.text
.globl _start
.type _start,@function
_start:
    subq $16, %rsp

    /* Anonymous private first-touch fault. */
    xorl %edi, %edi
    movl $PAGE_SIZE, %esi
    movl $(PROT_READ | PROT_WRITE), %edx
    movl $(MAP_PRIVATE | MAP_ANONYMOUS), %r10d
    movq $-1, %r8
    xorl %r9d, %r9d
    movl $SYS_mmap, %eax
    syscall
    testq %rax, %rax
    js .Lfail_anon_map
    movq %rax, %r12
    movq $0x1111, (%r12)
    cmpq $0x1111, (%r12)
    jne .Lfail_anon_touch

    /* A shared page must remain physically coherent after fork. */
    xorl %edi, %edi
    movl $PAGE_SIZE, %esi
    movl $(PROT_READ | PROT_WRITE), %edx
    movl $(MAP_SHARED | MAP_ANONYMOUS), %r10d
    movq $-1, %r8
    xorl %r9d, %r9d
    movl $SYS_mmap, %eax
    syscall
    testq %rax, %rax
    js .Lfail_shared_map
    movq %rax, %r13
    movq $0, (%r13)

    movl $SYS_fork, %eax
    syscall
    testq %rax, %rax
    js .Lfail_fork
    jz .Lcoherence_child
    movq %rax, %rbx
    call .Lwait_child
    testl %eax, %eax
    jne .Lfail_child_exit
    cmpq $0x1111, (%r12)
    jne .Lfail_cow
    cmpq $0x3333, (%r13)
    jne .Lfail_shared
    jmp .Lmunmap_case

.Lcoherence_child:
    movq $0x2222, (%r12)
    cmpq $0x2222, (%r12)
    jne .Lchild_fail
    movq $0x3333, (%r13)
    cmpq $0x3333, (%r13)
    jne .Lchild_fail
    xorl %edi, %edi
    jmp .Lexit

.Lchild_fail:
    movl $90, %edi
    jmp .Lexit

.Lmunmap_case:
    movl $SYS_fork, %eax
    syscall
    testq %rax, %rax
    js .Lfail_fork
    jz .Lmunmap_child
    movq %rax, %rbx
    call .Lwait_child
    movl (%rsp), %eax
    andl $0x7f, %eax
    cmpl $SIGSEGV, %eax
    jne .Lfail_munmap
    jmp .Lmprotect_setup

.Lmunmap_child:
    movq %r12, %rdi
    movl $PAGE_SIZE, %esi
    movl $SYS_munmap, %eax
    syscall
    testq %rax, %rax
    jne .Lchild_fail
    movq (%r12), %rax
    jmp .Lchild_fail

.Lmprotect_setup:
    xorl %edi, %edi
    movl $PAGE_SIZE, %esi
    movl $(PROT_READ | PROT_WRITE), %edx
    movl $(MAP_PRIVATE | MAP_ANONYMOUS), %r10d
    movq $-1, %r8
    xorl %r9d, %r9d
    movl $SYS_mmap, %eax
    syscall
    testq %rax, %rax
    js .Lfail_protect_map
    movq %rax, %r14
    movq $0x4444, (%r14)

    movl $SYS_fork, %eax
    syscall
    testq %rax, %rax
    js .Lfail_fork
    jz .Lmprotect_child
    movq %rax, %rbx
    call .Lwait_child
    movl (%rsp), %eax
    andl $0x7f, %eax
    cmpl $SIGSEGV, %eax
    jne .Lfail_mprotect
    movq $0x5555, (%r14)
    cmpq $0x5555, (%r14)
    jne .Lfail_parent_write
    xorl %edi, %edi
    jmp .Lexit

.Lmprotect_child:
    movq %r14, %rdi
    movl $PAGE_SIZE, %esi
    movl $PROT_READ, %edx
    movl $SYS_mprotect, %eax
    syscall
    testq %rax, %rax
    jne .Lchild_fail
    movq $0x6666, (%r14)
    jmp .Lchild_fail

/* Input: child PID in rbx. Output: wait status in eax and at caller's (%rsp). */
.Lwait_child:
    movq %rbx, %rdi
    leaq 8(%rsp), %rsi
    xorl %edx, %edx
    xorl %r10d, %r10d
    movl $SYS_wait4, %eax
    syscall
    cmpq %rbx, %rax
    jne .Lfail_wait
    movl 8(%rsp), %eax
    ret

.Lfail_anon_map:     movl $10, %edi; jmp .Lexit
.Lfail_anon_touch:   movl $11, %edi; jmp .Lexit
.Lfail_shared_map:   movl $12, %edi; jmp .Lexit
.Lfail_fork:         movl $13, %edi; jmp .Lexit
.Lfail_child_exit:   movl $14, %edi; jmp .Lexit
.Lfail_cow:          movl $15, %edi; jmp .Lexit
.Lfail_shared:       movl $16, %edi; jmp .Lexit
.Lfail_munmap:       movl $17, %edi; jmp .Lexit
.Lfail_protect_map:  movl $18, %edi; jmp .Lexit
.Lfail_mprotect:     movl $19, %edi; jmp .Lexit
.Lfail_parent_write: movl $20, %edi; jmp .Lexit
.Lfail_wait:         movl $21, %edi
.Lexit:
    movl $SYS_exit, %eax
    syscall
    ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
