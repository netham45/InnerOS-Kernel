/* Static Linux x86-64 PTY qualification.  Failure status identifies the stage. */
#include "../include/linux_x86_syscalls.h"
#define SYS(name) mov $(LINUX_X86_NR_##name), %eax; syscall

.equ AT_FDCWD, -100
.equ O_RDWR, 2
.equ O_NOCTTY, 0400
.equ O_NONBLOCK, 04000
.equ TCGETS, 0x5401
.equ TCSETS, 0x5402
.equ TCSETSW, 0x5403
.equ TCSETSF, 0x5404
.equ TCSBRK, 0x5409
.equ TCXONC, 0x540a
.equ TCFLSH, 0x540b
.equ TIOCSCTTY, 0x540e
.equ TIOCGPGRP, 0x540f
.equ TIOCSPGRP, 0x5410
.equ TIOCGWINSZ, 0x5413
.equ TIOCSWINSZ, 0x5414
.equ FIONREAD, 0x541b
.equ TIOCNOTTY, 0x5422
.equ TIOCGSID, 0x5429
.equ TIOCGPTN, 0x80045430
.equ TIOCSPTLCK, 0x40045431
.equ ICANON, 0x2
.equ ECHO, 0x8
.equ ISIG, 0x1
.equ TOSTOP, 0x100
.equ SA_RESTORER, 0x04000000

.section .text
.globl _start
.type _start,@function
_start:
    mov $1, %r15d
    mov $AT_FDCWD, %edi
    lea ptmx_path(%rip), %rsi
    mov $(O_RDWR | O_NOCTTY | O_NONBLOCK), %edx
    xor %r10d, %r10d
    SYS(OPENAT)
    test %rax, %rax
    js .Lexit
    mov %eax, master_fd(%rip)

    mov $2, %r15d
    mov %eax, %edi
    mov $TIOCSPTLCK, %esi
    lea unlocked(%rip), %rdx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    mov master_fd(%rip), %edi
    mov $TIOCGPTN, %esi
    lea pty_number(%rip), %rdx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    mov pty_number(%rip), %eax
    cmp $99999, %eax
    ja .Lexit
    lea pts_path_end(%rip), %rdi
    call .Ldecimal_path

    mov $3, %r15d
    mov $AT_FDCWD, %edi
    lea pts_path(%rip), %rsi
    mov $(O_RDWR | O_NOCTTY), %edx
    xor %r10d, %r10d
    SYS(OPENAT)
    test %rax, %rax
    js .Lexit
    mov %eax, slave_fd(%rip)

    /* Every requested tty structure crosses the worker boundary. */
    mov $4, %r15d
    mov %eax, %edi
    mov $TCGETS, %esi
    lea original_termios(%rip), %rdx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    mov original_termios+12(%rip), %eax
    test $(ICANON | ECHO | ISIG), %eax
    jz .Lexit
    mov slave_fd(%rip), %edi
    mov $TIOCGWINSZ, %esi
    lea initial_winsize(%rip), %rdx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit

    lea stages(%rip), %rdi
    xor %esi, %esi
    SYS(PIPE2)
    test %rax, %rax
    jne .Lexit

    mov $5, %r15d
    SYS(FORK)
    test %rax, %rax
    js .Lexit
    jz .Lsession_child
    mov %eax, session_pid(%rip)
    mov slave_fd(%rip), %edi
    SYS(CLOSE)

    /* Child owns the controlling slave and advertises each deterministic gate. */
    mov $10, %r15d
    mov stages+4(%rip), %edi
    SYS(CLOSE)
    call .Lparent_stage
    cmpb $'S', stage_byte(%rip)
    jne .Lexit
    mov master_fd(%rip), %edi
    lea canonical_input(%rip), %rsi
    mov $3, %edx
    SYS(WRITE)
    cmp $3, %rax
    jne .Lexit
    call .Lparent_stage
    cmpb $'C', stage_byte(%rip)
    jne .Lexit
    call .Lread_master_echo

    call .Lparent_stage
    cmpb $'R', stage_byte(%rip)
    jne .Lexit
    mov master_fd(%rip), %edi
    lea raw_byte(%rip), %rsi
    mov $1, %edx
    SYS(WRITE)
    cmp $1, %rax
    jne .Lexit
    call .Lparent_stage
    cmpb $'Z', stage_byte(%rip)
    jne .Lexit
    mov master_fd(%rip), %edi
    mov $FIONREAD, %esi
    lea available(%rip), %rdx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    cmpl $0, available(%rip)       /* ECHO really is off in raw mode. */
    jne .Lexit

    call .Lparent_stage
    cmpb $'W', stage_byte(%rip)
    jne .Lexit
    mov master_fd(%rip), %edi
    mov $TIOCSWINSZ, %esi
    lea wanted_winsize(%rip), %rdx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    call .Lparent_stage
    cmpb $'w', stage_byte(%rip)
    jne .Lexit

    call .Lparent_stage
    cmpb $'I', stage_byte(%rip)
    jne .Lexit
    mov master_fd(%rip), %edi
    lea intr_byte(%rip), %rsi
    mov $1, %edx
    SYS(WRITE)
    cmp $1, %rax
    jne .Lexit
    call .Lparent_stage
    cmpb $'i', stage_byte(%rip)
    jne .Lexit

    call .Lparent_stage
    cmpb $'T', stage_byte(%rip)
    jne .Lexit
    mov master_fd(%rip), %edi
    lea susp_byte(%rip), %rsi
    mov $1, %edx
    SYS(WRITE)
    cmp $1, %rax
    jne .Lexit
    call .Lparent_stage
    cmpb $'t', stage_byte(%rip)
    jne .Lexit

    call .Lparent_stage
    cmpb $'B', stage_byte(%rip)
    jne .Lexit
    mov master_fd(%rip), %edi
    SYS(CLOSE)                     /* Last master close must generate SIGHUP. */
    movl $-1, master_fd(%rip)
    call .Lparent_stage
    cmpb $'H', stage_byte(%rip)
    jne .Lexit

    mov $11, %r15d
    mov session_pid(%rip), %rdi
    lea wait_status(%rip), %rsi
    xor %edx, %edx
    xor %r10d, %r10d
    SYS(WAIT4)
    cmp session_pid(%rip), %rax
    jne .Lexit
    cmpl $0, wait_status(%rip)
    jne .Lexit
    xor %r15d, %r15d
    jmp .Lexit

.Lsession_child:
    mov $80, %r15d
    mov stages(%rip), %edi
    SYS(CLOSE)
    mov master_fd(%rip), %edi
    SYS(CLOSE)
    SYS(SETSID)
    test %rax, %rax
    jle .Lexit
    mov %eax, session_pid(%rip)
    mov slave_fd(%rip), %edi
    mov $TIOCSCTTY, %esi
    xor %edx, %edx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    mov slave_fd(%rip), %edi
    mov $TIOCSPGRP, %esi
    lea session_pid(%rip), %rdx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    mov slave_fd(%rip), %edi
    mov $TIOCGPGRP, %esi
    lea observed_id(%rip), %rdx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    mov observed_id(%rip), %eax
    cmp session_pid(%rip), %eax
    jne .Lexit
    mov slave_fd(%rip), %edi
    mov $TIOCGSID, %esi
    lea observed_id(%rip), %rdx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    mov observed_id(%rip), %eax
    cmp session_pid(%rip), %eax
    jne .Lexit

    /* /dev/tty must resolve through this newly acquired controlling tty. */
    mov $AT_FDCWD, %edi
    lea tty_path(%rip), %rsi
    mov $(O_RDWR | O_NOCTTY), %edx
    xor %r10d, %r10d
    SYS(OPENAT)
    test %rax, %rax
    js .Lexit
    mov %eax, %edi
    SYS(CLOSE)
    test %rax, %rax
    jne .Lexit

    call .Linstall_handlers
    movb $'S', stage_byte(%rip)
    call .Lchild_stage

    /* Canonical input and echo. */
    mov $81, %r15d
    mov slave_fd(%rip), %edi
    lea canonical_buffer(%rip), %rsi
    mov $8, %edx
    SYS(READ)
    cmp $3, %rax
    jne .Lexit
    cmpw $0x6261, canonical_buffer(%rip)
    jne .Lexit
    cmpb $'\n', canonical_buffer+2(%rip)
    jne .Lexit
    movb $'C', stage_byte(%rip)
    call .Lchild_stage

    /* Switch to noncanonical, no-echo mode and verify a one-byte read. */
    lea original_termios(%rip), %rsi
    lea raw_termios(%rip), %rdi
    mov $36, %ecx
    rep movsb
    mov original_termios+12(%rip), %eax
    and $~(ICANON | ECHO), %eax
    or $ISIG, %eax
    mov %eax, raw_termios+12(%rip)
    mov slave_fd(%rip), %edi
    mov $TCSETS, %esi
    lea raw_termios(%rip), %rdx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    mov slave_fd(%rip), %edi
    mov $TCGETS, %esi
    lea roundtrip_termios(%rip), %rdx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    mov roundtrip_termios+12(%rip), %eax
    test $(ICANON | ECHO), %eax
    jne .Lexit
    test $ISIG, %eax
    jz .Lexit
    /* Exercise the drain/flush setters and tty queue controls used by shells. */
    mov slave_fd(%rip), %edi
    mov $TCSETSW, %esi
    lea raw_termios(%rip), %rdx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    mov slave_fd(%rip), %edi
    mov $TCSETSF, %esi
    lea raw_termios(%rip), %rdx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    mov slave_fd(%rip), %edi
    mov $TCFLSH, %esi
    mov $2, %edx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    mov slave_fd(%rip), %edi
    mov $TCXONC, %esi
    mov $1, %edx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    mov slave_fd(%rip), %edi
    mov $TCSBRK, %esi
    mov $1, %edx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    movb $'R', stage_byte(%rip)
    call .Lchild_stage
    mov slave_fd(%rip), %edi
    lea canonical_buffer(%rip), %rsi
    mov $1, %edx
    SYS(READ)
    cmp $1, %rax
    jne .Lexit
    cmpb $'z', canonical_buffer(%rip)
    jne .Lexit
    movb $'Z', stage_byte(%rip)
    call .Lchild_stage

    /* Resize must target the foreground group through the Linux tty layer. */
    movb $'W', stage_byte(%rip)
    call .Lchild_stage
.Lwait_winch:
    cmpl $1, winch_count(%rip)
    je .Lgot_winch
    SYS(PAUSE)
    jmp .Lwait_winch
.Lgot_winch:
    mov slave_fd(%rip), %edi
    mov $TIOCGWINSZ, %esi
    lea observed_winsize(%rip), %rdx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    cmpl $0x00780028, observed_winsize(%rip) /* rows=40, columns=120 */
    jne .Lexit
    movb $'w', stage_byte(%rip)
    call .Lchild_stage

    /* VINTR is consumed by n_tty and delivered only to the foreground pgrp. */
    movb $'I', stage_byte(%rip)
    call .Lchild_stage
.Lwait_int:
    cmpl $1, int_count(%rip)
    je .Lgot_int
    SYS(PAUSE)
    jmp .Lwait_int
.Lgot_int:
    movb $'i', stage_byte(%rip)
    call .Lchild_stage

    /* VSUSP is consumed by n_tty and delivered to the foreground pgrp. */
    movb $'T', stage_byte(%rip)
    call .Lchild_stage
.Lwait_tstp:
    cmpl $1, tstp_count(%rip)
    je .Lgot_tstp
    SYS(PAUSE)
    jmp .Lwait_tstp
.Lgot_tstp:
    movb $'t', stage_byte(%rip)
    call .Lchild_stage

    /* TOSTOP makes an independent background process receive SIGTTOU. */
    orl $TOSTOP, raw_termios+12(%rip)
    mov slave_fd(%rip), %edi
    mov $TCSETS, %esi
    lea raw_termios(%rip), %rdx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    SYS(FORK)
    test %rax, %rax
    js .Lexit
    jz .Lbackground_child
    mov %eax, background_pid(%rip)
    mov %eax, %edi
    lea wait_status(%rip), %rsi
    xor %edx, %edx
    xor %r10d, %r10d
    SYS(WAIT4)
    cmp background_pid(%rip), %rax
    jne .Lexit
    cmpl $0, wait_status(%rip)
    jne .Lexit
    cmpl $0, ttou_count(%rip)      /* Signal was foreground-group exclusive. */
    jne .Lexit
    movb $'B', stage_byte(%rip)
    call .Lchild_stage

.Lwait_hup:
    cmpl $1, hup_count(%rip)
    je .Lgot_hup
    SYS(PAUSE)
    jmp .Lwait_hup
.Lgot_hup:
    cmpl $1, int_count(%rip)
    jne .Lexit
    cmpl $1, tstp_count(%rip)
    jne .Lexit
    cmpl $1, winch_count(%rip)
    jne .Lexit
    cmpl $0, ttin_count(%rip)
    jne .Lexit
    cmpl $0, ttou_count(%rip)
    jne .Lexit
    movb $'H', stage_byte(%rip)
    call .Lchild_stage
    xor %r15d, %r15d
    jmp .Lexit

.Lbackground_child:
    mov $90, %r15d
    xor %edi, %edi
    xor %esi, %esi
    SYS(SETPGID)
    test %rax, %rax
    jne .Lexit
    mov slave_fd(%rip), %edi
    lea canonical_buffer(%rip), %rsi
    mov $1, %edx
    SYS(READ)
    cmp $-4, %rax                  /* caught SIGTTIN interrupts the read */
    jne .Lexit
    cmpl $1, ttin_count(%rip)
    jne .Lexit
    mov slave_fd(%rip), %edi
    lea background_byte(%rip), %rsi
    mov $1, %edx
    SYS(WRITE)
    cmp $-4, %rax                  /* caught SIGTTOU interrupts the write */
    jne .Lexit
    cmpl $1, ttou_count(%rip)
    jne .Lexit
    cmpl $1, int_count(%rip)       /* inherited foreground history only */
    jne .Lexit
    mov slave_fd(%rip), %edi
    mov $TIOCNOTTY, %esi
    xor %edx, %edx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    xor %r15d, %r15d
    jmp .Lexit

.Linstall_handlers:
    lea signal_action(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    mov $1, %edi
    SYS(RT_SIGACTION)
    test %rax, %rax
    jne .Lexit
    lea signal_action(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    mov $2, %edi
    SYS(RT_SIGACTION)
    test %rax, %rax
    jne .Lexit
    lea signal_action(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    mov $22, %edi
    SYS(RT_SIGACTION)
    test %rax, %rax
    jne .Lexit
    lea signal_action(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    mov $20, %edi
    SYS(RT_SIGACTION)
    test %rax, %rax
    jne .Lexit
    lea signal_action(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    mov $21, %edi
    SYS(RT_SIGACTION)
    test %rax, %rax
    jne .Lexit
    lea signal_action(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    mov $28, %edi
    SYS(RT_SIGACTION)
    test %rax, %rax
    jne .Lexit
    ret

.Lsignal_handler:
    cmp $1, %edi
    je .Lhup
    cmp $2, %edi
    je .Lint
    cmp $20, %edi
    je .Ltstp
    cmp $21, %edi
    je .Lttin
    cmp $22, %edi
    je .Lttou
    cmp $28, %edi
    je .Lwinch
    ret
.Lhup: incl hup_count(%rip); ret
.Lint: incl int_count(%rip); ret
.Ltstp: incl tstp_count(%rip); ret
.Lttin: incl ttin_count(%rip); ret
.Lttou: incl ttou_count(%rip); ret
.Lwinch: incl winch_count(%rip); ret
.Lrestorer:
    mov $15, %eax
    syscall
    ud2

.Lparent_stage:
    mov stages(%rip), %edi
    lea stage_byte(%rip), %rsi
    mov $1, %edx
    SYS(READ)
    cmp $1, %rax
    jne .Lexit
    ret
.Lchild_stage:
    mov stages+4(%rip), %edi
    lea stage_byte(%rip), %rsi
    mov $1, %edx
    SYS(WRITE)
    cmp $1, %rax
    jne .Lexit
    ret
.Lread_master_echo:
    mov master_fd(%rip), %edi
    mov $FIONREAD, %esi
    lea available(%rip), %rdx
    SYS(IOCTL)
    test %rax, %rax
    jne .Lexit
    mov available(%rip), %edx
    cmp $3, %edx
    jb .Lexit
    cmp $8, %edx
    jbe 1f
    mov $8, %edx
1:  mov master_fd(%rip), %edi
    lea echo_buffer(%rip), %rsi
    SYS(READ)
    cmp $3, %rax
    jl .Lexit
    cmpw $0x6261, echo_buffer(%rip)
    jne .Lexit
    ret

/* Append unsigned eax after the fixed \"/dev/pts/\" prefix. */
.Ldecimal_path:
    mov %rdi, %r8
    lea 7(%rdi), %rdi
    movb $0, (%rdi)
    mov $10, %ecx
    test %eax, %eax
    jnz 2f
    dec %rdi
    movb $'0', (%rdi)
    jmp 3f
2:  xor %edx, %edx
    div %ecx
    add $'0', %dl
    dec %rdi
    mov %dl, (%rdi)
    test %eax, %eax
    jnz 2b
3:  mov %rdi, %rsi
    mov %r8, %rdi
4:  movb (%rsi), %al
    movb %al, (%rdi)
    inc %rsi
    inc %rdi
    test %al, %al
    jnz 4b
    ret

.Lexit:
    mov %r15d, %edi
    SYS(EXIT_GROUP)
    ud2

.section .rodata
ptmx_path: .asciz "/dev/ptmx"
tty_path: .asciz "/dev/tty"
canonical_input: .ascii "ab\n"
raw_byte: .byte 'z'
intr_byte: .byte 3
susp_byte: .byte 26
background_byte: .byte 'x'
wanted_winsize: .short 40, 120, 0, 0

.section .data
.balign 8
signal_action:
    .quad .Lsignal_handler, SA_RESTORER, .Lrestorer, 0
/* Default termios copied at assembly time, then lflag is changed in-place. */
raw_termios:
    .zero 36
pts_path: .ascii "/dev/pts/"
pts_path_end: .space 8
stage_byte: .byte 0

.section .bss
.balign 8
original_termios: .space 36
roundtrip_termios: .space 36
initial_winsize: .space 8
observed_winsize: .space 8
canonical_buffer: .space 8
echo_buffer: .space 8
stages: .space 8
master_fd: .space 4
slave_fd: .space 4
session_pid: .long 0
background_pid: .long 0
pty_number: .long 0
unlocked: .long 0
available: .long 0
observed_id: .long 0
wait_status: .long 0
hup_count: .long 0
int_count: .long 0
tstp_count: .long 0
ttin_count: .long 0
ttou_count: .long 0
winch_count: .long 0
