/* Standalone Linux x86-64 signal-frame/altstack/rt_sigreturn qualification.
 * No injected syscall or supervisor protocol. Exit 0 only after both real
 * tgkill(SIGUSR1) and fault(SIGILL) frames restore registers, mask and FPU.
 */
.equ SIGUSR1, 10
.equ SIGILL, 4
.equ ALTSTACK_SIZE, 65536
.equ INITIAL_MASK, 0x800
.equ CHANGED_MASK, 0x2800

.global _start
.type _start,@function
.section .text
_start:
    mov %rsp, initial_rsp(%rip)
    fninit
    ldmxcsr initial_mxcsr(%rip)
    mov $39, %eax
    syscall
    mov %eax, self_pid(%rip)
    mov $186, %eax
    syscall
    mov %eax, self_tid(%rip)
    mov $102, %eax
    syscall
    mov %eax, self_uid(%rip)

    mov $131, %eax              /* sigaltstack */
    lea altstack_description(%rip), %rdi
    xor %esi, %esi
    syscall
    test %rax, %rax
    jne fail
    mov $13, %eax               /* rt_sigaction(SIGUSR1) */
    mov $SIGUSR1, %edi
    lea action(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    syscall
    test %rax, %rax
    jne fail
    mov $13, %eax
    mov $SIGILL, %edi
    lea action(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    syscall
    test %rax, %rax
    jne fail
    mov $14, %eax               /* rt_sigprocmask(SIG_SETMASK) */
    mov $2, %edi
    lea initial_mask(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    syscall
    test %rax, %rax
    jne fail

    movdqu first_xmm0(%rip), %xmm0
    mov $234, %eax              /* tgkill(self, self, SIGUSR1) */
    mov self_pid(%rip), %edi
    mov self_tid(%rip), %esi
    mov $SIGUSR1, %edx
    syscall
after_tgkill:
    jmp fail                   /* handler must replace saved RIP */

after_entry_signal:
    cmpq $1, first_count(%rip)
    jne fail
    movabs $0x1122334455667788, %rax
    cmp %rax, %r12
    jne fail
    movdqu first_xmm0(%rip), %xmm1
    pcmpeqb %xmm1, %xmm0
    pmovmskb %xmm0, %eax
    cmp $0xffff, %eax
    jne fail
    stmxcsr observed_mxcsr(%rip)
    cmpl $0x1f80, observed_mxcsr(%rip)
    jne fail
    fnstsw %ax
    and $0x3800, %eax
    jne fail
    mov $14, %eax
    xor %edi, %edi
    xor %esi, %esi
    lea observed_mask(%rip), %rdx
    mov $8, %r10d
    syscall
    test %rax, %rax
    jne fail
    cmpq $CHANGED_MASK, observed_mask(%rip)
    jne fail
    movdqu fault_xmm0(%rip), %xmm0
fault_site:
    ud2

after_fault_signal:
    cmpq $1, fault_count(%rip)
    jne fail
    movabs $0x8877665544332211, %rax
    cmp %rax, %r13
    jne fail
    movdqu fault_xmm0(%rip), %xmm1
    pcmpeqb %xmm1, %xmm0
    pmovmskb %xmm0, %eax
    cmp $0xffff, %eax
    jne fail
    stmxcsr observed_mxcsr(%rip)
    cmpl $0x1f80, observed_mxcsr(%rip)
    jne fail
    fnstsw %ax
    and $0x3800, %eax
    jne fail
    mov $14, %eax
    xor %edi, %edi
    xor %esi, %esi
    lea observed_mask(%rip), %rdx
    mov $8, %r10d
    syscall
    test %rax, %rax
    jne fail
    cmpq $INITIAL_MASK, observed_mask(%rip)
    jne fail
    mov $1, %eax
    mov $1, %edi
    lea success(%rip), %rsi
    mov $success_size, %edx
    syscall
    cmp $success_size, %rax
    jne fail
    mov $231, %eax
    xor %edi, %edi
    syscall
    ud2

signal_handler:
    /* SA_ONSTACK really moved the handler to the declared alternate stack. */
    lea altstack(%rip), %rax
    cmp %rax, %rsp
    jb fail
    lea altstack+ALTSTACK_SIZE(%rip), %rax
    cmp %rax, %rsp
    jae fail
    mov %rsp, %rax
    and $15, %eax
    cmp $8, %eax
    jne fail
    cmpl %edi, 0(%rsi)
    jne fail
    cmpl $0, 4(%rsi)
    jne fail
    testq $2, 0(%rdx)           /* UC_SIGCONTEXT_SS is present */
    jz fail
    lea altstack(%rip), %rax
    cmp %rax, 16(%rdx)
    jne fail
    cmpl $0, 24(%rdx)
    jne fail
    cmpq $ALTSTACK_SIZE, 32(%rdx)
    jne fail
    mov initial_rsp(%rip), %rax
    cmp %rax, 160(%rdx)
    jne fail
    cmp $SIGUSR1, %edi
    je first_handler
    cmp $SIGILL, %edi
    je fault_handler
    jmp fail

first_handler:
    cmpl $-6, 8(%rsi)           /* SI_TKILL */
    jne fail
    mov self_pid(%rip), %eax
    cmp %eax, 16(%rsi)
    jne fail
    mov self_uid(%rip), %eax
    cmp %eax, 20(%rsi)
    jne fail
    cmpq $INITIAL_MASK, 296(%rdx)
    jne fail
    lea after_tgkill(%rip), %rax
    cmp %rax, 168(%rdx)
    jne fail
    lea after_entry_signal(%rip), %rax
    mov %rax, 168(%rdx)
    movabs $0x1122334455667788, %rax
    mov %rax, 72(%rdx)
    movq $CHANGED_MASK, 296(%rdx)
    incq first_count(%rip)
    pcmpeqb %xmm0, %xmm0
    ldmxcsr handler_mxcsr(%rip)
    fld1
    ret

fault_handler:
    cmpl $2, 8(%rsi)            /* ILL_ILLOPN */
    jne fail
    lea fault_site(%rip), %rax
    cmp %rax, 16(%rsi)
    jne fail
    cmp %rax, 168(%rdx)
    jne fail
    cmpq $0, 192(%rdx)          /* #UD error code */
    jne fail
    cmpq $6, 200(%rdx)          /* #UD trap number */
    jne fail
    cmpq $CHANGED_MASK, 296(%rdx)
    jne fail
    lea after_fault_signal(%rip), %rax
    mov %rax, 168(%rdx)
    movabs $0x8877665544332211, %rax
    mov %rax, 80(%rdx)
    movq $INITIAL_MASK, 296(%rdx)
    incq fault_count(%rip)
    pxor %xmm0, %xmm0
    ldmxcsr handler_mxcsr(%rip)
    fld1
    ret

signal_restorer:
    mov $15, %eax               /* rt_sigreturn */
    syscall
    ud2
fail:
    mov $231, %eax
    mov $99, %edi
    syscall
    ud2
.size _start, .-_start

.section .rodata
.balign 16
first_xmm0:
    .quad 0x7766554433221100, 0xffeeddccbbaa9988
fault_xmm0:
    .quad 0x8899aabbccddeeff, 0x0011223344556677
initial_mxcsr: .long 0x1f80
handler_mxcsr: .long 0x3f80
initial_mask: .quad INITIAL_MASK
success:
    .ascii "{\"fixture\":\"linux_signal_frame\",\"event\":\"selftest\",\"ok\":true,\"exit_status\":0,\"timed_out\":false}\n"
.set success_size, . - success

.section .data
.balign 8
action:
    .quad signal_handler, 0x0c000004, signal_restorer, 0
altstack_description:
    .quad altstack
    .long 0, 0
    .quad ALTSTACK_SIZE

.section .bss
.balign 8
initial_rsp: .skip 8
observed_mask: .skip 8
first_count: .skip 8
fault_count: .skip 8
self_pid: .skip 4
self_tid: .skip 4
self_uid: .skip 4
observed_mxcsr: .skip 4
.balign 64
altstack: .skip ALTSTACK_SIZE
.section .note.GNU-stack,"",@progbits
