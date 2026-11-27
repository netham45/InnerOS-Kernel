#include "../include/linux_x86_syscalls.h"

/* Run only as a service execed by the real Linux PID 1 through LKL.
 * The installer removes /run/lkl-service-proof through LKL before boot;
 * this service never overwrites or removes an existing proof.
 *
 * The record is exactly 16 little-endian bytes:
 *   +0: uint64_t magic = 0x4c4b4c5356435031
 *   +8: uint32_t Linux PID (> 1)
 *  +12: uint32_t Linux parent PID (= 1)
 * A marker alone is not success: the observer must also confirm the real
 * child exec and zero exit/wait status. Failed I/O can leave a partial file.
 *
 * Exit status: 10 invalid PID, 11 invalid parent PID, 20 open failure,
 * 21 failed/short write, 22 fsync failure, 23 close failure.
 */
.equ AT_FDCWD, -100
.equ O_WRONLY_CREAT_EXCL, 0301

.section .rodata
proof_path:
    .asciz "/run/lkl-service-proof"

.section .data
.balign 8
proof_record:
    .quad 0x4c4b4c5356435031
proof_pid:
    .long 0
proof_parent_pid:
    .long 0
.set proof_record_size, . - proof_record

.section .text
.globl _start
.type _start, @function
_start:
    mov $10, %ebp
    mov $LINUX_X86_NR_GETPID, %eax
    syscall
    cmp $1, %rax
    jle .Lfailure
    cmp $0x7fffffff, %rax
    ja .Lfailure
    mov %eax, proof_pid(%rip)

    mov $11, %ebp
    mov $LINUX_X86_NR_GETPPID, %eax
    syscall
    cmp $1, %rax
    jne .Lfailure
    mov %eax, proof_parent_pid(%rip)

    mov $20, %ebp
    mov $LINUX_X86_NR_OPENAT, %eax
    mov $AT_FDCWD, %edi
    lea proof_path(%rip), %rsi
    mov $O_WRONLY_CREAT_EXCL, %edx
    mov $0600, %r10d
    syscall
    test %rax, %rax
    js .Lfailure
    mov %rax, %r12

    mov $21, %ebp
    mov $LINUX_X86_NR_WRITE, %eax
    mov %r12, %rdi
    lea proof_record(%rip), %rsi
    mov $proof_record_size, %edx
    syscall
    cmp $proof_record_size, %rax
    jne .Lclose_failure

    mov $22, %ebp
    mov $LINUX_X86_NR_FSYNC, %eax
    mov %r12, %rdi
    syscall
    test %rax, %rax
    jne .Lclose_failure

    mov $23, %ebp
    mov $LINUX_X86_NR_CLOSE, %eax
    mov %r12, %rdi
    syscall
    test %rax, %rax
    jne .Lfailure

    mov $LINUX_X86_NR_EXIT, %eax
    xor %edi, %edi
    syscall
    ud2

.Lclose_failure:
    /* Preserve the original I/O failure even if cleanup close also fails. */
    mov $LINUX_X86_NR_CLOSE, %eax
    mov %r12, %rdi
    syscall
.Lfailure:
    mov $LINUX_X86_NR_EXIT, %eax
    mov %ebp, %edi
    syscall
    ud2
.size _start, . - _start

.section .note.GNU-stack,"",@progbits
