/* External-user lifecycle proof: four TLS/futex threads, fork/exec/wait,
 * then a multithreaded exec that must kill its parked sibling. */
#include "../include/linux_x86_syscalls.h"

#define SYS(name) mov $(LINUX_X86_NR_##name), %eax; syscall
#define CLONE_FLAGS 0x013d0f00
#define FUTEX_WAIT 0
#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAKE_PRIVATE 129

.section .text
.globl _start
.type _start,@function
_start:
    cmpq $2, (%rsp)
    jne fail_1
    movq 16(%rsp), %rax
    movq %rax, exec_path(%rip)
    movq %rax, target_argv(%rip)

    xorl %r12d, %r12d
spawn_four:
    leaq stacks+4096(%rip), %rsi
    movq %r12, %rax
    shlq $12, %rax
    addq %rax, %rsi
    leaq tids(%rip), %rdx
    leaq (%rdx,%r12,4), %rdx
    movq %rdx, %r10
    leaq tls_blocks(%rip), %r8
    movq %r12, %rax
    shlq $4, %rax
    addq %rax, %r8
    movq %r8, %r13
    movq $CLONE_FLAGS, %rdi
    SYS(CLONE)
    testq %rax, %rax
    js fail_2
    jz thread_entry
    incq %r12
    cmpq $4, %r12
    jne spawn_four

wait_completed:
    movl completed(%rip), %edx
    cmpl $4, %edx
    je join_four
    leaq completed(%rip), %rdi
    movl $FUTEX_WAIT_PRIVATE, %esi
    xorl %r10d, %r10d
    xorl %r8d, %r8d
    xorl %r9d, %r9d
    SYS(FUTEX)
    jmp wait_completed

join_four:
    xorl %r12d, %r12d
join_next:
    leaq tids(%rip), %rdi
    leaq (%rdi,%r12,4), %rdi
join_one:
    movl (%rdi), %edx
    testl %edx, %edx
    je joined_one
    movl $FUTEX_WAIT, %esi
    xorl %r10d, %r10d
    xorl %r8d, %r8d
    xorl %r9d, %r9d
    SYS(FUTEX)
    jmp join_one
joined_one:
    incq %r12
    cmpq $4, %r12
    jne join_next

    SYS(FORK)
    testq %rax, %rax
    js fail_3
    jz fork_child
    movq %rax, %rdi
    leaq wait_status(%rip), %rsi
    xorl %edx, %edx
    xorl %r10d, %r10d
    SYS(WAIT4)
    testq %rax, %rax
    jle fail_4
    cmpl $0, wait_status(%rip)
    jne fail_5

    movq $4, %r12
    leaq stacks+20480(%rip), %rsi
    leaq tids+16(%rip), %rdx
    movq %rdx, %r10
    leaq tls_blocks+64(%rip), %r8
    movq %r8, %r13
    movq $CLONE_FLAGS, %rdi
    SYS(CLONE)
    testq %rax, %rax
    js fail_6
    jz thread_entry

wait_sibling:
    movl sibling_ready(%rip), %edx
    testl %edx, %edx
    jne exec_with_sibling
    leaq sibling_ready(%rip), %rdi
    movl $FUTEX_WAIT_PRIVATE, %esi
    xorl %r10d, %r10d
    xorl %r8d, %r8d
    xorl %r9d, %r9d
    SYS(FUTEX)
    jmp wait_sibling

exec_with_sibling:
    movq exec_path(%rip), %rdi
    leaq target_argv(%rip), %rsi
    xorl %edx, %edx
    SYS(EXECVE)
    movl $7, %edi
    jmp fail_exit

fork_child:
    movq exec_path(%rip), %rdi
    leaq target_argv(%rip), %rsi
    xorl %edx, %edx
    SYS(EXECVE)
    movl $80, %edi
    jmp fail_exit

thread_entry:
    movq %fs:0, %rax
    cmpq %r13, %rax
    jne fail_thread
    movq %fs:8, %rax
    cmpq %r12, %rax
    jne fail_thread
    cmpq $4, %r12
    je parked_sibling
    lock incl completed(%rip)
    leaq completed(%rip), %rdi
    movl $FUTEX_WAKE_PRIVATE, %esi
    movl $1, %edx
    SYS(FUTEX)
    xorl %edi, %edi
    SYS(EXIT)
    ud2

parked_sibling:
    movl $1, sibling_ready(%rip)
    leaq sibling_ready(%rip), %rdi
    movl $FUTEX_WAKE_PRIVATE, %esi
    movl $1, %edx
    SYS(FUTEX)
park_forever:
    leaq sibling_gate(%rip), %rdi
    movl $FUTEX_WAIT_PRIVATE, %esi
    xorl %edx, %edx
    xorl %r10d, %r10d
    xorl %r8d, %r8d
    xorl %r9d, %r9d
    SYS(FUTEX)
    jmp park_forever

fail_thread:
    movl $81, %edi
    jmp fail_exit
fail_1: movl $1, %edi; jmp fail_exit
fail_2: movl $2, %edi; jmp fail_exit
fail_3: movl $3, %edi; jmp fail_exit
fail_4: movl $4, %edi; jmp fail_exit
fail_5: movl $5, %edi; jmp fail_exit
fail_6: movl $6, %edi
fail_exit:
    SYS(EXIT_GROUP)
    ud2
.size _start, .-_start

.section .data
.balign 16
tls_blocks:
    .quad tls_blocks+0, 0
    .quad tls_blocks+16, 1
    .quad tls_blocks+32, 2
    .quad tls_blocks+48, 3
    .quad tls_blocks+64, 4
target_argv:
    .quad 0, 0

.section .bss
.balign 16
exec_path: .skip 8
completed: .skip 4
sibling_ready: .skip 4
sibling_gate: .skip 4
wait_status: .skip 4
tids: .skip 20
.balign 16
stacks: .skip 20480
.section .note.GNU-stack,"",@progbits
