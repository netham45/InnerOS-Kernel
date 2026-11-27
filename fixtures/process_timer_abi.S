/* Raw Linux x86-64 alarm/getitimer/setitimer qualification.
 * Run under the process ABI harness with its 120-second supervisor watchdog.
 * No exec argument is needed. Exactly one SIGALRM handler/rt_sigreturn pair
 * must interrupt the root's blocking pipe read; the root retains its writer.
 * Large state probes allow at most the supervisor's 120 seconds of elapsed
 * time. Fractional rounding probes instead bracket time with CLOCK_MONOTONIC.
 * Define PROCESS_TIMER_LKL_POLICY for the legacy bridge's unsupported
 * CPU-timer policy; leave it undefined for stock external-user Linux.
 * Exit stages: 1 initial state; 2 masks/action; 3 initial alarm; 4 interval;
 * 5 old value; 6 disarm; 7 NULL disarm; 8 get faults; 9-24 set validation;
 * 25-26 committed output faults; 27-28 scalar width; 29-30 rounding;
 * 31 clone; 32 parent isolation; 33 pipe; 34 arm/unmask; 35 resumed frame;
 * 36 expired state; 37 cleanup; 40-46 CPU-timer semantics; 80 child;
 * 90 handler/frame/mask. All failures clean owned timers/FDs before exit.
 */
#include "../include/linux_x86_syscalls.h"
#define SYS(name) mov $(LINUX_X86_NR_##name), %eax; syscall

.section .text
.globl _start
.type _start,@function
_start:
    .cfi_startproc
    mov $1, %r15d
    xor %edi, %edi
    lea observed(%rip), %rsi
    SYS(GETITIMER)
    test %rax, %rax
    jne .Lfinish
    lea observed(%rip), %rdi
    call .Lzero

    mov $2, %r15d
    mov $2, %edi                   /* Block ALRM and CHLD during state probes. */
    lea probe_mask(%rip), %rsi
    lea saved_mask(%rip), %rdx
    mov $8, %r10d
    SYS(RT_SIGPROCMASK)
    test %rax, %rax
    jne .Lfinish
    mov $14, %edi
    lea alarm_action(%rip), %rsi
    lea saved_action(%rip), %rdx
    SYS(RT_SIGACTION)
    test %rax, %rax
    jne .Lfinish

    /* Fail early on the old alarm ENOSYS implementation. */
    mov $3, %r15d
    xor %edi, %edi
    SYS(ALARM)
    test %rax, %rax
    jne .Lfinish

    mov $4, %r15d
    xor %edi, %edi
    lea periodic(%rip), %rsi
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Lfinish
    lea old_value(%rip), %rdi
    call .Lzero
    lea periodic(%rip), %r12
    call .Lget_expected

    mov $5, %r15d
    movabs $0x1234567800000000, %rdi /* int selector ignores upper scalar bits. */
    lea replacement(%rip), %rsi
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Lfinish
    lea old_value(%rip), %rdi
    lea periodic(%rip), %rsi
    call .Lremaining
    lea replacement(%rip), %r12
    call .Lget_expected

    mov $6, %r15d
    xor %edi, %edi
    lea disarmed_with_interval(%rip), %rsi
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Lfinish
    lea old_value(%rip), %rdi
    lea replacement(%rip), %rsi
    call .Lremaining
    call .Lget_zero             /* REAL disarm clears interval too. */

    mov $7, %r15d
    xor %edi, %edi
    lea periodic(%rip), %rsi
    xor %edx, %edx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Lfinish
    xor %edi, %edi
    xor %esi, %esi              /* Pinned Linux's NULL-input disarm. */
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Lfinish
    lea old_value(%rip), %rdi
    lea periodic(%rip), %rsi
    call .Lremaining
    call .Lget_zero

    mov $8, %r15d
    call .Lsentinel
    mov $3, %edi
    lea old_value(%rip), %rsi
    SYS(GETITIMER)
    cmp $-22, %rax
    jne .Lfinish
    call .Luntouched
    mov $-1, %edi
    mov $1, %esi               /* Invalid selector precedes output copy. */
    SYS(GETITIMER)
    cmp $-22, %rax
    jne .Lfinish
    xor %edi, %edi
    mov $1, %esi
    SYS(GETITIMER)
    cmp $-14, %rax
    jne .Lfinish
    xor %edi, %edi
    lea readonly_output(%rip), %rsi
    SYS(GETITIMER)
    cmp $-14, %rax
    jne .Lfinish

    /* Invalid sets must not modify either old-output bytes or active state. */
    xor %edi, %edi
    lea periodic(%rip), %rsi
    xor %edx, %edx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Lfinish
    lea invalid_sets(%rip), %r13
    lea invalid_sets_end(%rip), %r14
.Linvalid_set:
    mov 24(%r13), %r15
    call .Lsentinel
    mov (%r13), %rdi
    mov 8(%r13), %rsi
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    cmp 16(%r13), %rax
    jne .Lfinish
    call .Luntouched
    lea periodic(%rip), %r12
    call .Lget_expected
    add $32, %r13
    cmp %r14, %r13
    jne .Linvalid_set

#ifdef PROCESS_TIMER_LKL_POLICY
    /* The legacy dispatcher has no Linux CPU accounting.  Valid CPU
     * selectors reject before copyout, but after input validation. */
    mov $40, %r15d
    mov $1, %r13d
.Lcpu_policy:
    call .Lsentinel
    mov %r13d, %edi
    lea old_value(%rip), %rsi
    SYS(GETITIMER)
    cmp $-95, %rax
    jne .Lfinish
    call .Luntouched
    mov %r13d, %edi
    mov $1, %esi
    SYS(GETITIMER)
    cmp $-95, %rax
    jne .Lfinish
    inc %r15d
    mov %r13d, %edi
    lea periodic(%rip), %rsi
    mov $1, %edx
    SYS(SETITIMER)
    cmp $-95, %rax
    jne .Lfinish
    mov %r13d, %edi
    xor %esi, %esi
    xor %edx, %edx
    SYS(SETITIMER)
    cmp $-95, %rax
    jne .Lfinish
    inc %r15d
    mov %r13d, %edi
    mov $1, %esi
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    cmp $-14, %rax
    jne .Lfinish
    mov %r13d, %edi
    lea negative_value_sec(%rip), %rsi
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    cmp $-22, %rax
    jne .Lfinish
    mov %r13d, %edi
    lea high_interval_usec(%rip), %rsi
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    cmp $-22, %rax
    jne .Lfinish
    call .Luntouched
    inc %r15d
    inc %r13d
    cmp $3, %r13d
    jne .Lcpu_policy
#else
    /* Stock kernel/time/itimer.c routes selectors 1 and 2 through
     * get_cpu_itimer()/set_cpu_itimer(); they are supported Linux state. */
    mov $40, %r15d
    mov $1, %r13d
.Lcpu_stock:
    mov %r13d, %edi
    lea observed(%rip), %rsi
    SYS(GETITIMER)
    test %rax, %rax
    jne .Lfinish
    lea observed(%rip), %rdi
    call .Lzero

    inc %r15d
    mov %r13d, %edi
    lea periodic(%rip), %rsi
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Lfinish
    lea old_value(%rip), %rdi
    call .Lzero

    inc %r15d
    mov %r13d, %edi
    lea observed(%rip), %rsi
    SYS(GETITIMER)
    test %rax, %rax
    jne .Lfinish
    lea observed(%rip), %rdi
    lea periodic_cpu_ceiling(%rip), %rsi
    call .Lremaining

    inc %r15d
    mov %r13d, %edi
    lea zero_timer(%rip), %rsi
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Lfinish
    lea old_value(%rip), %rdi
    lea periodic_cpu_ceiling(%rip), %rsi
    call .Lremaining
    mov %r13d, %edi
    lea observed(%rip), %rsi
    SYS(GETITIMER)
    test %rax, %rax
    jne .Lfinish
    lea observed(%rip), %rdi
    call .Lzero
    inc %r13d
    cmp $3, %r13d
    jne .Lcpu_stock
#endif
    lea periodic(%rip), %r12
    call .Lget_expected

    /* Kernel commit occurs BEFORE old-value copyout, even when it faults. */
    mov $25, %r15d
    xor %edi, %edi
    lea replacement(%rip), %rsi
    lea readonly_output(%rip), %rdx
    SYS(SETITIMER)
    cmp $-14, %rax
    jne .Lfinish
    lea replacement(%rip), %r12
    call .Lget_expected
    mov $26, %r15d
    xor %edi, %edi
    lea periodic(%rip), %rsi
    mov $1, %edx
    SYS(SETITIMER)
    cmp $-14, %rax
    jne .Lfinish
    lea periodic(%rip), %r12
    call .Lget_expected
    xor %edi, %edi
    xor %esi, %esi
    mov $1, %edx
    SYS(SETITIMER)
    cmp $-14, %rax
    jne .Lfinish
    call .Lget_zero

    /* On 64-bit Linux UINT32_MAX must not clamp to INT32_MAX. */
    mov $27, %r15d
    movabs $0x12345678ffffffff, %rdi
    SYS(ALARM)
    test %rax, %rax
    jne .Lfinish
    lea max_alarm(%rip), %r12
    call .Lget_expected
    mov $28, %r15d
    movabs $0x8765432100000000, %rdi /* Low uint32 zero really disarms. */
    SYS(ALARM)
    mov $0xffffffff, %edx
    cmp %rdx, %rax
    ja .Lfinish
    sub $120, %rdx
    cmp %rdx, %rax
    jb .Lfinish
    call .Lget_zero

    /* Nonzero alarm replaces interval timer and always resets its interval. */
    xor %edi, %edi
    lea periodic(%rip), %rsi
    xor %edx, %edx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Lfinish
    movabs $0xabcdef0100000e10, %rdi /* uint32 3600. */
    SYS(ALARM)
    cmp $3601, %rax
    ja .Lfinish
    cmp $3480, %rax
    jb .Lfinish
    lea plain_alarm(%rip), %r12
    call .Lget_expected
    xor %edi, %edi
    SYS(ALARM)
    cmp $3600, %rax
    ja .Lfinish
    cmp $3480, %rax
    jb .Lfinish
    call .Lget_zero

    mov $29, %r15d
    lea round_below(%rip), %r12
    call .Lrounding
    mov $30, %r15d
    lea round_above(%rip), %r12
    call .Lrounding

    /* A real clone gets no interval timer. SIGCHLD remains blocked so this
     * child cannot add a second signal delivery to the harness contract. */
    mov $31, %r15d
    xor %edi, %edi
    lea periodic(%rip), %rsi
    xor %edx, %edx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Lfinish
    mov $17, %edi               /* SIGCHLD, separate VM and signal state. */
    xor %esi, %esi
    xor %edx, %edx
    xor %r10d, %r10d
    xor %r8d, %r8d
    SYS(CLONE)
    test %rax, %rax
    js .Lfinish
    jz .Lchild
    mov %rax, active_child(%rip)
    mov %rax, %rdi
    lea child_status(%rip), %rsi
    xor %edx, %edx
    xor %r10d, %r10d
    SYS(WAIT4)
    cmp active_child(%rip), %rax
    jne .Lfinish
    movq $0, active_child(%rip)
    cmpl $0, child_status(%rip)
    jne .Lfinish
    mov $32, %r15d
    lea periodic(%rip), %r12
    call .Lget_expected
    xor %edi, %edi
    xor %esi, %esi
    xor %edx, %edx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Lfinish
    call .Lget_zero

    mov $33, %r15d
    lea pipe_fds(%rip), %rdi
    xor %esi, %esi
    SYS(PIPE2)
    test %rax, %rax
    jne .Lfinish
    mov $34, %r15d
    mov $2, %edi                /* Keep USR1/CHLD blocked, unblock ALRM. */
    lea running_mask(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    SYS(RT_SIGPROCMASK)
    test %rax, %rax
    jne .Lfinish
    mov $2, %edi                /* Only small timer which is allowed to fire. */
    SYS(ALARM)
    test %rax, %rax
    jne .Lfinish
    mov $35, %r15d
    pushq $0x51525354
    mov %rsp, saved_sp(%rip)
    mov $0x12345678, %ebx
    mov $0x23456789, %ebp
    mov $0x3456789a, %r12d
    mov $0x456789ab, %r13d
    mov $0x56789abc, %r14d
    mov $0x6789abcd, %r8d
    mov $0x789abcde, %r9d
    mov pipe_fds(%rip), %edi
    lea pipe_byte(%rip), %rsi
    mov $1, %edx
    mov $0x24681357, %r10d
    stc
    pushfq
    popq saved_flags(%rip)
    SYS(READ)
.Lafter_read:
    pushfq
    popq returned_flags(%rip)
    mov %r15, returned_r15(%rip)
    mov $35, %r15d              /* Corrupt restoration cannot fake exit 0. */
    jnc .Lfinish
    cmp $-4, %rax               /* Real interrupted read, no SA_RESTART. */
    jne .Lfinish
    cmpq $35, returned_r15(%rip)
    jne .Lfinish
    cmp saved_flags(%rip), %r11
    jne .Lfinish
    mov saved_flags(%rip), %rax
    cmp returned_flags(%rip), %rax
    jne .Lfinish
    lea .Lafter_read(%rip), %rax
    cmp %rax, %rcx
    jne .Lfinish
    cmp saved_sp(%rip), %rsp
    jne .Lfinish
    cmpq $0x51525354, (%rsp)
    jne .Lfinish
    cmp $0x12345678, %rbx
    jne .Lfinish
    cmp $0x23456789, %rbp
    jne .Lfinish
    cmp $0x3456789a, %r12
    jne .Lfinish
    cmp $0x456789ab, %r13
    jne .Lfinish
    cmp $0x56789abc, %r14
    jne .Lfinish
    cmp $0x6789abcd, %r8
    jne .Lfinish
    cmp $0x789abcde, %r9
    jne .Lfinish
    mov pipe_fds(%rip), %eax
    cmp %rax, %rdi
    jne .Lfinish
    lea pipe_byte(%rip), %rax
    cmp %rax, %rsi
    jne .Lfinish
    cmp $1, %rdx
    jne .Lfinish
    cmp $0x24681357, %r10
    jne .Lfinish
    cmpq $1, signal_count(%rip)
    jne .Lfinish
    cmpb $0x5a, pipe_byte(%rip)
    jne .Lfinish
    add $8, %rsp
    xor %edi, %edi
    xor %esi, %esi
    lea observed_mask(%rip), %rdx
    mov $8, %r10d
    SYS(RT_SIGPROCMASK)
    test %rax, %rax
    jne .Lfinish
    cmpq $66048, observed_mask(%rip)
    jne .Lfinish

    mov $36, %r15d
    call .Lget_zero
    xor %edi, %edi
    SYS(ALARM)
    test %rax, %rax
    jne .Lfinish
    mov $37, %r15d
    mov pipe_fds(%rip), %edi
    SYS(CLOSE)
    test %rax, %rax
    jne .Lfinish
    movl $-1, pipe_fds(%rip)
    mov pipe_fds+4(%rip), %edi
    SYS(CLOSE)
    test %rax, %rax
    jne .Lfinish
    movl $-1, pipe_fds+4(%rip)
    mov $14, %edi
    lea saved_action(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    SYS(RT_SIGACTION)
    test %rax, %rax
    jne .Lfinish
    mov $2, %edi
    lea saved_mask(%rip), %rsi
    SYS(RT_SIGPROCMASK)
    test %rax, %rax
    jne .Lfinish
    xor %r15d, %r15d
    jmp .Lfinish

.Lchild:
    mov $80, %r15d
    call .Lget_zero
    xor %edi, %edi
    SYS(ALARM)
    test %rax, %rax
    jne .Lfinish
    xor %r15d, %r15d
    jmp .Lfinish

/* Helpers preserve R12-R15; branch to cleanup with the caller's exit stage. */
.Lget_expected:
    movabs $0xfedcba9800000000, %rdi
    lea observed(%rip), %rsi
    SYS(GETITIMER)
    test %rax, %rax
    jne .Lfinish
    lea observed(%rip), %rdi
    mov %r12, %rsi
    jmp .Lremaining
.Lget_zero:
    xor %edi, %edi
    lea observed(%rip), %rsi
    SYS(GETITIMER)
    test %rax, %rax
    jne .Lfinish
    lea observed(%rip), %rdi
.Lzero:
    mov (%rdi), %rax
    or 8(%rdi), %rax
    or 16(%rdi), %rax
    or 24(%rdi), %rax
    jne .Lfinish
    ret
.Lremaining:
    mov (%rsi), %rax
    cmp (%rdi), %rax
    jne .Lfinish
    mov 8(%rsi), %rax
    cmp 8(%rdi), %rax
    jne .Lfinish
    cmpq $1000000, 24(%rdi)      /* Unsigned comparison also rejects negative. */
    jae .Lfinish
    mov 16(%rsi), %rax
    sub $120, %rax
    cmp %rax, 16(%rdi)
    jl .Lfinish
    imul $1000000, 16(%rdi), %rax
    add 24(%rdi), %rax
    imul $1000000, 16(%rsi), %r8
    add 24(%rsi), %r8
    cmp %r8, %rax
    ja .Lfinish
    ret
.Lsentinel:
    movq $-1, old_value(%rip)
    movq $-1, old_value+8(%rip)
    movq $-1, old_value+16(%rip)
    movq $-1, old_value+24(%rip)
    ret
.Luntouched:
    cmpq $-1, old_value(%rip)
    jne .Lfinish
    cmpq $-1, old_value+8(%rip)
    jne .Lfinish
    cmpq $-1, old_value+16(%rip)
    jne .Lfinish
    cmpq $-1, old_value+24(%rip)
    jne .Lfinish
    ret

/* Let S be the programmed duration and D the measured outer elapsed time.
 * Actual remaining at cancellation lies in [S-D,S]. Linux's monotonic
 * rounding rule therefore bounds alarm(0)'s return without assuming prompt
 * scheduling or sleeping near a fractional boundary. .25 catches ceiling;
 * .75 catches truncation whenever the bracket is narrower than .25 second. */
.Lrounding:
    mov $1, %edi                /* CLOCK_MONOTONIC. */
    lea before_time(%rip), %rsi
    SYS(CLOCK_GETTIME)
    test %rax, %rax
    jne .Lfinish
    xor %edi, %edi
    mov %r12, %rsi
    xor %edx, %edx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Lfinish
    xor %edi, %edi
    SYS(ALARM)
    mov %rax, rounded(%rip)
    mov $1, %edi
    lea after_time(%rip), %rsi
    SYS(CLOCK_GETTIME)
    test %rax, %rax
    jne .Lfinish
    mov after_time(%rip), %r8
    sub before_time(%rip), %r8
    imul $1000000000, %r8, %r8
    add after_time+8(%rip), %r8
    sub before_time+8(%rip), %r8
    js .Lfinish
    movabs $120000000000, %rax
    cmp %rax, %r8
    ja .Lfinish
    imul $1000000000, 16(%r12), %r9
    imul $1000, 24(%r12), %rax
    add %rax, %r9
    mov %r9, %rax
    sub %r8, %rax
    call .Lround_ns
    cmp %rax, rounded(%rip)
    jb .Lfinish
    mov %r9, %rax
    call .Lround_ns
    cmp %rax, rounded(%rip)
    ja .Lfinish
    call .Lget_zero
    ret
.Lround_ns:
    xor %edx, %edx
    mov $1000000000, %ecx
    div %rcx
    test %rax, %rax
    jne .Lround_half
    test %rdx, %rdx
    je .Lrounded
    inc %rax
    ret
.Lround_half:
    cmp $500000000, %rdx
    jb .Lrounded
    inc %rax
.Lrounded:
    ret

.Lhandler_failure:
    mov $90, %r15d
.Lfinish:
    /* No native host timers/signals and no error-path child left behind. */
    mov $2, %edi
    lea probe_mask(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    SYS(RT_SIGPROCMASK)
    xor %edi, %edi
    lea zero_timer(%rip), %rsi
    xor %edx, %edx
    SYS(SETITIMER)
    mov active_child(%rip), %rdi
    test %rdi, %rdi
    jle .Lclose_read
    mov $9, %esi
    SYS(KILL)
    mov active_child(%rip), %rdi
    xor %esi, %esi
    xor %edx, %edx
    xor %r10d, %r10d
    SYS(WAIT4)
.Lclose_read:
    mov pipe_fds(%rip), %edi
    test %edi, %edi
    js .Lclose_write
    SYS(CLOSE)
.Lclose_write:
    mov pipe_fds+4(%rip), %edi
    test %edi, %edi
    js .Lexit
    SYS(CLOSE)
.Lexit:
    mov %r15d, %edi
    SYS(EXIT)
    ud2
    .cfi_endproc
.size _start, .-_start

.Lalarm_handler:
    .cfi_startproc
    cmp $14, %edi
    jne .Lhandler_failure
    cmpl $14, (%rsi)
    jne .Lhandler_failure
    cmpl $0, 4(%rsi)
    jne .Lhandler_failure
    cmpl $128, 8(%rsi)          /* SI_KERNEL from real ITIMER_REAL expiry. */
    jne .Lhandler_failure
    cmpl $0, 16(%rsi)          /* Kernel-origin si_pid/si_uid. */
    jne .Lhandler_failure
    cmpl $0, 20(%rsi)
    jne .Lhandler_failure
    mov %rsp, %rax
    and $15, %eax
    cmp $8, %eax
    jne .Lhandler_failure
    lea .Lafter_read(%rip), %rax
    cmp %rax, 168(%rdx)
    jne .Lhandler_failure
    cmpq $-4, 144(%rdx)         /* Frame contains the actual read EINTR. */
    jne .Lhandler_failure
    mov saved_sp(%rip), %rax
    cmp %rax, 160(%rdx)
    jne .Lhandler_failure
    cmpq $66048, 296(%rdx)
    jne .Lhandler_failure
    cmpq $0x12345678, 128(%rdx)
    jne .Lhandler_failure
    cmpq $0x3456789a, 72(%rdx)
    jne .Lhandler_failure
    xor %edi, %edi
    xor %esi, %esi
    lea observed_mask(%rip), %rdx
    mov $8, %r10d
    SYS(RT_SIGPROCMASK)
    test %rax, %rax
    jne .Lhandler_failure
    cmpq $76288, observed_mask(%rip) /* USR1|USR2|ALRM|CHLD. */
    jne .Lhandler_failure
    incq signal_count(%rip)
    cmpq $1, signal_count(%rip)
    jne .Lhandler_failure
    /* Deliberate clobbers prove rt_sigreturn restores the interrupted state. */
    xor %ebx, %ebx
    xor %ecx, %ecx
    xor %edx, %edx
    xor %esi, %esi
    xor %edi, %edi
    xor %ebp, %ebp
    xor %r8d, %r8d
    xor %r9d, %r9d
    xor %r10d, %r10d
    xor %r11d, %r11d
    xor %r12d, %r12d
    xor %r13d, %r13d
    xor %r14d, %r14d
    xor %r15d, %r15d
    mov $-1, %rax
    ret
    .cfi_endproc

/* Ordinary instruction-aligned S FDE, with genuine x86-64 frame rules.
 * At entry RET has consumed pretcode: RSP now points at ucontext. */
.balign 16
.Lalarm_restorer:
    .cfi_startproc simple
    .cfi_signal_frame
    .cfi_escape 0x0f, 4, 0x77, 0xa0, 1, 0x06
    .macro timer_saved_register reg, offset
    .if \offset < 64
    .cfi_escape 0x10, \reg, 2, 0x77, \offset
    .else
    .cfi_escape 0x10, \reg, 3, 0x77, ((\offset & 0x7f) | 0x80), (\offset >> 7)
    .endif
    .endm
    timer_saved_register 8, 40
    timer_saved_register 9, 48
    timer_saved_register 10, 56
    timer_saved_register 11, 64
    timer_saved_register 12, 72
    timer_saved_register 13, 80
    timer_saved_register 14, 88
    timer_saved_register 15, 96
    timer_saved_register 5, 104
    timer_saved_register 4, 112
    timer_saved_register 6, 120
    timer_saved_register 3, 128
    timer_saved_register 1, 136
    timer_saved_register 0, 144
    timer_saved_register 2, 152
    timer_saved_register 7, 160
    timer_saved_register 16, 168
    .purgem timer_saved_register
    mov $LINUX_X86_NR_RT_SIGRETURN, %rax
    syscall
    .cfi_endproc

.section .rodata
.balign 8
probe_mask: .quad 74240
running_mask: .quad 66048
zero_timer: .quad 0, 0, 0, 0
periodic: .quad 23, 500000, 3600, 750000
/* CPU itimers round expiration up to a CPU tick; bound that stock behavior. */
periodic_cpu_ceiling: .quad 23, 500000, 3601, 750000
replacement: .quad 29, 250000, 7200, 250000
disarmed_with_interval: .quad 19, 123456, 0, 0
plain_alarm: .quad 0, 0, 3600, 0
max_alarm: .quad 0, 0, 0xffffffff, 0
round_below: .quad 0, 0, 3600, 250000
round_above: .quad 0, 0, 3600, 750000
negative_interval_sec: .quad -1, 0, 3600, 0
negative_interval_usec: .quad 0, -1, 3600, 0
high_interval_usec: .quad 0, 1000000, 3600, 0
negative_value_sec: .quad 0, 0, -1, 0
negative_value_usec: .quad 0, 0, 3600, -1
high_value_usec: .quad 0, 0, 3600, 1000000
wide_value_usec: .quad 0, 0, 3600, 0x100000000
wide_interval_usec: .quad 0, 0x100000000, 0, 0
readonly_output: .quad -1, -1, -1, -1
invalid_sets:
    .quad 0, negative_interval_sec, -22, 9
    .quad 0, negative_interval_usec, -22, 10
    .quad 0, high_interval_usec, -22, 11
    .quad 0, negative_value_sec, -22, 12
    .quad 0, negative_value_usec, -22, 13
    .quad 0, high_value_usec, -22, 14
    .quad 0, 1, -14, 15
    .quad 3, periodic, -22, 16
    .quad -1, periodic, -22, 17
    .quad 0xabcdef0100000003, periodic, -22, 18
    .quad 3, 1, -14, 19         /* Input copy precedes selector validation. */
    .quad -1, 1, -14, 20
    .quad 3, negative_value_sec, -22, 21
    .quad 3, 0, -22, 22
    .quad 0, wide_value_usec, -22, 23
    .quad 0, wide_interval_usec, -22, 24
invalid_sets_end:

.section .data
.balign 8
alarm_action: .quad .Lalarm_handler, 0x04000004, .Lalarm_restorer, 2048
pipe_fds: .long -1, -1
pipe_byte: .byte 0x5a

.section .bss
.balign 8
observed: .skip 32
old_value: .skip 32
saved_action: .skip 32
saved_mask: .skip 8
observed_mask: .skip 8
signal_count: .skip 8
saved_sp: .skip 8
saved_flags: .skip 8
returned_flags: .skip 8
returned_r15: .skip 8
active_child: .skip 8
child_status: .skip 8
before_time: .skip 16
after_time: .skip 16
rounded: .skip 8
.section .note.GNU-stack,"",@progbits
