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
    jne .Ldiag_1
    mov $13, %eax               /* rt_sigaction(SIGUSR1) */
    mov $SIGUSR1, %edi
    lea action(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    syscall
    test %rax, %rax
    jne .Ldiag_2
    mov $13, %eax
    mov $SIGILL, %edi
    lea action(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    syscall
    test %rax, %rax
    jne .Ldiag_3
    mov $14, %eax               /* rt_sigprocmask(SIG_SETMASK) */
    mov $2, %edi
    lea initial_mask(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    syscall
    test %rax, %rax
    jne .Ldiag_4

    movdqu first_xmm0(%rip), %xmm0
    mov $234, %eax              /* tgkill(self, self, SIGUSR1) */
    mov self_pid(%rip), %edi
    mov self_tid(%rip), %esi
    mov $SIGUSR1, %edx
    syscall
after_tgkill:
    jmp .Ldiag_5                   /* handler must replace saved RIP */

after_entry_signal:
    cmpq $1, first_count(%rip)
    jne .Ldiag_6
    movabs $0x1122334455667788, %rax
    cmp %rax, %r12
    jne .Ldiag_7
    movdqu first_xmm0(%rip), %xmm1
    pcmpeqb %xmm1, %xmm0
    pmovmskb %xmm0, %eax
    cmp $0xffff, %eax
    jne .Ldiag_8
    stmxcsr observed_mxcsr(%rip)
    cmpl $0x1f80, observed_mxcsr(%rip)
    jne .Ldiag_9
    fnstsw %ax
    and $0x3800, %eax
    jne .Ldiag_10
    mov $14, %eax
    xor %edi, %edi
    xor %esi, %esi
    lea observed_mask(%rip), %rdx
    mov $8, %r10d
    syscall
    test %rax, %rax
    jne .Ldiag_11
    cmpq $CHANGED_MASK, observed_mask(%rip)
    jne .Ldiag_12
    movdqu fault_xmm0(%rip), %xmm0
fault_site:
    ud2

after_fault_signal:
    cmpq $1, fault_count(%rip)
    jne .Ldiag_13
    movabs $0x8877665544332211, %rax
    cmp %rax, %r13
    jne .Ldiag_14
    movdqu fault_xmm0(%rip), %xmm1
    pcmpeqb %xmm1, %xmm0
    pmovmskb %xmm0, %eax
    cmp $0xffff, %eax
    jne .Ldiag_15
    stmxcsr observed_mxcsr(%rip)
    cmpl $0x1f80, observed_mxcsr(%rip)
    jne .Ldiag_16
    fnstsw %ax
    and $0x3800, %eax
    jne .Ldiag_17
    mov $14, %eax
    xor %edi, %edi
    xor %esi, %esi
    lea observed_mask(%rip), %rdx
    mov $8, %r10d
    syscall
    test %rax, %rax
    jne .Ldiag_18
    cmpq $INITIAL_MASK, observed_mask(%rip)
    jne .Ldiag_19
    mov $1, %eax
    mov $1, %edi
    lea success(%rip), %rsi
    mov $success_size, %edx
    syscall
    cmp $success_size, %rax
    jne .Ldiag_20
    mov $231, %eax
    xor %edi, %edi
    syscall
    ud2

signal_handler:
    /* SA_ONSTACK really moved the handler to the declared alternate stack. */
    lea altstack(%rip), %rax
    cmp %rax, %rsp
    jb .Ldiag_21
    lea altstack+ALTSTACK_SIZE(%rip), %rax
    cmp %rax, %rsp
    jae .Ldiag_22
    mov %rsp, %rax
    and $15, %eax
    cmp $8, %eax
    jne .Ldiag_23
    cmpl %edi, 0(%rsi)
    jne .Ldiag_24
    cmpl $0, 4(%rsi)
    jne .Ldiag_25
    testq $2, 0(%rdx)           /* UC_SIGCONTEXT_SS is present */
    jz .Ldiag_26
    lea altstack(%rip), %rax
    cmp %rax, 16(%rdx)
    jne .Ldiag_27
    cmpl $0, 24(%rdx)
    jne .Ldiag_28
    cmpq $ALTSTACK_SIZE, 32(%rdx)
    jne .Ldiag_29
    mov initial_rsp(%rip), %rax
    cmp %rax, 160(%rdx)
    jne .Ldiag_30
    cmp $SIGUSR1, %edi
    je first_handler
    cmp $SIGILL, %edi
    je fault_handler
    jmp .Ldiag_31

first_handler:
    cmpl $-6, 8(%rsi)           /* SI_TKILL */
    jne .Ldiag_32
    mov self_pid(%rip), %eax
    cmp %eax, 16(%rsi)
    jne .Ldiag_33
    mov self_uid(%rip), %eax
    cmp %eax, 20(%rsi)
    jne .Ldiag_34
    cmpq $INITIAL_MASK, 296(%rdx)
    jne .Ldiag_35
    lea after_tgkill(%rip), %rax
    cmp %rax, 168(%rdx)
    jne .Ldiag_36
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
    jne .Ldiag_37
    lea fault_site(%rip), %rax
    cmp %rax, 16(%rsi)
    jne .Ldiag_38
    cmp %rax, 168(%rdx)
    jne .Ldiag_39
    cmpq $0, 192(%rdx)          /* #UD error code */
    jne .Ldiag_40
    cmpq $6, 200(%rdx)          /* #UD trap number */
    jne .Ldiag_41
    cmpq $CHANGED_MASK, 296(%rdx)
    jne .Ldiag_42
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
#if MXP_OBSERVED_HEX
/* Failure-only raw write: observed MXCSR, fixed eight lowercase hex digits.
 * RDI = complete line, RSI = its digit buffer, EDX = complete line length. */
.Ldiag_print_hex:
    mov observed_mxcsr(%rip), %eax
    lea .Ldiag_hex_symbols(%rip), %r8
    mov $8, %r9d
1:
    mov %eax, %ecx
    shr $28, %ecx
    movzbl (%r8,%rcx), %ecx
    mov %cl, (%rsi)
    inc %rsi
    shl $4, %eax
    dec %r9d
    jne 1b
    mov %rdi, %rsi
    mov $2, %edi
    mov $1, %eax
    syscall
    ret
#endif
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
#if MXP_OBSERVED_HEX
.Ldiag_hex_symbols: .ascii "0123456789abcdef"
#endif
success:
    .ascii "{\"fixture\":\"linux_signal_frame_diag\",\"event\":\"selftest\",\"ok\":true,\"exit_status\":0,\"timed_out\":false}\n"
.set success_size, . - success

.section .data
#if MXP_OBSERVED_HEX
.Ldiag_hex_9:
    .ascii "DIAG: linux_signal_frame check 9 got=0x"
.Ldiag_hex_9_digits:
    .ascii "00000000\n"
.set .Ldiag_hex_9_len, .-.Ldiag_hex_9
.Ldiag_hex_16:
    .ascii "DIAG: linux_signal_frame check 16 got=0x"
.Ldiag_hex_16_digits:
    .ascii "00000000\n"
.set .Ldiag_hex_16_len, .-.Ldiag_hex_16
#endif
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

/* Each original failure edge has a unique exit status and a stderr check line.
 * No instructions on a successful path differ from the source fixture. */
.section .text
.Ldiag_1:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_1(%rip), %rsi
    mov $.Ldiag_len_1, %edx
    syscall
    mov $231, %eax
    mov $101, %edi
    syscall
    ud2
.Ldiag_2:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_2(%rip), %rsi
    mov $.Ldiag_len_2, %edx
    syscall
    mov $231, %eax
    mov $102, %edi
    syscall
    ud2
.Ldiag_3:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_3(%rip), %rsi
    mov $.Ldiag_len_3, %edx
    syscall
    mov $231, %eax
    mov $103, %edi
    syscall
    ud2
.Ldiag_4:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_4(%rip), %rsi
    mov $.Ldiag_len_4, %edx
    syscall
    mov $231, %eax
    mov $104, %edi
    syscall
    ud2
.Ldiag_5:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_5(%rip), %rsi
    mov $.Ldiag_len_5, %edx
    syscall
    mov $231, %eax
    mov $105, %edi
    syscall
    ud2
.Ldiag_6:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_6(%rip), %rsi
    mov $.Ldiag_len_6, %edx
    syscall
    mov $231, %eax
    mov $106, %edi
    syscall
    ud2
.Ldiag_7:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_7(%rip), %rsi
    mov $.Ldiag_len_7, %edx
    syscall
    mov $231, %eax
    mov $107, %edi
    syscall
    ud2
.Ldiag_8:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_8(%rip), %rsi
    mov $.Ldiag_len_8, %edx
    syscall
    mov $231, %eax
    mov $108, %edi
    syscall
    ud2
.Ldiag_9:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_9(%rip), %rsi
    mov $.Ldiag_len_9, %edx
    syscall
#if MXP_OBSERVED_HEX
    lea .Ldiag_hex_9(%rip), %rdi
    lea .Ldiag_hex_9_digits(%rip), %rsi
    mov $.Ldiag_hex_9_len, %edx
    call .Ldiag_print_hex
#endif
    mov $231, %eax
    mov $109, %edi
    syscall
    ud2
.Ldiag_10:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_10(%rip), %rsi
    mov $.Ldiag_len_10, %edx
    syscall
    mov $231, %eax
    mov $110, %edi
    syscall
    ud2
.Ldiag_11:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_11(%rip), %rsi
    mov $.Ldiag_len_11, %edx
    syscall
    mov $231, %eax
    mov $111, %edi
    syscall
    ud2
.Ldiag_12:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_12(%rip), %rsi
    mov $.Ldiag_len_12, %edx
    syscall
    mov $231, %eax
    mov $112, %edi
    syscall
    ud2
.Ldiag_13:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_13(%rip), %rsi
    mov $.Ldiag_len_13, %edx
    syscall
    mov $231, %eax
    mov $113, %edi
    syscall
    ud2
.Ldiag_14:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_14(%rip), %rsi
    mov $.Ldiag_len_14, %edx
    syscall
    mov $231, %eax
    mov $114, %edi
    syscall
    ud2
.Ldiag_15:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_15(%rip), %rsi
    mov $.Ldiag_len_15, %edx
    syscall
    mov $231, %eax
    mov $115, %edi
    syscall
    ud2
.Ldiag_16:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_16(%rip), %rsi
    mov $.Ldiag_len_16, %edx
    syscall
#if MXP_OBSERVED_HEX
    lea .Ldiag_hex_16(%rip), %rdi
    lea .Ldiag_hex_16_digits(%rip), %rsi
    mov $.Ldiag_hex_16_len, %edx
    call .Ldiag_print_hex
#endif
    mov $231, %eax
    mov $116, %edi
    syscall
    ud2
.Ldiag_17:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_17(%rip), %rsi
    mov $.Ldiag_len_17, %edx
    syscall
    mov $231, %eax
    mov $117, %edi
    syscall
    ud2
.Ldiag_18:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_18(%rip), %rsi
    mov $.Ldiag_len_18, %edx
    syscall
    mov $231, %eax
    mov $118, %edi
    syscall
    ud2
.Ldiag_19:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_19(%rip), %rsi
    mov $.Ldiag_len_19, %edx
    syscall
    mov $231, %eax
    mov $119, %edi
    syscall
    ud2
.Ldiag_20:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_20(%rip), %rsi
    mov $.Ldiag_len_20, %edx
    syscall
    mov $231, %eax
    mov $120, %edi
    syscall
    ud2
.Ldiag_21:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_21(%rip), %rsi
    mov $.Ldiag_len_21, %edx
    syscall
    mov $231, %eax
    mov $121, %edi
    syscall
    ud2
.Ldiag_22:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_22(%rip), %rsi
    mov $.Ldiag_len_22, %edx
    syscall
    mov $231, %eax
    mov $122, %edi
    syscall
    ud2
.Ldiag_23:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_23(%rip), %rsi
    mov $.Ldiag_len_23, %edx
    syscall
    mov $231, %eax
    mov $123, %edi
    syscall
    ud2
.Ldiag_24:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_24(%rip), %rsi
    mov $.Ldiag_len_24, %edx
    syscall
    mov $231, %eax
    mov $124, %edi
    syscall
    ud2
.Ldiag_25:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_25(%rip), %rsi
    mov $.Ldiag_len_25, %edx
    syscall
    mov $231, %eax
    mov $125, %edi
    syscall
    ud2
.Ldiag_26:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_26(%rip), %rsi
    mov $.Ldiag_len_26, %edx
    syscall
    mov $231, %eax
    mov $126, %edi
    syscall
    ud2
.Ldiag_27:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_27(%rip), %rsi
    mov $.Ldiag_len_27, %edx
    syscall
    mov $231, %eax
    mov $127, %edi
    syscall
    ud2
.Ldiag_28:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_28(%rip), %rsi
    mov $.Ldiag_len_28, %edx
    syscall
    mov $231, %eax
    mov $128, %edi
    syscall
    ud2
.Ldiag_29:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_29(%rip), %rsi
    mov $.Ldiag_len_29, %edx
    syscall
    mov $231, %eax
    mov $129, %edi
    syscall
    ud2
.Ldiag_30:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_30(%rip), %rsi
    mov $.Ldiag_len_30, %edx
    syscall
    mov $231, %eax
    mov $130, %edi
    syscall
    ud2
.Ldiag_31:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_31(%rip), %rsi
    mov $.Ldiag_len_31, %edx
    syscall
    mov $231, %eax
    mov $131, %edi
    syscall
    ud2
.Ldiag_32:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_32(%rip), %rsi
    mov $.Ldiag_len_32, %edx
    syscall
    mov $231, %eax
    mov $132, %edi
    syscall
    ud2
.Ldiag_33:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_33(%rip), %rsi
    mov $.Ldiag_len_33, %edx
    syscall
    mov $231, %eax
    mov $133, %edi
    syscall
    ud2
.Ldiag_34:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_34(%rip), %rsi
    mov $.Ldiag_len_34, %edx
    syscall
    mov $231, %eax
    mov $134, %edi
    syscall
    ud2
.Ldiag_35:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_35(%rip), %rsi
    mov $.Ldiag_len_35, %edx
    syscall
    mov $231, %eax
    mov $135, %edi
    syscall
    ud2
.Ldiag_36:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_36(%rip), %rsi
    mov $.Ldiag_len_36, %edx
    syscall
    mov $231, %eax
    mov $136, %edi
    syscall
    ud2
.Ldiag_37:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_37(%rip), %rsi
    mov $.Ldiag_len_37, %edx
    syscall
    mov $231, %eax
    mov $137, %edi
    syscall
    ud2
.Ldiag_38:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_38(%rip), %rsi
    mov $.Ldiag_len_38, %edx
    syscall
    mov $231, %eax
    mov $138, %edi
    syscall
    ud2
.Ldiag_39:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_39(%rip), %rsi
    mov $.Ldiag_len_39, %edx
    syscall
    mov $231, %eax
    mov $139, %edi
    syscall
    ud2
.Ldiag_40:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_40(%rip), %rsi
    mov $.Ldiag_len_40, %edx
    syscall
    mov $231, %eax
    mov $140, %edi
    syscall
    ud2
.Ldiag_41:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_41(%rip), %rsi
    mov $.Ldiag_len_41, %edx
    syscall
    mov $231, %eax
    mov $141, %edi
    syscall
    ud2
.Ldiag_42:
    mov $1, %eax
    mov $2, %edi
    lea .Ldiag_msg_42(%rip), %rsi
    mov $.Ldiag_len_42, %edx
    syscall
    mov $231, %eax
    mov $142, %edi
    syscall
    ud2
.section .rodata
.Ldiag_msg_1:
    .ascii "DIAG: linux_signal_frame check 1 _start line 33: test %rax, %rax\n"
.set .Ldiag_len_1, .-.Ldiag_msg_1
.Ldiag_msg_2:
    .ascii "DIAG: linux_signal_frame check 2 _start line 41: test %rax, %rax\n"
.set .Ldiag_len_2, .-.Ldiag_msg_2
.Ldiag_msg_3:
    .ascii "DIAG: linux_signal_frame check 3 _start line 49: test %rax, %rax\n"
.set .Ldiag_len_3, .-.Ldiag_msg_3
.Ldiag_msg_4:
    .ascii "DIAG: linux_signal_frame check 4 _start line 57: test %rax, %rax\n"
.set .Ldiag_len_4, .-.Ldiag_msg_4
.Ldiag_msg_5:
    .ascii "DIAG: linux_signal_frame check 5 after_tgkill line 66: syscall\n"
.set .Ldiag_len_5, .-.Ldiag_msg_5
.Ldiag_msg_6:
    .ascii "DIAG: linux_signal_frame check 6 after_entry_signal line 70: cmpq $1, first_count(%rip)\n"
.set .Ldiag_len_6, .-.Ldiag_msg_6
.Ldiag_msg_7:
    .ascii "DIAG: linux_signal_frame check 7 after_entry_signal line 73: cmp %rax, %r12\n"
.set .Ldiag_len_7, .-.Ldiag_msg_7
.Ldiag_msg_8:
    .ascii "DIAG: linux_signal_frame check 8 after_entry_signal line 78: cmp $0xffff, %eax\n"
.set .Ldiag_len_8, .-.Ldiag_msg_8
.Ldiag_msg_9:
    .ascii "DIAG: linux_signal_frame check 9 after_entry_signal line 81: cmpl $0x1f80, observed_mxcsr(%rip)\n"
.set .Ldiag_len_9, .-.Ldiag_msg_9
.Ldiag_msg_10:
    .ascii "DIAG: linux_signal_frame check 10 after_entry_signal line 84: and $0x3800, %eax\n"
.set .Ldiag_len_10, .-.Ldiag_msg_10
.Ldiag_msg_11:
    .ascii "DIAG: linux_signal_frame check 11 after_entry_signal line 92: test %rax, %rax\n"
.set .Ldiag_len_11, .-.Ldiag_msg_11
.Ldiag_msg_12:
    .ascii "DIAG: linux_signal_frame check 12 after_entry_signal line 94: cmpq $CHANGED_MASK, observed_mask(%rip)\n"
.set .Ldiag_len_12, .-.Ldiag_msg_12
.Ldiag_msg_13:
    .ascii "DIAG: linux_signal_frame check 13 after_fault_signal line 101: cmpq $1, fault_count(%rip)\n"
.set .Ldiag_len_13, .-.Ldiag_msg_13
.Ldiag_msg_14:
    .ascii "DIAG: linux_signal_frame check 14 after_fault_signal line 104: cmp %rax, %r13\n"
.set .Ldiag_len_14, .-.Ldiag_msg_14
.Ldiag_msg_15:
    .ascii "DIAG: linux_signal_frame check 15 after_fault_signal line 109: cmp $0xffff, %eax\n"
.set .Ldiag_len_15, .-.Ldiag_msg_15
.Ldiag_msg_16:
    .ascii "DIAG: linux_signal_frame check 16 after_fault_signal line 112: cmpl $0x1f80, observed_mxcsr(%rip)\n"
.set .Ldiag_len_16, .-.Ldiag_msg_16
.Ldiag_msg_17:
    .ascii "DIAG: linux_signal_frame check 17 after_fault_signal line 115: and $0x3800, %eax\n"
.set .Ldiag_len_17, .-.Ldiag_msg_17
.Ldiag_msg_18:
    .ascii "DIAG: linux_signal_frame check 18 after_fault_signal line 123: test %rax, %rax\n"
.set .Ldiag_len_18, .-.Ldiag_msg_18
.Ldiag_msg_19:
    .ascii "DIAG: linux_signal_frame check 19 after_fault_signal line 125: cmpq $INITIAL_MASK, observed_mask(%rip)\n"
.set .Ldiag_len_19, .-.Ldiag_msg_19
.Ldiag_msg_20:
    .ascii "DIAG: linux_signal_frame check 20 after_fault_signal line 132: cmp $success_size, %rax\n"
.set .Ldiag_len_20, .-.Ldiag_msg_20
.Ldiag_msg_21:
    .ascii "DIAG: linux_signal_frame check 21 signal_handler line 142: cmp %rax, %rsp\n"
.set .Ldiag_len_21, .-.Ldiag_msg_21
.Ldiag_msg_22:
    .ascii "DIAG: linux_signal_frame check 22 signal_handler line 145: cmp %rax, %rsp\n"
.set .Ldiag_len_22, .-.Ldiag_msg_22
.Ldiag_msg_23:
    .ascii "DIAG: linux_signal_frame check 23 signal_handler line 149: cmp $8, %eax\n"
.set .Ldiag_len_23, .-.Ldiag_msg_23
.Ldiag_msg_24:
    .ascii "DIAG: linux_signal_frame check 24 signal_handler line 151: cmpl %edi, 0(%rsi)\n"
.set .Ldiag_len_24, .-.Ldiag_msg_24
.Ldiag_msg_25:
    .ascii "DIAG: linux_signal_frame check 25 signal_handler line 153: cmpl $0, 4(%rsi)\n"
.set .Ldiag_len_25, .-.Ldiag_msg_25
.Ldiag_msg_26:
    .ascii "DIAG: linux_signal_frame check 26 signal_handler line 155: testq $2, 0(%rdx)\n"
.set .Ldiag_len_26, .-.Ldiag_msg_26
.Ldiag_msg_27:
    .ascii "DIAG: linux_signal_frame check 27 signal_handler line 158: cmp %rax, 16(%rdx)\n"
.set .Ldiag_len_27, .-.Ldiag_msg_27
.Ldiag_msg_28:
    .ascii "DIAG: linux_signal_frame check 28 signal_handler line 160: cmpl $0, 24(%rdx)\n"
.set .Ldiag_len_28, .-.Ldiag_msg_28
.Ldiag_msg_29:
    .ascii "DIAG: linux_signal_frame check 29 signal_handler line 162: cmpq $ALTSTACK_SIZE, 32(%rdx)\n"
.set .Ldiag_len_29, .-.Ldiag_msg_29
.Ldiag_msg_30:
    .ascii "DIAG: linux_signal_frame check 30 signal_handler line 165: cmp %rax, 160(%rdx)\n"
.set .Ldiag_len_30, .-.Ldiag_msg_30
.Ldiag_msg_31:
    .ascii "DIAG: linux_signal_frame check 31 signal_handler line 170: je fault_handler\n"
.set .Ldiag_len_31, .-.Ldiag_msg_31
.Ldiag_msg_32:
    .ascii "DIAG: linux_signal_frame check 32 first_handler line 174: cmpl $-6, 8(%rsi)\n"
.set .Ldiag_len_32, .-.Ldiag_msg_32
.Ldiag_msg_33:
    .ascii "DIAG: linux_signal_frame check 33 first_handler line 177: cmp %eax, 16(%rsi)\n"
.set .Ldiag_len_33, .-.Ldiag_msg_33
.Ldiag_msg_34:
    .ascii "DIAG: linux_signal_frame check 34 first_handler line 180: cmp %eax, 20(%rsi)\n"
.set .Ldiag_len_34, .-.Ldiag_msg_34
.Ldiag_msg_35:
    .ascii "DIAG: linux_signal_frame check 35 first_handler line 182: cmpq $INITIAL_MASK, 296(%rdx)\n"
.set .Ldiag_len_35, .-.Ldiag_msg_35
.Ldiag_msg_36:
    .ascii "DIAG: linux_signal_frame check 36 first_handler line 185: cmp %rax, 168(%rdx)\n"
.set .Ldiag_len_36, .-.Ldiag_msg_36
.Ldiag_msg_37:
    .ascii "DIAG: linux_signal_frame check 37 fault_handler line 199: cmpl $2, 8(%rsi)\n"
.set .Ldiag_len_37, .-.Ldiag_msg_37
.Ldiag_msg_38:
    .ascii "DIAG: linux_signal_frame check 38 fault_handler line 202: cmp %rax, 16(%rsi)\n"
.set .Ldiag_len_38, .-.Ldiag_msg_38
.Ldiag_msg_39:
    .ascii "DIAG: linux_signal_frame check 39 fault_handler line 204: cmp %rax, 168(%rdx)\n"
.set .Ldiag_len_39, .-.Ldiag_msg_39
.Ldiag_msg_40:
    .ascii "DIAG: linux_signal_frame check 40 fault_handler line 206: cmpq $0, 192(%rdx)\n"
.set .Ldiag_len_40, .-.Ldiag_msg_40
.Ldiag_msg_41:
    .ascii "DIAG: linux_signal_frame check 41 fault_handler line 208: cmpq $6, 200(%rdx)\n"
.set .Ldiag_len_41, .-.Ldiag_msg_41
.Ldiag_msg_42:
    .ascii "DIAG: linux_signal_frame check 42 fault_handler line 210: cmpq $CHANGED_MASK, 296(%rdx)\n"
.set .Ldiag_len_42, .-.Ldiag_msg_42
