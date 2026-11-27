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
#include "../../include/linux_x86_syscalls.h"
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
    jne .Ldiag_1
    lea observed(%rip), %rdi
    call .Lzero

    mov $2, %r15d
    mov $2, %edi                   /* Block ALRM and CHLD during state probes. */
    lea probe_mask(%rip), %rsi
    lea saved_mask(%rip), %rdx
    mov $8, %r10d
    SYS(RT_SIGPROCMASK)
    test %rax, %rax
    jne .Ldiag_2
    mov $14, %edi
    lea alarm_action(%rip), %rsi
    lea saved_action(%rip), %rdx
    SYS(RT_SIGACTION)
    test %rax, %rax
    jne .Ldiag_3

    /* Fail early on the old alarm ENOSYS implementation. */
    mov $3, %r15d
    xor %edi, %edi
    SYS(ALARM)
    test %rax, %rax
    jne .Ldiag_4

    mov $4, %r15d
    xor %edi, %edi
    lea periodic(%rip), %rsi
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Ldiag_5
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
    jne .Ldiag_6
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
    jne .Ldiag_7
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
    jne .Ldiag_8
    xor %edi, %edi
    xor %esi, %esi              /* Pinned Linux's NULL-input disarm. */
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Ldiag_9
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
    jne .Ldiag_10
    call .Luntouched
    mov $-1, %edi
    mov $1, %esi               /* Invalid selector precedes output copy. */
    SYS(GETITIMER)
    cmp $-22, %rax
    jne .Ldiag_11
    xor %edi, %edi
    mov $1, %esi
    SYS(GETITIMER)
    cmp $-14, %rax
    jne .Ldiag_12
    xor %edi, %edi
    lea readonly_output(%rip), %rsi
    SYS(GETITIMER)
    cmp $-14, %rax
    jne .Ldiag_13

    /* Invalid sets must not modify either old-output bytes or active state. */
    xor %edi, %edi
    lea periodic(%rip), %rsi
    xor %edx, %edx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Ldiag_14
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
    jne .Ldiag_15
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
    jne .Ldiag_16
    call .Luntouched
    mov %r13d, %edi
    mov $1, %esi
    SYS(GETITIMER)
    cmp $-95, %rax
    jne .Ldiag_17
    inc %r15d
    mov %r13d, %edi
    lea periodic(%rip), %rsi
    mov $1, %edx
    SYS(SETITIMER)
    cmp $-95, %rax
    jne .Ldiag_18
    mov %r13d, %edi
    xor %esi, %esi
    xor %edx, %edx
    SYS(SETITIMER)
    cmp $-95, %rax
    jne .Ldiag_19
    inc %r15d
    mov %r13d, %edi
    mov $1, %esi
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    cmp $-14, %rax
    jne .Ldiag_20
    mov %r13d, %edi
    lea negative_value_sec(%rip), %rsi
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    cmp $-22, %rax
    jne .Ldiag_21
    mov %r13d, %edi
    lea high_interval_usec(%rip), %rsi
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    cmp $-22, %rax
    jne .Ldiag_22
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
    jne .Ldiag_23
    lea observed(%rip), %rdi
    call .Lzero

    inc %r15d
    mov %r13d, %edi
    lea periodic(%rip), %rsi
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Ldiag_24
    lea old_value(%rip), %rdi
    call .Lzero

    inc %r15d
    mov %r13d, %edi
    lea observed(%rip), %rsi
    SYS(GETITIMER)
    test %rax, %rax
    jne .Ldiag_25
    lea observed(%rip), %rdi
    lea periodic_cpu_ceiling(%rip), %rsi
    call .Lremaining

    inc %r15d
    mov %r13d, %edi
    lea zero_timer(%rip), %rsi
    lea old_value(%rip), %rdx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Ldiag_26
    lea old_value(%rip), %rdi
    lea periodic_cpu_ceiling(%rip), %rsi
    call .Lremaining
    mov %r13d, %edi
    lea observed(%rip), %rsi
    SYS(GETITIMER)
    test %rax, %rax
    jne .Ldiag_27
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
    jne .Ldiag_28
    lea replacement(%rip), %r12
    call .Lget_expected
    mov $26, %r15d
    xor %edi, %edi
    lea periodic(%rip), %rsi
    mov $1, %edx
    SYS(SETITIMER)
    cmp $-14, %rax
    jne .Ldiag_29
    lea periodic(%rip), %r12
    call .Lget_expected
    xor %edi, %edi
    xor %esi, %esi
    mov $1, %edx
    SYS(SETITIMER)
    cmp $-14, %rax
    jne .Ldiag_30
    call .Lget_zero

    /* On 64-bit Linux UINT32_MAX must not clamp to INT32_MAX. */
    mov $27, %r15d
    movabs $0x12345678ffffffff, %rdi
    SYS(ALARM)
    test %rax, %rax
    jne .Ldiag_31
    lea max_alarm(%rip), %r12
    call .Lget_expected
    mov $28, %r15d
    movabs $0x8765432100000000, %rdi /* Low uint32 zero really disarms. */
    SYS(ALARM)
    mov $0xffffffff, %edx
    cmp %rdx, %rax
    ja .Ldiag_32
    sub $120, %rdx
    cmp %rdx, %rax
    jb .Ldiag_33
    call .Lget_zero

    /* Nonzero alarm replaces interval timer and always resets its interval. */
    xor %edi, %edi
    lea periodic(%rip), %rsi
    xor %edx, %edx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Ldiag_34
    movabs $0xabcdef0100000e10, %rdi /* uint32 3600. */
    SYS(ALARM)
    cmp $3601, %rax
    ja .Ldiag_35
    cmp $3480, %rax
    jb .Ldiag_36
    lea plain_alarm(%rip), %r12
    call .Lget_expected
    xor %edi, %edi
    SYS(ALARM)
    cmp $3600, %rax
    ja .Ldiag_37
    cmp $3480, %rax
    jb .Ldiag_38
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
    jne .Ldiag_39
    mov $17, %edi               /* SIGCHLD, separate VM and signal state. */
    xor %esi, %esi
    xor %edx, %edx
    xor %r10d, %r10d
    xor %r8d, %r8d
    SYS(CLONE)
    test %rax, %rax
    js .Ldiag_40
    jz .Lchild
    mov %rax, active_child(%rip)
    mov %rax, %rdi
    lea child_status(%rip), %rsi
    xor %edx, %edx
    xor %r10d, %r10d
    SYS(WAIT4)
    cmp active_child(%rip), %rax
    jne .Ldiag_41
    movq $0, active_child(%rip)
    cmpl $0, child_status(%rip)
    jne .Ldiag_42
    mov $32, %r15d
    lea periodic(%rip), %r12
    call .Lget_expected
    xor %edi, %edi
    xor %esi, %esi
    xor %edx, %edx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Ldiag_43
    call .Lget_zero

    mov $33, %r15d
    lea pipe_fds(%rip), %rdi
    xor %esi, %esi
    SYS(PIPE2)
    test %rax, %rax
    jne .Ldiag_44
    mov $34, %r15d
    mov $2, %edi                /* Keep USR1/CHLD blocked, unblock ALRM. */
    lea running_mask(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    SYS(RT_SIGPROCMASK)
    test %rax, %rax
    jne .Ldiag_45
    mov $2, %edi                /* Only small timer which is allowed to fire. */
    SYS(ALARM)
    test %rax, %rax
    jne .Ldiag_46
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
    jnc .Ldiag_47
    cmp $-4, %rax               /* Real interrupted read, no SA_RESTART. */
    jne .Ldiag_48
    cmpq $35, returned_r15(%rip)
    jne .Ldiag_49
    cmp saved_flags(%rip), %r11
    jne .Ldiag_50
    mov saved_flags(%rip), %rax
    cmp returned_flags(%rip), %rax
    jne .Ldiag_51
    lea .Lafter_read(%rip), %rax
    cmp %rax, %rcx
    jne .Ldiag_52
    cmp saved_sp(%rip), %rsp
    jne .Ldiag_53
    cmpq $0x51525354, (%rsp)
    jne .Ldiag_54
    cmp $0x12345678, %rbx
    jne .Ldiag_55
    cmp $0x23456789, %rbp
    jne .Ldiag_56
    cmp $0x3456789a, %r12
    jne .Ldiag_57
    cmp $0x456789ab, %r13
    jne .Ldiag_58
    cmp $0x56789abc, %r14
    jne .Ldiag_59
    cmp $0x6789abcd, %r8
    jne .Ldiag_60
    cmp $0x789abcde, %r9
    jne .Ldiag_61
    mov pipe_fds(%rip), %eax
    cmp %rax, %rdi
    jne .Ldiag_62
    lea pipe_byte(%rip), %rax
    cmp %rax, %rsi
    jne .Ldiag_63
    cmp $1, %rdx
    jne .Ldiag_64
    cmp $0x24681357, %r10
    jne .Ldiag_65
    cmpq $1, signal_count(%rip)
    jne .Ldiag_66
    cmpb $0x5a, pipe_byte(%rip)
    jne .Ldiag_67
    add $8, %rsp
    xor %edi, %edi
    xor %esi, %esi
    lea observed_mask(%rip), %rdx
    mov $8, %r10d
    SYS(RT_SIGPROCMASK)
    test %rax, %rax
    jne .Ldiag_68
    cmpq $66048, observed_mask(%rip)
    jne .Ldiag_69

    mov $36, %r15d
    call .Lget_zero
    xor %edi, %edi
    SYS(ALARM)
    test %rax, %rax
    jne .Ldiag_70
    mov $37, %r15d
    mov pipe_fds(%rip), %edi
    SYS(CLOSE)
    test %rax, %rax
    jne .Ldiag_71
    movl $-1, pipe_fds(%rip)
    mov pipe_fds+4(%rip), %edi
    SYS(CLOSE)
    test %rax, %rax
    jne .Ldiag_72
    movl $-1, pipe_fds+4(%rip)
    mov $14, %edi
    lea saved_action(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    SYS(RT_SIGACTION)
    test %rax, %rax
    jne .Ldiag_73
    mov $2, %edi
    lea saved_mask(%rip), %rsi
    SYS(RT_SIGPROCMASK)
    test %rax, %rax
    jne .Ldiag_74
    xor %r15d, %r15d
    jmp .Lfinish

.Lchild:
    mov $80, %r15d
    call .Lget_zero
    xor %edi, %edi
    SYS(ALARM)
    test %rax, %rax
    jne .Ldiag_76
    xor %r15d, %r15d
    jmp .Lfinish

/* Helpers preserve R12-R15; branch to cleanup with the caller's exit stage. */
.Lget_expected:
    movabs $0xfedcba9800000000, %rdi
    lea observed(%rip), %rsi
    SYS(GETITIMER)
    test %rax, %rax
    jne .Ldiag_78
    lea observed(%rip), %rdi
    mov %r12, %rsi
    jmp .Lremaining
.Lget_zero:
    xor %edi, %edi
    lea observed(%rip), %rsi
    SYS(GETITIMER)
    test %rax, %rax
    jne .Ldiag_79
    lea observed(%rip), %rdi
.Lzero:
    mov (%rdi), %rax
    or 8(%rdi), %rax
    or 16(%rdi), %rax
    or 24(%rdi), %rax
    jne .Ldiag_80
    ret
.Lremaining:
    mov (%rsi), %rax
    cmp (%rdi), %rax
    jne .Ldiag_81
    mov 8(%rsi), %rax
    cmp 8(%rdi), %rax
    jne .Ldiag_82
    cmpq $1000000, 24(%rdi)      /* Unsigned comparison also rejects negative. */
    jae .Ldiag_83
    mov 16(%rsi), %rax
    sub $120, %rax
    cmp %rax, 16(%rdi)
    jl .Ldiag_84
    imul $1000000, 16(%rdi), %rax
    add 24(%rdi), %rax
    imul $1000000, 16(%rsi), %r8
    add 24(%rsi), %r8
    cmp %r8, %rax
    ja .Ldiag_85
    ret
.Lsentinel:
    movq $-1, old_value(%rip)
    movq $-1, old_value+8(%rip)
    movq $-1, old_value+16(%rip)
    movq $-1, old_value+24(%rip)
    ret
.Luntouched:
    cmpq $-1, old_value(%rip)
    jne .Ldiag_86
    cmpq $-1, old_value+8(%rip)
    jne .Ldiag_87
    cmpq $-1, old_value+16(%rip)
    jne .Ldiag_88
    cmpq $-1, old_value+24(%rip)
    jne .Ldiag_89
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
    jne .Ldiag_90
    xor %edi, %edi
    mov %r12, %rsi
    xor %edx, %edx
    SYS(SETITIMER)
    test %rax, %rax
    jne .Ldiag_91
    xor %edi, %edi
    SYS(ALARM)
    mov %rax, rounded(%rip)
    mov $1, %edi
    lea after_time(%rip), %rsi
    SYS(CLOCK_GETTIME)
    test %rax, %rax
    jne .Ldiag_92
    mov after_time(%rip), %r8
    sub before_time(%rip), %r8
    imul $1000000000, %r8, %r8
    add after_time+8(%rip), %r8
    sub before_time+8(%rip), %r8
    js .Ldiag_93
    movabs $120000000000, %rax
    cmp %rax, %r8
    ja .Ldiag_94
    imul $1000000000, 16(%r12), %r9
    imul $1000, 24(%r12), %rax
    add %rax, %r9
    mov %r9, %rax
    sub %r8, %rax
    call .Lround_ns
    cmp %rax, rounded(%rip)
    jb .Ldiag_95
    mov %r9, %rax
    call .Lround_ns
    cmp %rax, rounded(%rip)
    ja .Ldiag_96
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
    jne .Ldiag_97
    cmpl $14, (%rsi)
    jne .Ldiag_98
    cmpl $0, 4(%rsi)
    jne .Ldiag_99
    cmpl $128, 8(%rsi)          /* SI_KERNEL from real ITIMER_REAL expiry. */
    jne .Ldiag_100
    cmpl $0, 16(%rsi)          /* Kernel-origin si_pid/si_uid. */
    jne .Ldiag_101
    cmpl $0, 20(%rsi)
    jne .Ldiag_102
    mov %rsp, %rax
    and $15, %eax
    cmp $8, %eax
    jne .Ldiag_103
    lea .Lafter_read(%rip), %rax
    cmp %rax, 168(%rdx)
    jne .Ldiag_104
    cmpq $-4, 144(%rdx)         /* Frame contains the actual read EINTR. */
    jne .Ldiag_105
    mov saved_sp(%rip), %rax
    cmp %rax, 160(%rdx)
    jne .Ldiag_106
    cmpq $66048, 296(%rdx)
    jne .Ldiag_107
    cmpq $0x12345678, 128(%rdx)
    jne .Ldiag_108
    cmpq $0x3456789a, 72(%rdx)
    jne .Ldiag_109
    xor %edi, %edi
    xor %esi, %esi
    lea observed_mask(%rip), %rdx
    mov $8, %r10d
    SYS(RT_SIGPROCMASK)
    test %rax, %rax
    jne .Ldiag_110
    cmpq $76288, observed_mask(%rip) /* USR1|USR2|ALRM|CHLD. */
    jne .Ldiag_111
    incq signal_count(%rip)
    cmpq $1, signal_count(%rip)
    jne .Ldiag_112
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

/* Each original failure edge has a unique exit status and a stderr check line.
 * No instructions on a successful path differ from the source fixture. */
.section .text
.Ldiag_1:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_1(%rip), %rsi
    mov $.Ldiag_len_1, %edx
    syscall
    mov $41, %r15d
    jmp .Lfinish
.Ldiag_2:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_2(%rip), %rsi
    mov $.Ldiag_len_2, %edx
    syscall
    mov $42, %r15d
    jmp .Lfinish
.Ldiag_3:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_3(%rip), %rsi
    mov $.Ldiag_len_3, %edx
    syscall
    mov $43, %r15d
    jmp .Lfinish
.Ldiag_4:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_4(%rip), %rsi
    mov $.Ldiag_len_4, %edx
    syscall
    mov $44, %r15d
    jmp .Lfinish
.Ldiag_5:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_5(%rip), %rsi
    mov $.Ldiag_len_5, %edx
    syscall
    mov $45, %r15d
    jmp .Lfinish
.Ldiag_6:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_6(%rip), %rsi
    mov $.Ldiag_len_6, %edx
    syscall
    mov $46, %r15d
    jmp .Lfinish
.Ldiag_7:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_7(%rip), %rsi
    mov $.Ldiag_len_7, %edx
    syscall
    mov $47, %r15d
    jmp .Lfinish
.Ldiag_8:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_8(%rip), %rsi
    mov $.Ldiag_len_8, %edx
    syscall
    mov $48, %r15d
    jmp .Lfinish
.Ldiag_9:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_9(%rip), %rsi
    mov $.Ldiag_len_9, %edx
    syscall
    mov $49, %r15d
    jmp .Lfinish
.Ldiag_10:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_10(%rip), %rsi
    mov $.Ldiag_len_10, %edx
    syscall
    mov $50, %r15d
    jmp .Lfinish
.Ldiag_11:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_11(%rip), %rsi
    mov $.Ldiag_len_11, %edx
    syscall
    mov $51, %r15d
    jmp .Lfinish
.Ldiag_12:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_12(%rip), %rsi
    mov $.Ldiag_len_12, %edx
    syscall
    mov $52, %r15d
    jmp .Lfinish
.Ldiag_13:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_13(%rip), %rsi
    mov $.Ldiag_len_13, %edx
    syscall
    mov $53, %r15d
    jmp .Lfinish
.Ldiag_14:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_14(%rip), %rsi
    mov $.Ldiag_len_14, %edx
    syscall
    mov $54, %r15d
    jmp .Lfinish
.Ldiag_15:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_15(%rip), %rsi
    mov $.Ldiag_len_15, %edx
    syscall
    mov $55, %r15d
    jmp .Lfinish
.Ldiag_16:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_16(%rip), %rsi
    mov $.Ldiag_len_16, %edx
    syscall
    mov $56, %r15d
    jmp .Lfinish
.Ldiag_17:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_17(%rip), %rsi
    mov $.Ldiag_len_17, %edx
    syscall
    mov $57, %r15d
    jmp .Lfinish
.Ldiag_18:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_18(%rip), %rsi
    mov $.Ldiag_len_18, %edx
    syscall
    mov $58, %r15d
    jmp .Lfinish
.Ldiag_19:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_19(%rip), %rsi
    mov $.Ldiag_len_19, %edx
    syscall
    mov $59, %r15d
    jmp .Lfinish
.Ldiag_20:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_20(%rip), %rsi
    mov $.Ldiag_len_20, %edx
    syscall
    mov $60, %r15d
    jmp .Lfinish
.Ldiag_21:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_21(%rip), %rsi
    mov $.Ldiag_len_21, %edx
    syscall
    mov $61, %r15d
    jmp .Lfinish
.Ldiag_22:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_22(%rip), %rsi
    mov $.Ldiag_len_22, %edx
    syscall
    mov $62, %r15d
    jmp .Lfinish
.Ldiag_23:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_23(%rip), %rsi
    mov $.Ldiag_len_23, %edx
    syscall
    mov $63, %r15d
    jmp .Lfinish
.Ldiag_24:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_24(%rip), %rsi
    mov $.Ldiag_len_24, %edx
    syscall
    mov $64, %r15d
    jmp .Lfinish
.Ldiag_25:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_25(%rip), %rsi
    mov $.Ldiag_len_25, %edx
    syscall
    mov $65, %r15d
    jmp .Lfinish
.Ldiag_26:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_26(%rip), %rsi
    mov $.Ldiag_len_26, %edx
    syscall
    mov $66, %r15d
    jmp .Lfinish
.Ldiag_27:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_27(%rip), %rsi
    mov $.Ldiag_len_27, %edx
    syscall
    mov $67, %r15d
    jmp .Lfinish
.Ldiag_28:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_28(%rip), %rsi
    mov $.Ldiag_len_28, %edx
    syscall
    mov $68, %r15d
    jmp .Lfinish
.Ldiag_29:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_29(%rip), %rsi
    mov $.Ldiag_len_29, %edx
    syscall
    mov $69, %r15d
    jmp .Lfinish
.Ldiag_30:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_30(%rip), %rsi
    mov $.Ldiag_len_30, %edx
    syscall
    mov $70, %r15d
    jmp .Lfinish
.Ldiag_31:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_31(%rip), %rsi
    mov $.Ldiag_len_31, %edx
    syscall
    mov $71, %r15d
    jmp .Lfinish
.Ldiag_32:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_32(%rip), %rsi
    mov $.Ldiag_len_32, %edx
    syscall
    mov $72, %r15d
    jmp .Lfinish
.Ldiag_33:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_33(%rip), %rsi
    mov $.Ldiag_len_33, %edx
    syscall
    mov $73, %r15d
    jmp .Lfinish
.Ldiag_34:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_34(%rip), %rsi
    mov $.Ldiag_len_34, %edx
    syscall
    mov $74, %r15d
    jmp .Lfinish
.Ldiag_35:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_35(%rip), %rsi
    mov $.Ldiag_len_35, %edx
    syscall
    mov $75, %r15d
    jmp .Lfinish
.Ldiag_36:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_36(%rip), %rsi
    mov $.Ldiag_len_36, %edx
    syscall
    mov $76, %r15d
    jmp .Lfinish
.Ldiag_37:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_37(%rip), %rsi
    mov $.Ldiag_len_37, %edx
    syscall
    mov $77, %r15d
    jmp .Lfinish
.Ldiag_38:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_38(%rip), %rsi
    mov $.Ldiag_len_38, %edx
    syscall
    mov $78, %r15d
    jmp .Lfinish
.Ldiag_39:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_39(%rip), %rsi
    mov $.Ldiag_len_39, %edx
    syscall
    mov $79, %r15d
    jmp .Lfinish
.Ldiag_40:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_40(%rip), %rsi
    mov $.Ldiag_len_40, %edx
    syscall
    mov $80, %r15d
    jmp .Lfinish
.Ldiag_41:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_41(%rip), %rsi
    mov $.Ldiag_len_41, %edx
    syscall
    mov $81, %r15d
    jmp .Lfinish
.Ldiag_42:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_42(%rip), %rsi
    mov $.Ldiag_len_42, %edx
    syscall
    mov $82, %r15d
    jmp .Lfinish
.Ldiag_43:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_43(%rip), %rsi
    mov $.Ldiag_len_43, %edx
    syscall
    mov $83, %r15d
    jmp .Lfinish
.Ldiag_44:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_44(%rip), %rsi
    mov $.Ldiag_len_44, %edx
    syscall
    mov $84, %r15d
    jmp .Lfinish
.Ldiag_45:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_45(%rip), %rsi
    mov $.Ldiag_len_45, %edx
    syscall
    mov $85, %r15d
    jmp .Lfinish
.Ldiag_46:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_46(%rip), %rsi
    mov $.Ldiag_len_46, %edx
    syscall
    mov $86, %r15d
    jmp .Lfinish
.Ldiag_47:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_47(%rip), %rsi
    mov $.Ldiag_len_47, %edx
    syscall
    mov $87, %r15d
    jmp .Lfinish
.Ldiag_48:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_48(%rip), %rsi
    mov $.Ldiag_len_48, %edx
    syscall
    mov $88, %r15d
    jmp .Lfinish
.Ldiag_49:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_49(%rip), %rsi
    mov $.Ldiag_len_49, %edx
    syscall
    mov $89, %r15d
    jmp .Lfinish
.Ldiag_50:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_50(%rip), %rsi
    mov $.Ldiag_len_50, %edx
    syscall
    mov $90, %r15d
    jmp .Lfinish
.Ldiag_51:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_51(%rip), %rsi
    mov $.Ldiag_len_51, %edx
    syscall
    mov $91, %r15d
    jmp .Lfinish
.Ldiag_52:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_52(%rip), %rsi
    mov $.Ldiag_len_52, %edx
    syscall
    mov $92, %r15d
    jmp .Lfinish
.Ldiag_53:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_53(%rip), %rsi
    mov $.Ldiag_len_53, %edx
    syscall
    mov $93, %r15d
    jmp .Lfinish
.Ldiag_54:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_54(%rip), %rsi
    mov $.Ldiag_len_54, %edx
    syscall
    mov $94, %r15d
    jmp .Lfinish
.Ldiag_55:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_55(%rip), %rsi
    mov $.Ldiag_len_55, %edx
    syscall
    mov $95, %r15d
    jmp .Lfinish
.Ldiag_56:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_56(%rip), %rsi
    mov $.Ldiag_len_56, %edx
    syscall
    mov $96, %r15d
    jmp .Lfinish
.Ldiag_57:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_57(%rip), %rsi
    mov $.Ldiag_len_57, %edx
    syscall
    mov $97, %r15d
    jmp .Lfinish
.Ldiag_58:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_58(%rip), %rsi
    mov $.Ldiag_len_58, %edx
    syscall
    mov $98, %r15d
    jmp .Lfinish
.Ldiag_59:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_59(%rip), %rsi
    mov $.Ldiag_len_59, %edx
    syscall
    mov $99, %r15d
    jmp .Lfinish
.Ldiag_60:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_60(%rip), %rsi
    mov $.Ldiag_len_60, %edx
    syscall
    mov $100, %r15d
    jmp .Lfinish
.Ldiag_61:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_61(%rip), %rsi
    mov $.Ldiag_len_61, %edx
    syscall
    mov $101, %r15d
    jmp .Lfinish
.Ldiag_62:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_62(%rip), %rsi
    mov $.Ldiag_len_62, %edx
    syscall
    mov $102, %r15d
    jmp .Lfinish
.Ldiag_63:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_63(%rip), %rsi
    mov $.Ldiag_len_63, %edx
    syscall
    mov $103, %r15d
    jmp .Lfinish
.Ldiag_64:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_64(%rip), %rsi
    mov $.Ldiag_len_64, %edx
    syscall
    mov $104, %r15d
    jmp .Lfinish
.Ldiag_65:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_65(%rip), %rsi
    mov $.Ldiag_len_65, %edx
    syscall
    mov $105, %r15d
    jmp .Lfinish
.Ldiag_66:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_66(%rip), %rsi
    mov $.Ldiag_len_66, %edx
    syscall
    mov $106, %r15d
    jmp .Lfinish
.Ldiag_67:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_67(%rip), %rsi
    mov $.Ldiag_len_67, %edx
    syscall
    mov $107, %r15d
    jmp .Lfinish
.Ldiag_68:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_68(%rip), %rsi
    mov $.Ldiag_len_68, %edx
    syscall
    mov $108, %r15d
    jmp .Lfinish
.Ldiag_69:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_69(%rip), %rsi
    mov $.Ldiag_len_69, %edx
    syscall
    mov $109, %r15d
    jmp .Lfinish
.Ldiag_70:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_70(%rip), %rsi
    mov $.Ldiag_len_70, %edx
    syscall
    mov $110, %r15d
    jmp .Lfinish
.Ldiag_71:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_71(%rip), %rsi
    mov $.Ldiag_len_71, %edx
    syscall
    mov $111, %r15d
    jmp .Lfinish
.Ldiag_72:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_72(%rip), %rsi
    mov $.Ldiag_len_72, %edx
    syscall
    mov $112, %r15d
    jmp .Lfinish
.Ldiag_73:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_73(%rip), %rsi
    mov $.Ldiag_len_73, %edx
    syscall
    mov $113, %r15d
    jmp .Lfinish
.Ldiag_74:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_74(%rip), %rsi
    mov $.Ldiag_len_74, %edx
    syscall
    mov $114, %r15d
    jmp .Lfinish
.Ldiag_76:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_76(%rip), %rsi
    mov $.Ldiag_len_76, %edx
    syscall
    mov $116, %r15d
    jmp .Lfinish
.Ldiag_78:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_78(%rip), %rsi
    mov $.Ldiag_len_78, %edx
    syscall
    mov $118, %r15d
    jmp .Lfinish
.Ldiag_79:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_79(%rip), %rsi
    mov $.Ldiag_len_79, %edx
    syscall
    mov $119, %r15d
    jmp .Lfinish
.Ldiag_80:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_80(%rip), %rsi
    mov $.Ldiag_len_80, %edx
    syscall
    mov $120, %r15d
    jmp .Lfinish
.Ldiag_81:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_81(%rip), %rsi
    mov $.Ldiag_len_81, %edx
    syscall
    mov $121, %r15d
    jmp .Lfinish
.Ldiag_82:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_82(%rip), %rsi
    mov $.Ldiag_len_82, %edx
    syscall
    mov $122, %r15d
    jmp .Lfinish
.Ldiag_83:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_83(%rip), %rsi
    mov $.Ldiag_len_83, %edx
    syscall
    mov $123, %r15d
    jmp .Lfinish
.Ldiag_84:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_84(%rip), %rsi
    mov $.Ldiag_len_84, %edx
    syscall
    mov $124, %r15d
    jmp .Lfinish
.Ldiag_85:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_85(%rip), %rsi
    mov $.Ldiag_len_85, %edx
    syscall
    mov $125, %r15d
    jmp .Lfinish
.Ldiag_86:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_86(%rip), %rsi
    mov $.Ldiag_len_86, %edx
    syscall
    mov $126, %r15d
    jmp .Lfinish
.Ldiag_87:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_87(%rip), %rsi
    mov $.Ldiag_len_87, %edx
    syscall
    mov $127, %r15d
    jmp .Lfinish
.Ldiag_88:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_88(%rip), %rsi
    mov $.Ldiag_len_88, %edx
    syscall
    mov $128, %r15d
    jmp .Lfinish
.Ldiag_89:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_89(%rip), %rsi
    mov $.Ldiag_len_89, %edx
    syscall
    mov $129, %r15d
    jmp .Lfinish
.Ldiag_90:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_90(%rip), %rsi
    mov $.Ldiag_len_90, %edx
    syscall
    mov $130, %r15d
    jmp .Lfinish
.Ldiag_91:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_91(%rip), %rsi
    mov $.Ldiag_len_91, %edx
    syscall
    mov $131, %r15d
    jmp .Lfinish
.Ldiag_92:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_92(%rip), %rsi
    mov $.Ldiag_len_92, %edx
    syscall
    mov $132, %r15d
    jmp .Lfinish
.Ldiag_93:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_93(%rip), %rsi
    mov $.Ldiag_len_93, %edx
    syscall
    mov $133, %r15d
    jmp .Lfinish
.Ldiag_94:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_94(%rip), %rsi
    mov $.Ldiag_len_94, %edx
    syscall
    mov $134, %r15d
    jmp .Lfinish
.Ldiag_95:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_95(%rip), %rsi
    mov $.Ldiag_len_95, %edx
    syscall
    mov $135, %r15d
    jmp .Lfinish
.Ldiag_96:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_96(%rip), %rsi
    mov $.Ldiag_len_96, %edx
    syscall
    mov $136, %r15d
    jmp .Lfinish
.Ldiag_97:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_97(%rip), %rsi
    mov $.Ldiag_len_97, %edx
    syscall
    mov $137, %r15d
    jmp .Lfinish
.Ldiag_98:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_98(%rip), %rsi
    mov $.Ldiag_len_98, %edx
    syscall
    mov $138, %r15d
    jmp .Lfinish
.Ldiag_99:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_99(%rip), %rsi
    mov $.Ldiag_len_99, %edx
    syscall
    mov $139, %r15d
    jmp .Lfinish
.Ldiag_100:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_100(%rip), %rsi
    mov $.Ldiag_len_100, %edx
    syscall
    mov $140, %r15d
    jmp .Lfinish
.Ldiag_101:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_101(%rip), %rsi
    mov $.Ldiag_len_101, %edx
    syscall
    mov $141, %r15d
    jmp .Lfinish
.Ldiag_102:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_102(%rip), %rsi
    mov $.Ldiag_len_102, %edx
    syscall
    mov $142, %r15d
    jmp .Lfinish
.Ldiag_103:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_103(%rip), %rsi
    mov $.Ldiag_len_103, %edx
    syscall
    mov $143, %r15d
    jmp .Lfinish
.Ldiag_104:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_104(%rip), %rsi
    mov $.Ldiag_len_104, %edx
    syscall
    mov $144, %r15d
    jmp .Lfinish
.Ldiag_105:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_105(%rip), %rsi
    mov $.Ldiag_len_105, %edx
    syscall
    mov $145, %r15d
    jmp .Lfinish
.Ldiag_106:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_106(%rip), %rsi
    mov $.Ldiag_len_106, %edx
    syscall
    mov $146, %r15d
    jmp .Lfinish
.Ldiag_107:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_107(%rip), %rsi
    mov $.Ldiag_len_107, %edx
    syscall
    mov $147, %r15d
    jmp .Lfinish
.Ldiag_108:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_108(%rip), %rsi
    mov $.Ldiag_len_108, %edx
    syscall
    mov $148, %r15d
    jmp .Lfinish
.Ldiag_109:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_109(%rip), %rsi
    mov $.Ldiag_len_109, %edx
    syscall
    mov $149, %r15d
    jmp .Lfinish
.Ldiag_110:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_110(%rip), %rsi
    mov $.Ldiag_len_110, %edx
    syscall
    mov $150, %r15d
    jmp .Lfinish
.Ldiag_111:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_111(%rip), %rsi
    mov $.Ldiag_len_111, %edx
    syscall
    mov $151, %r15d
    jmp .Lfinish
.Ldiag_112:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_112(%rip), %rsi
    mov $.Ldiag_len_112, %edx
    syscall
    mov $152, %r15d
    jmp .Lfinish
.section .rodata
.Ldiag_msg_1:
    .ascii "DIAG: process_timer_abi check 1 _start line 29: test %rax, %rax\n"
.set .Ldiag_len_1, .-.Ldiag_msg_1
.Ldiag_msg_2:
    .ascii "DIAG: process_timer_abi check 2 _start line 40: test %rax, %rax\n"
.set .Ldiag_len_2, .-.Ldiag_msg_2
.Ldiag_msg_3:
    .ascii "DIAG: process_timer_abi check 3 _start line 46: test %rax, %rax\n"
.set .Ldiag_len_3, .-.Ldiag_msg_3
.Ldiag_msg_4:
    .ascii "DIAG: process_timer_abi check 4 _start line 53: test %rax, %rax\n"
.set .Ldiag_len_4, .-.Ldiag_msg_4
.Ldiag_msg_5:
    .ascii "DIAG: process_timer_abi check 5 _start line 61: test %rax, %rax\n"
.set .Ldiag_len_5, .-.Ldiag_msg_5
.Ldiag_msg_6:
    .ascii "DIAG: process_timer_abi check 6 _start line 73: test %rax, %rax\n"
.set .Ldiag_len_6, .-.Ldiag_msg_6
.Ldiag_msg_7:
    .ascii "DIAG: process_timer_abi check 7 _start line 86: test %rax, %rax\n"
.set .Ldiag_len_7, .-.Ldiag_msg_7
.Ldiag_msg_8:
    .ascii "DIAG: process_timer_abi check 8 _start line 98: test %rax, %rax\n"
.set .Ldiag_len_8, .-.Ldiag_msg_8
.Ldiag_msg_9:
    .ascii "DIAG: process_timer_abi check 9 _start line 104: test %rax, %rax\n"
.set .Ldiag_len_9, .-.Ldiag_msg_9
.Ldiag_msg_10:
    .ascii "DIAG: process_timer_abi check 10 _start line 116: cmp $-22, %rax\n"
.set .Ldiag_len_10, .-.Ldiag_msg_10
.Ldiag_msg_11:
    .ascii "DIAG: process_timer_abi check 11 _start line 122: cmp $-22, %rax\n"
.set .Ldiag_len_11, .-.Ldiag_msg_11
.Ldiag_msg_12:
    .ascii "DIAG: process_timer_abi check 12 _start line 127: cmp $-14, %rax\n"
.set .Ldiag_len_12, .-.Ldiag_msg_12
.Ldiag_msg_13:
    .ascii "DIAG: process_timer_abi check 13 _start line 132: cmp $-14, %rax\n"
.set .Ldiag_len_13, .-.Ldiag_msg_13
.Ldiag_msg_14:
    .ascii "DIAG: process_timer_abi check 14 _start line 140: test %rax, %rax\n"
.set .Ldiag_len_14, .-.Ldiag_msg_14
.Ldiag_msg_15:
    .ascii "DIAG: process_timer_abi check 15 .Linvalid_set line 151: cmp 16(%r13), %rax\n"
.set .Ldiag_len_15, .-.Ldiag_msg_15
.Ldiag_msg_16:
    .ascii "DIAG: process_timer_abi check 16 .Lcpu_policy line 170: cmp $-95, %rax\n"
.set .Ldiag_len_16, .-.Ldiag_msg_16
.Ldiag_msg_17:
    .ascii "DIAG: process_timer_abi check 17 .Lcpu_policy line 176: cmp $-95, %rax\n"
.set .Ldiag_len_17, .-.Ldiag_msg_17
.Ldiag_msg_18:
    .ascii "DIAG: process_timer_abi check 18 .Lcpu_policy line 183: cmp $-95, %rax\n"
.set .Ldiag_len_18, .-.Ldiag_msg_18
.Ldiag_msg_19:
    .ascii "DIAG: process_timer_abi check 19 .Lcpu_policy line 189: cmp $-95, %rax\n"
.set .Ldiag_len_19, .-.Ldiag_msg_19
.Ldiag_msg_20:
    .ascii "DIAG: process_timer_abi check 20 .Lcpu_policy line 196: cmp $-14, %rax\n"
.set .Ldiag_len_20, .-.Ldiag_msg_20
.Ldiag_msg_21:
    .ascii "DIAG: process_timer_abi check 21 .Lcpu_policy line 202: cmp $-22, %rax\n"
.set .Ldiag_len_21, .-.Ldiag_msg_21
.Ldiag_msg_22:
    .ascii "DIAG: process_timer_abi check 22 .Lcpu_policy line 208: cmp $-22, %rax\n"
.set .Ldiag_len_22, .-.Ldiag_msg_22
.Ldiag_msg_23:
    .ascii "DIAG: process_timer_abi check 23 .Lcpu_stock line 224: test %rax, %rax\n"
.set .Ldiag_len_23, .-.Ldiag_msg_23
.Ldiag_msg_24:
    .ascii "DIAG: process_timer_abi check 24 .Lcpu_stock line 234: test %rax, %rax\n"
.set .Ldiag_len_24, .-.Ldiag_msg_24
.Ldiag_msg_25:
    .ascii "DIAG: process_timer_abi check 25 .Lcpu_stock line 243: test %rax, %rax\n"
.set .Ldiag_len_25, .-.Ldiag_msg_25
.Ldiag_msg_26:
    .ascii "DIAG: process_timer_abi check 26 .Lcpu_stock line 254: test %rax, %rax\n"
.set .Ldiag_len_26, .-.Ldiag_msg_26
.Ldiag_msg_27:
    .ascii "DIAG: process_timer_abi check 27 .Lcpu_stock line 262: test %rax, %rax\n"
.set .Ldiag_len_27, .-.Ldiag_msg_27
.Ldiag_msg_28:
    .ascii "DIAG: process_timer_abi check 28 .Lcpu_stock line 279: cmp $-14, %rax\n"
.set .Ldiag_len_28, .-.Ldiag_msg_28
.Ldiag_msg_29:
    .ascii "DIAG: process_timer_abi check 29 .Lcpu_stock line 288: cmp $-14, %rax\n"
.set .Ldiag_len_29, .-.Ldiag_msg_29
.Ldiag_msg_30:
    .ascii "DIAG: process_timer_abi check 30 .Lcpu_stock line 296: cmp $-14, %rax\n"
.set .Ldiag_len_30, .-.Ldiag_msg_30
.Ldiag_msg_31:
    .ascii "DIAG: process_timer_abi check 31 .Lcpu_stock line 304: test %rax, %rax\n"
.set .Ldiag_len_31, .-.Ldiag_msg_31
.Ldiag_msg_32:
    .ascii "DIAG: process_timer_abi check 32 .Lcpu_stock line 312: cmp %rdx, %rax\n"
.set .Ldiag_len_32, .-.Ldiag_msg_32
.Ldiag_msg_33:
    .ascii "DIAG: process_timer_abi check 33 .Lcpu_stock line 315: cmp %rdx, %rax\n"
.set .Ldiag_len_33, .-.Ldiag_msg_33
.Ldiag_msg_34:
    .ascii "DIAG: process_timer_abi check 34 .Lcpu_stock line 324: test %rax, %rax\n"
.set .Ldiag_len_34, .-.Ldiag_msg_34
.Ldiag_msg_35:
    .ascii "DIAG: process_timer_abi check 35 .Lcpu_stock line 328: cmp $3601, %rax\n"
.set .Ldiag_len_35, .-.Ldiag_msg_35
.Ldiag_msg_36:
    .ascii "DIAG: process_timer_abi check 36 .Lcpu_stock line 330: cmp $3480, %rax\n"
.set .Ldiag_len_36, .-.Ldiag_msg_36
.Ldiag_msg_37:
    .ascii "DIAG: process_timer_abi check 37 .Lcpu_stock line 336: cmp $3600, %rax\n"
.set .Ldiag_len_37, .-.Ldiag_msg_37
.Ldiag_msg_38:
    .ascii "DIAG: process_timer_abi check 38 .Lcpu_stock line 338: cmp $3480, %rax\n"
.set .Ldiag_len_38, .-.Ldiag_msg_38
.Ldiag_msg_39:
    .ascii "DIAG: process_timer_abi check 39 .Lcpu_stock line 356: test %rax, %rax\n"
.set .Ldiag_len_39, .-.Ldiag_msg_39
.Ldiag_msg_40:
    .ascii "DIAG: process_timer_abi check 40 .Lcpu_stock line 364: test %rax, %rax\n"
.set .Ldiag_len_40, .-.Ldiag_msg_40
.Ldiag_msg_41:
    .ascii "DIAG: process_timer_abi check 41 .Lcpu_stock line 373: cmp active_child(%rip), %rax\n"
.set .Ldiag_len_41, .-.Ldiag_msg_41
.Ldiag_msg_42:
    .ascii "DIAG: process_timer_abi check 42 .Lcpu_stock line 376: cmpl $0, child_status(%rip)\n"
.set .Ldiag_len_42, .-.Ldiag_msg_42
.Ldiag_msg_43:
    .ascii "DIAG: process_timer_abi check 43 .Lcpu_stock line 385: test %rax, %rax\n"
.set .Ldiag_len_43, .-.Ldiag_msg_43
.Ldiag_msg_44:
    .ascii "DIAG: process_timer_abi check 44 .Lcpu_stock line 393: test %rax, %rax\n"
.set .Ldiag_len_44, .-.Ldiag_msg_44
.Ldiag_msg_45:
    .ascii "DIAG: process_timer_abi check 45 .Lcpu_stock line 401: test %rax, %rax\n"
.set .Ldiag_len_45, .-.Ldiag_msg_45
.Ldiag_msg_46:
    .ascii "DIAG: process_timer_abi check 46 .Lcpu_stock line 405: test %rax, %rax\n"
.set .Ldiag_len_46, .-.Ldiag_msg_46
.Ldiag_msg_47:
    .ascii "DIAG: process_timer_abi check 47 .Lafter_read line 429: mov $35, %r15d\n"
.set .Ldiag_len_47, .-.Ldiag_msg_47
.Ldiag_msg_48:
    .ascii "DIAG: process_timer_abi check 48 .Lafter_read line 431: cmp $-4, %rax\n"
.set .Ldiag_len_48, .-.Ldiag_msg_48
.Ldiag_msg_49:
    .ascii "DIAG: process_timer_abi check 49 .Lafter_read line 433: cmpq $35, returned_r15(%rip)\n"
.set .Ldiag_len_49, .-.Ldiag_msg_49
.Ldiag_msg_50:
    .ascii "DIAG: process_timer_abi check 50 .Lafter_read line 435: cmp saved_flags(%rip), %r11\n"
.set .Ldiag_len_50, .-.Ldiag_msg_50
.Ldiag_msg_51:
    .ascii "DIAG: process_timer_abi check 51 .Lafter_read line 438: cmp returned_flags(%rip), %rax\n"
.set .Ldiag_len_51, .-.Ldiag_msg_51
.Ldiag_msg_52:
    .ascii "DIAG: process_timer_abi check 52 .Lafter_read line 441: cmp %rax, %rcx\n"
.set .Ldiag_len_52, .-.Ldiag_msg_52
.Ldiag_msg_53:
    .ascii "DIAG: process_timer_abi check 53 .Lafter_read line 443: cmp saved_sp(%rip), %rsp\n"
.set .Ldiag_len_53, .-.Ldiag_msg_53
.Ldiag_msg_54:
    .ascii "DIAG: process_timer_abi check 54 .Lafter_read line 445: cmpq $0x51525354, (%rsp)\n"
.set .Ldiag_len_54, .-.Ldiag_msg_54
.Ldiag_msg_55:
    .ascii "DIAG: process_timer_abi check 55 .Lafter_read line 447: cmp $0x12345678, %rbx\n"
.set .Ldiag_len_55, .-.Ldiag_msg_55
.Ldiag_msg_56:
    .ascii "DIAG: process_timer_abi check 56 .Lafter_read line 449: cmp $0x23456789, %rbp\n"
.set .Ldiag_len_56, .-.Ldiag_msg_56
.Ldiag_msg_57:
    .ascii "DIAG: process_timer_abi check 57 .Lafter_read line 451: cmp $0x3456789a, %r12\n"
.set .Ldiag_len_57, .-.Ldiag_msg_57
.Ldiag_msg_58:
    .ascii "DIAG: process_timer_abi check 58 .Lafter_read line 453: cmp $0x456789ab, %r13\n"
.set .Ldiag_len_58, .-.Ldiag_msg_58
.Ldiag_msg_59:
    .ascii "DIAG: process_timer_abi check 59 .Lafter_read line 455: cmp $0x56789abc, %r14\n"
.set .Ldiag_len_59, .-.Ldiag_msg_59
.Ldiag_msg_60:
    .ascii "DIAG: process_timer_abi check 60 .Lafter_read line 457: cmp $0x6789abcd, %r8\n"
.set .Ldiag_len_60, .-.Ldiag_msg_60
.Ldiag_msg_61:
    .ascii "DIAG: process_timer_abi check 61 .Lafter_read line 459: cmp $0x789abcde, %r9\n"
.set .Ldiag_len_61, .-.Ldiag_msg_61
.Ldiag_msg_62:
    .ascii "DIAG: process_timer_abi check 62 .Lafter_read line 462: cmp %rax, %rdi\n"
.set .Ldiag_len_62, .-.Ldiag_msg_62
.Ldiag_msg_63:
    .ascii "DIAG: process_timer_abi check 63 .Lafter_read line 465: cmp %rax, %rsi\n"
.set .Ldiag_len_63, .-.Ldiag_msg_63
.Ldiag_msg_64:
    .ascii "DIAG: process_timer_abi check 64 .Lafter_read line 467: cmp $1, %rdx\n"
.set .Ldiag_len_64, .-.Ldiag_msg_64
.Ldiag_msg_65:
    .ascii "DIAG: process_timer_abi check 65 .Lafter_read line 469: cmp $0x24681357, %r10\n"
.set .Ldiag_len_65, .-.Ldiag_msg_65
.Ldiag_msg_66:
    .ascii "DIAG: process_timer_abi check 66 .Lafter_read line 471: cmpq $1, signal_count(%rip)\n"
.set .Ldiag_len_66, .-.Ldiag_msg_66
.Ldiag_msg_67:
    .ascii "DIAG: process_timer_abi check 67 .Lafter_read line 473: cmpb $0x5a, pipe_byte(%rip)\n"
.set .Ldiag_len_67, .-.Ldiag_msg_67
.Ldiag_msg_68:
    .ascii "DIAG: process_timer_abi check 68 .Lafter_read line 481: test %rax, %rax\n"
.set .Ldiag_len_68, .-.Ldiag_msg_68
.Ldiag_msg_69:
    .ascii "DIAG: process_timer_abi check 69 .Lafter_read line 483: cmpq $66048, observed_mask(%rip)\n"
.set .Ldiag_len_69, .-.Ldiag_msg_69
.Ldiag_msg_70:
    .ascii "DIAG: process_timer_abi check 70 .Lafter_read line 490: test %rax, %rax\n"
.set .Ldiag_len_70, .-.Ldiag_msg_70
.Ldiag_msg_71:
    .ascii "DIAG: process_timer_abi check 71 .Lafter_read line 495: test %rax, %rax\n"
.set .Ldiag_len_71, .-.Ldiag_msg_71
.Ldiag_msg_72:
    .ascii "DIAG: process_timer_abi check 72 .Lafter_read line 500: test %rax, %rax\n"
.set .Ldiag_len_72, .-.Ldiag_msg_72
.Ldiag_msg_73:
    .ascii "DIAG: process_timer_abi check 73 .Lafter_read line 508: test %rax, %rax\n"
.set .Ldiag_len_73, .-.Ldiag_msg_73
.Ldiag_msg_74:
    .ascii "DIAG: process_timer_abi check 74 .Lafter_read line 513: test %rax, %rax\n"
.set .Ldiag_len_74, .-.Ldiag_msg_74
.Ldiag_msg_76:
    .ascii "DIAG: process_timer_abi check 76 .Lchild line 523: test %rax, %rax\n"
.set .Ldiag_len_76, .-.Ldiag_msg_76
.Ldiag_msg_78:
    .ascii "DIAG: process_timer_abi check 78 .Lget_expected line 533: test %rax, %rax\n"
.set .Ldiag_len_78, .-.Ldiag_msg_78
.Ldiag_msg_79:
    .ascii "DIAG: process_timer_abi check 79 .Lget_zero line 542: test %rax, %rax\n"
.set .Ldiag_len_79, .-.Ldiag_msg_79
.Ldiag_msg_80:
    .ascii "DIAG: process_timer_abi check 80 .Lzero line 549: or 24(%rdi), %rax\n"
.set .Ldiag_len_80, .-.Ldiag_msg_80
.Ldiag_msg_81:
    .ascii "DIAG: process_timer_abi check 81 .Lremaining line 554: cmp (%rdi), %rax\n"
.set .Ldiag_len_81, .-.Ldiag_msg_81
.Ldiag_msg_82:
    .ascii "DIAG: process_timer_abi check 82 .Lremaining line 557: cmp 8(%rdi), %rax\n"
.set .Ldiag_len_82, .-.Ldiag_msg_82
.Ldiag_msg_83:
    .ascii "DIAG: process_timer_abi check 83 .Lremaining line 559: cmpq $1000000, 24(%rdi)\n"
.set .Ldiag_len_83, .-.Ldiag_msg_83
.Ldiag_msg_84:
    .ascii "DIAG: process_timer_abi check 84 .Lremaining line 563: cmp %rax, 16(%rdi)\n"
.set .Ldiag_len_84, .-.Ldiag_msg_84
.Ldiag_msg_85:
    .ascii "DIAG: process_timer_abi check 85 .Lremaining line 569: cmp %r8, %rax\n"
.set .Ldiag_len_85, .-.Ldiag_msg_85
.Ldiag_msg_86:
    .ascii "DIAG: process_timer_abi check 86 .Luntouched line 579: cmpq $-1, old_value(%rip)\n"
.set .Ldiag_len_86, .-.Ldiag_msg_86
.Ldiag_msg_87:
    .ascii "DIAG: process_timer_abi check 87 .Luntouched line 581: cmpq $-1, old_value+8(%rip)\n"
.set .Ldiag_len_87, .-.Ldiag_msg_87
.Ldiag_msg_88:
    .ascii "DIAG: process_timer_abi check 88 .Luntouched line 583: cmpq $-1, old_value+16(%rip)\n"
.set .Ldiag_len_88, .-.Ldiag_msg_88
.Ldiag_msg_89:
    .ascii "DIAG: process_timer_abi check 89 .Luntouched line 585: cmpq $-1, old_value+24(%rip)\n"
.set .Ldiag_len_89, .-.Ldiag_msg_89
.Ldiag_msg_90:
    .ascii "DIAG: process_timer_abi check 90 .Lrounding line 598: test %rax, %rax\n"
.set .Ldiag_len_90, .-.Ldiag_msg_90
.Ldiag_msg_91:
    .ascii "DIAG: process_timer_abi check 91 .Lrounding line 604: test %rax, %rax\n"
.set .Ldiag_len_91, .-.Ldiag_msg_91
.Ldiag_msg_92:
    .ascii "DIAG: process_timer_abi check 92 .Lrounding line 612: test %rax, %rax\n"
.set .Ldiag_len_92, .-.Ldiag_msg_92
.Ldiag_msg_93:
    .ascii "DIAG: process_timer_abi check 93 .Lrounding line 618: sub before_time+8(%rip), %r8\n"
.set .Ldiag_len_93, .-.Ldiag_msg_93
.Ldiag_msg_94:
    .ascii "DIAG: process_timer_abi check 94 .Lrounding line 621: cmp %rax, %r8\n"
.set .Ldiag_len_94, .-.Ldiag_msg_94
.Ldiag_msg_95:
    .ascii "DIAG: process_timer_abi check 95 .Lrounding line 629: cmp %rax, rounded(%rip)\n"
.set .Ldiag_len_95, .-.Ldiag_msg_95
.Ldiag_msg_96:
    .ascii "DIAG: process_timer_abi check 96 .Lrounding line 633: cmp %rax, rounded(%rip)\n"
.set .Ldiag_len_96, .-.Ldiag_msg_96
.Ldiag_msg_97:
    .ascii "DIAG: process_timer_abi check 97 .Lalarm_handler line 696: cmp $14, %edi\n"
.set .Ldiag_len_97, .-.Ldiag_msg_97
.Ldiag_msg_98:
    .ascii "DIAG: process_timer_abi check 98 .Lalarm_handler line 698: cmpl $14, (%rsi)\n"
.set .Ldiag_len_98, .-.Ldiag_msg_98
.Ldiag_msg_99:
    .ascii "DIAG: process_timer_abi check 99 .Lalarm_handler line 700: cmpl $0, 4(%rsi)\n"
.set .Ldiag_len_99, .-.Ldiag_msg_99
.Ldiag_msg_100:
    .ascii "DIAG: process_timer_abi check 100 .Lalarm_handler line 702: cmpl $128, 8(%rsi)\n"
.set .Ldiag_len_100, .-.Ldiag_msg_100
.Ldiag_msg_101:
    .ascii "DIAG: process_timer_abi check 101 .Lalarm_handler line 704: cmpl $0, 16(%rsi)\n"
.set .Ldiag_len_101, .-.Ldiag_msg_101
.Ldiag_msg_102:
    .ascii "DIAG: process_timer_abi check 102 .Lalarm_handler line 706: cmpl $0, 20(%rsi)\n"
.set .Ldiag_len_102, .-.Ldiag_msg_102
.Ldiag_msg_103:
    .ascii "DIAG: process_timer_abi check 103 .Lalarm_handler line 710: cmp $8, %eax\n"
.set .Ldiag_len_103, .-.Ldiag_msg_103
.Ldiag_msg_104:
    .ascii "DIAG: process_timer_abi check 104 .Lalarm_handler line 713: cmp %rax, 168(%rdx)\n"
.set .Ldiag_len_104, .-.Ldiag_msg_104
.Ldiag_msg_105:
    .ascii "DIAG: process_timer_abi check 105 .Lalarm_handler line 715: cmpq $-4, 144(%rdx)\n"
.set .Ldiag_len_105, .-.Ldiag_msg_105
.Ldiag_msg_106:
    .ascii "DIAG: process_timer_abi check 106 .Lalarm_handler line 718: cmp %rax, 160(%rdx)\n"
.set .Ldiag_len_106, .-.Ldiag_msg_106
.Ldiag_msg_107:
    .ascii "DIAG: process_timer_abi check 107 .Lalarm_handler line 720: cmpq $66048, 296(%rdx)\n"
.set .Ldiag_len_107, .-.Ldiag_msg_107
.Ldiag_msg_108:
    .ascii "DIAG: process_timer_abi check 108 .Lalarm_handler line 722: cmpq $0x12345678, 128(%rdx)\n"
.set .Ldiag_len_108, .-.Ldiag_msg_108
.Ldiag_msg_109:
    .ascii "DIAG: process_timer_abi check 109 .Lalarm_handler line 724: cmpq $0x3456789a, 72(%rdx)\n"
.set .Ldiag_len_109, .-.Ldiag_msg_109
.Ldiag_msg_110:
    .ascii "DIAG: process_timer_abi check 110 .Lalarm_handler line 731: test %rax, %rax\n"
.set .Ldiag_len_110, .-.Ldiag_msg_110
.Ldiag_msg_111:
    .ascii "DIAG: process_timer_abi check 111 .Lalarm_handler line 733: cmpq $76288, observed_mask(%rip)\n"
.set .Ldiag_len_111, .-.Ldiag_msg_111
.Ldiag_msg_112:
    .ascii "DIAG: process_timer_abi check 112 .Lalarm_handler line 736: cmpq $1, signal_count(%rip)\n"
.set .Ldiag_len_112, .-.Ldiag_msg_112
