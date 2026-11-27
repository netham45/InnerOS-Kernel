/* Isolated Linux x86-64 socket ABI qualification: no host network or sleeps. */
.equ SYS_read, 0
.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_pipe, 22
.equ SYS_poll, 7
.equ SYS_getpid, 39
.equ SYS_socket, 41
.equ SYS_connect, 42
.equ SYS_accept, 43
.equ SYS_sendto, 44
.equ SYS_recvfrom, 45
.equ SYS_sendmsg, 46
.equ SYS_recvmsg, 47
.equ SYS_shutdown, 48
.equ SYS_bind, 49
.equ SYS_listen, 50
.equ SYS_getsockname, 51
.equ SYS_getpeername, 52
.equ SYS_socketpair, 53
.equ SYS_setsockopt, 54
.equ SYS_getsockopt, 55
.equ SYS_fork, 57
.equ SYS_exit, 60
.equ SYS_wait4, 61
.equ SYS_fcntl, 72
.equ SYS_getuid, 102
.equ SYS_getgid, 104
.equ SYS_clock_gettime, 228
.equ SYS_accept4, 288
.equ SYS_recvmmsg, 299
.equ SYS_sendmmsg, 307
.equ SYS_getrandom, 318
.equ SOCK_FLAGS, 0x80800
.equ MSG_DONTWAIT, 0x40
.equ MSG_NOSIGNAL, 0x4000
.equ MSG_CMSG_CLOEXEC, 0x40000000
.equ MSG_PEEK, 2
.equ MSG_TRUNC, 0x20
.equ LARGE_PAYLOAD, 1048640
.equ SHORT_DGRAM, 65537

.macro expect value
    cmp $\value, %rax
    jne fail
.endm
.macro nonnegative
    test %rax, %rax
    js fail
.endm
.macro close_fd reg
    mov \reg, %edi
    mov $SYS_close, %eax
    syscall
    expect 0
.endm

/* These exercise kernel-generated receive metadata, including an alias of the
 * receiving socket. All four option IDs must select their own cmsg type. */
.macro timestamp_get type, value
    movl $4, option_length(%rip)
    mov %r14d, %edi
    mov $1, %esi
    mov $\type, %edx
    lea option(%rip), %r10
    lea option_length(%rip), %r8
    mov $SYS_getsockopt, %eax
    syscall
    expect 0
    cmpl $\value, option(%rip)
    jne fail
    cmpl $4, option_length(%rip)
    jne fail
.endm

.macro timestamp_receive capacity, flags
    movq $\capacity, recv_header+40(%rip)
    movl $0, recv_header+48(%rip)
    mov %r14d, %edi
    lea recv_header(%rip), %rsi
    mov $(MSG_DONTWAIT | \flags), %edx
    mov $SYS_recvmsg, %eax
    syscall
    expect 8
    movabs $0x6867666564636261, %rax
    cmp %rax, received(%rip)
    jne fail
.endm

.macro timestamp_case type, opposite, divisor, stage
    mov $\stage, %r15d
    mov %r13d, %edi
    mov $1, %esi
    mov $\type, %edx
    lea one(%rip), %r10
    mov $4, %r8d
    mov $SYS_setsockopt, %eax
    syscall
    expect 0
    timestamp_get \type, 1
    timestamp_get \opposite, 0

    xor %edi, %edi /* CLOCK_REALTIME brackets actual datagram delivery. */
    lea timestamp_before(%rip), %rsi
    mov $SYS_clock_gettime, %eax
    syscall
    expect 0
    mov %r12d, %edi
    lea send_header(%rip), %rsi
    mov $MSG_NOSIGNAL, %edx
    mov $SYS_sendmsg, %eax
    syscall
    expect 8
    timestamp_receive 128, 2 /* MSG_PEEK: same datagram for truncation tests. */
    xor %edi, %edi
    lea timestamp_after(%rip), %rsi
    mov $SYS_clock_gettime, %eax
    syscall
    expect 0
    cmpq $32, recv_header+40(%rip)
    jne fail
    cmpq $32, controls(%rip)
    jne fail
    cmpl $1, controls+8(%rip)
    jne fail
    cmpl $\type, controls+12(%rip)
    jne fail
    testl $0x28, recv_header+48(%rip)
    jnz fail
    mov controls+16(%rip), %rax
    mov %rax, timestamp_saved(%rip)
    cmp timestamp_before(%rip), %rax
    jl fail
    cmp timestamp_after(%rip), %rax
    jg fail
    cmpq $0, controls+24(%rip)
    jl fail
    cmpq $(1000000000 / \divisor), controls+24(%rip)
    jge fail
    /* timeval rounds down to microseconds; timespec retains nanoseconds. */
    cmp timestamp_before(%rip), %rax
    jne .Ltimestamp_lower_ok\@
    mov timestamp_before+8(%rip), %rax
    xor %edx, %edx
    mov $\divisor, %ecx
    div %rcx
    cmp %rax, controls+24(%rip)
    jl fail
.Ltimestamp_lower_ok\@:
    mov controls+16(%rip), %rax
    cmp timestamp_after(%rip), %rax
    jne .Ltimestamp_upper_ok\@
    mov timestamp_after+8(%rip), %rax
    xor %edx, %edx
    mov $\divisor, %ecx
    div %rcx
    cmp %rax, controls+24(%rip)
    jg fail
.Ltimestamp_upper_ok\@:
    /* A partial payload retains the type, short cmsg_len and low seconds. */
    movl $0x12345678, controls+20(%rip)
    timestamp_receive 20, 2
    cmpq $20, recv_header+40(%rip)
    jne fail
    cmpq $20, controls(%rip)
    jne fail
    cmpl $1, controls+8(%rip)
    jne fail
    cmpl $\type, controls+12(%rip)
    jne fail
    mov timestamp_saved(%rip), %eax
    cmp %eax, controls+16(%rip)
    jne fail
    cmpl $0x12345678, controls+20(%rip)
    jne fail
    testl $8, recv_header+48(%rip)
    jz fail
    /* Too little space even for a header must not write partial headers. */
    movq $-1, controls(%rip)
    timestamp_receive 15, 2
    cmpq $0, recv_header+40(%rip)
    jne fail
    cmpq $-1, controls(%rip)
    jne fail
    testl $8, recv_header+48(%rip)
    jz fail
    timestamp_receive 0, 2
    cmpq $0, recv_header+40(%rip)
    jne fail
    testl $8, recv_header+48(%rip)
    jz fail
    /* Disable through the alias, then consume without any timestamp cmsg. */
    mov %r14d, %edi
    mov $1, %esi
    mov $\type, %edx
    lea zero(%rip), %r10
    mov $4, %r8d
    mov $SYS_setsockopt, %eax
    syscall
    expect 0
    timestamp_get \type, 0
    timestamp_receive 128, 0
    cmpq $0, recv_header+40(%rip)
    jne fail
    testl $0x28, recv_header+48(%rip)
    jnz fail
.endm

.section .rodata
bytes:
    .ascii "abcdefgh"
dgram_address:
    .short 1
    .byte 0
    .ascii "lkl-socket-abi-dgram"
.equ dgram_length, . - dgram_address
stream_address:
    .short 1
    .byte 0
    .ascii "lkl-socket-abi-stream"
.equ stream_length, . - stream_address
ipv4_loopback:
    .short 2
    .short 0
    .byte 127, 0, 0, 1
    .zero 8
ipv6_loopback:
    .short 10
    .short 0
    .long 0
    .zero 15
    .byte 1
    .long 0
netlink_address:
    .short 16, 0
    .long 0, 0
netlink_query:
    .long 32
    .short 18, 0x301 /* RTM_GETLINK, NLM_F_REQUEST|NLM_F_DUMP */
    .long 0x12345678, 0
    .byte 0, 0
    .short 0
    .long 0, 0, 0 /* dump all links; flags/change */
one:
    .long 1
zero:
    .long 0

.section .data
.balign 8
send_vectors:
    .quad bytes, 3, bytes+3, 5
recv_vectors:
    .quad received, 2, received+2, 6
send_header:
    .quad 0
    .long 0, 0
    .quad send_vectors, 2, 0, 0
    .long 0, 0
recv_header:
    .quad 0
    .long 0, 0
    .quad recv_vectors, 2, controls, 128
    .long 0, 0
rights_header:
    .quad 0
    .long 0, 0
    .quad send_vectors, 2, rights_control, 24
    .long 0, 0
rights_control:
    .quad 20
    .long 1, 1, 0, 0 /* SOL_SOCKET/SCM_RIGHTS; fd filled at runtime */
netlink_vector:
    .quad netlink_query, 32
netlink_send_header:
    .quad netlink_address
    .long 12, 0
    .quad netlink_vector, 1, 0, 0
    .long 0, 0
netlink_recv_vector:
    .quad netlink_reply, 4096
netlink_recv_header:
    .quad returned_address
    .long 128, 0
    .quad netlink_recv_vector, 1, controls, 128
    .long 0, 0
mmsg_send_vector_1:
    .quad bytes, 3
mmsg_send_vector_2:
    .quad bytes+3, 5
mmsg_recv_vector_1:
    .quad mmsg_received, 3
mmsg_recv_vector_2:
    .quad mmsg_received+3, 5
mmsg_send:
    .quad 0
    .long 0, 0
    .quad mmsg_send_vector_1, 1, 0, 0
    .long 0, 0, 0, 0
    .quad 0
    .long 0, 0
    .quad mmsg_send_vector_2, 1, 0, 0
    .long 0, 0, 0, 0
mmsg_recv:
    .quad 0
    .long 0, 0
    .quad mmsg_recv_vector_1, 1, 0, 0
    .long 0, 0, 0, 0
    .quad 0
    .long 0, 0
    .quad mmsg_recv_vector_2, 1, 0, 0
    .long 0, 0, 0, 0

large_send_vector:
    .quad large_source, LARGE_PAYLOAD
large_send_header:
    .quad 0
    .long 0, 0
    .quad large_send_vector, 1, 0, 0
    .long 0, 0
large_recv_vector:
    .quad large_destination, LARGE_PAYLOAD
large_recv_header:
    .quad 0
    .long 0, 0
    .quad large_recv_vector, 1, 0, 0
    .long 0, 0
one_byte_vector:
    .quad bytes, 1
many_rights_header:
    .quad 0
    .long 0, 0
    .quad one_byte_vector, 1, many_rights_control, 1032
    .long 0, 0
many_rights_control:
    .quad 1032
    .long 1, 1
    .zero 1016
force_buffer_size:
    .long 4194304
.section .bss
.balign 8
pair: .skip 8
received: .skip 16
returned_address: .skip 128
address_length: .skip 4
option: .skip 16
option_length: .skip 4
controls: .skip 4096
netlink_reply: .skip 4096
held_descriptors: .skip 4096
pipe_fds: .skip 8
poll_fd: .skip 8
wait_status: .skip 4
expected_pid: .skip 4
expected_uid: .skip 4
expected_gid: .skip 4
random_bytes: .skip 32
mmsg_received: .skip 8
mmsg_timeout: .skip 16
.balign 8
timestamp_before: .skip 16
timestamp_after: .skip 16
timestamp_saved: .skip 8

.balign 8
large_source: .skip LARGE_PAYLOAD
large_destination: .skip LARGE_PAYLOAD
.section .text
.global _start
_start:
    mov $1, %r15d
    /* EFAULT must not create or publish either endpoint. */
    mov $1, %edi
    mov $(1 | SOCK_FLAGS), %esi
    xor %edx, %edx
    mov $1, %r10d
    mov $SYS_socketpair, %eax
    syscall
    expect -14
    lea pair(%rip), %r10
    mov $SYS_socketpair, %eax
    syscall
    expect 0
    mov pair(%rip), %r12d
    mov pair+4(%rip), %r13d
    cmp %r12d, %r13d
    je fail
    /* Actual kernel descriptor flags, not just bridge metadata. */
    mov %r12d, %edi
    mov $1, %esi
    mov $SYS_fcntl, %eax
    syscall
    expect 1
    mov $3, %esi
    mov $SYS_fcntl, %eax
    syscall
    nonnegative
    test $0x800, %eax
    jz fail
    mov $2, %r15d
    movl $4, option_length(%rip)
    mov %r12d, %edi
    mov $1, %esi
    mov $3, %edx
    lea option(%rip), %r10
    lea option_length(%rip), %r8
    mov $SYS_getsockopt, %eax
    syscall
    expect 0
    cmpl $1, option(%rip)
    jne fail
    cmpl $4, option_length(%rip)
    jne fail
    mov $39, %edx /* SO_DOMAIN */
    mov $SYS_getsockopt, %eax
    syscall
    expect 0
    cmpl $1, option(%rip)
    jne fail
    mov $1, %r8d /* bad optlen pointer */
    mov $SYS_getsockopt, %eax
    syscall
    expect -14
    /* Linux socklen_t pointer validation and structure bounds. */
    movl $-1, address_length(%rip)
    lea returned_address(%rip), %rsi
    lea address_length(%rip), %rdx
    mov $SYS_getsockname, %eax
    syscall
    expect -22
    movl $128, address_length(%rip)
    mov $SYS_getsockname, %eax
    syscall
    expect 0
    cmpw $1, returned_address(%rip)
    jne fail
    /* Linux allows a NULL address with zero capacity; length still updates. */
    movl $0, address_length(%rip)
    xor %esi, %esi
    mov $SYS_getsockname, %eax
    syscall
    expect 0
    cmpl $2, address_length(%rip)
    jne fail
    mov $1, %esi
    mov $129, %edx
    mov $SYS_bind, %eax
    syscall
    expect -22
    mov $2, %edx
    mov $SYS_bind, %eax
    syscall
    expect -14
    /* SO_ATTACH_FILTER copies the nested sock_fprog before kernel validation. */
    mov $1, %esi
    mov $26, %edx
    mov $1, %r10d
    mov $16, %r8d
    mov $SYS_setsockopt, %eax
    syscall
    expect -14

    mov $3, %r15d
    mov $SYS_getpid, %eax
    syscall
    nonnegative
    mov %eax, expected_pid(%rip)
    mov $SYS_getuid, %eax
    syscall
    nonnegative
    mov %eax, expected_uid(%rip)
    mov $SYS_getgid, %eax
    syscall
    nonnegative
    mov %eax, expected_gid(%rip)
    /* Enable real SCM_CREDENTIALS and receive an explicitly converted cmsg. */
    mov %r13d, %edi
    mov $1, %esi
    mov $16, %edx
    lea one(%rip), %r10
    mov $4, %r8d
    mov $SYS_setsockopt, %eax
    syscall
    expect 0
    mov %r12d, %edi
    lea send_header(%rip), %rsi
    mov $MSG_NOSIGNAL, %edx
    mov $SYS_sendmsg, %eax
    syscall
    expect 8
    mov %r13d, %edi
    lea recv_header(%rip), %rsi
    mov $MSG_DONTWAIT, %edx
    mov $SYS_recvmsg, %eax
    syscall
    expect 8
    movabs $0x6867666564636261, %rax
    cmp %rax, received(%rip)
    jne fail
    cmpq $32, recv_header+40(%rip)
    jne fail
    cmpq $28, controls(%rip)
    jne fail
    cmpl $1, controls+8(%rip)
    jne fail
    cmpl $2, controls+12(%rip)
    jne fail
    mov controls+16(%rip), %eax
    cmpl %eax, expected_pid(%rip)
    jne fail
    mov controls+20(%rip), %eax
    cmpl %eax, expected_uid(%rip)
    jne fail
    mov controls+24(%rip), %eax
    cmpl %eax, expected_gid(%rip)
    jne fail
    testl $8, recv_header+48(%rip)
    jnz fail
    /* put_cmsg truncates payload, updates cmsg_len and sets MSG_CTRUNC. */
    mov %r12d, %edi
    lea send_header(%rip), %rsi
    mov $MSG_NOSIGNAL, %edx
    mov $SYS_sendmsg, %eax
    syscall
    expect 8
    mov %r13d, %edi
    movq $20, recv_header+40(%rip)
    lea recv_header(%rip), %rsi
    mov $MSG_DONTWAIT, %edx
    mov $SYS_recvmsg, %eax
    syscall
    expect 8
    cmpq $20, recv_header+40(%rip)
    jne fail
    cmpq $20, controls(%rip)
    jne fail
    testl $8, recv_header+48(%rip)
    jz fail
    /* SO_PEERCRED exposes the external Linux task identity. */
    movl $12, option_length(%rip)
    mov %r13d, %edi
    mov $1, %esi
    mov $17, %edx
    lea option(%rip), %r10
    lea option_length(%rip), %r8
    mov $SYS_getsockopt, %eax
    syscall
    expect 0
    mov option(%rip), %eax
    cmpl %eax, expected_pid(%rip)
    jne fail
    mov option+4(%rip), %eax
    cmpl %eax, expected_uid(%rip)
    jne fail
    mov option+8(%rip), %eax
    cmpl %eax, expected_gid(%rip)
    jne fail

#ifndef SOCKET_SINGLE_PROCESS
    /* Pass a real LKL pipe descriptor to a forked task. The receiver must
     * publish its newly installed logical fd and honor MSG_CMSG_CLOEXEC. */
    lea pipe_fds(%rip), %rdi
    mov $SYS_pipe, %eax
    syscall
    expect 0
    mov pipe_fds+4(%rip), %edi
    lea bytes(%rip), %rsi
    mov $1, %edx
    mov $SYS_write, %eax
    syscall
    expect 1
    mov pipe_fds(%rip), %eax
    mov %eax, rights_control+16(%rip)
    mov $SYS_fork, %eax
    syscall
    test %eax, %eax
    js fail
    jz rights_child
    mov %eax, %r14d
    mov %r12d, %edi
    lea rights_header(%rip), %rsi
    mov $MSG_NOSIGNAL, %edx
    mov $SYS_sendmsg, %eax
    syscall
    expect 8
    mov %r14d, %edi
    lea wait_status(%rip), %rsi
    xor %edx, %edx
    xor %r10d, %r10d
    mov $SYS_wait4, %eax
    syscall
    cmp %r14d, %eax
    jne fail
    cmpl $0, wait_status(%rip)
    jne fail
    mov pipe_fds(%rip), %edi
    mov $SYS_close, %eax
    syscall
    expect 0
    mov pipe_fds+4(%rip), %edi
    mov $SYS_close, %eax
    syscall
    expect 0
    jmp rights_done
rights_child:
    mov pipe_fds(%rip), %edi
    mov $SYS_close, %eax
    syscall
    expect 0
    mov pipe_fds+4(%rip), %edi
    mov $SYS_close, %eax
    syscall
    expect 0
    /* The socket is O_NONBLOCK and the parent's sendmsg races this child's start: wait for readiness with poll, then recvmsg
     * once.  A timeout is a distinct failure (exit 70), not a spin. */
    mov %r13d, poll_fd(%rip)
    movw $1, poll_fd+4(%rip) /* POLLIN */
    movw $0, poll_fd+6(%rip)
    lea poll_fd(%rip), %rdi
    mov $1, %esi
    mov $5000, %edx
    mov $SYS_poll, %eax
    syscall
    cmp $1, %rax
    jne rights_poll_fail
    testw $1, poll_fd+6(%rip)
    jz rights_poll_fail
    movq $128, recv_header+40(%rip)
    mov %r13d, %edi
    lea recv_header(%rip), %rsi
    mov $MSG_CMSG_CLOEXEC, %edx
    mov $SYS_recvmsg, %eax
    syscall
    expect 8
    cmpl $1, controls+12(%rip)
    je rights_first
    cmpq $28, controls(%rip)
    jne fail
    cmpl $2, controls+12(%rip)
    jne fail
    cmpq $20, controls+32(%rip)
    jne fail
    cmpl $1, controls+44(%rip)
    jne fail
    mov controls+48(%rip), %r14d
    jmp rights_found
rights_first:
    cmpq $20, controls(%rip)
    jne fail
    mov controls+16(%rip), %r14d
rights_found:
    mov %r14d, %edi
    mov $1, %esi
    mov $SYS_fcntl, %eax
    syscall
    expect 1
    mov %r14d, %edi
    lea received(%rip), %rsi
    mov $1, %edx
    mov $SYS_read, %eax
    syscall
    expect 1
    cmpb $'a', received(%rip)
    jne fail
    close_fd %r14d
    xor %edi, %edi
    mov $SYS_exit, %eax
    syscall
rights_poll_fail:
    mov $70, %edi
    mov $SYS_exit, %eax
    syscall
rights_done:
#endif
    mov %r13d, %edi
    lea received(%rip), %rsi
    mov $1, %edx
    mov $MSG_DONTWAIT, %r10d
    xor %r8d, %r8d
    xor %r9d, %r9d
    mov $SYS_recvfrom, %eax
    syscall
    expect -11
    /* Header, nested iovec and transfer-size failures are separate. */
    mov %r12d, %edi
    mov $1, %esi
    xor %edx, %edx
    mov $SYS_sendmsg, %eax
    syscall
    expect -14
    lea send_header(%rip), %rsi
    movq $1025, send_header+24(%rip)
    mov $SYS_sendmsg, %eax
    syscall
    expect -90
    movq $2, send_header+24(%rip)
    movq $1, send_vectors(%rip)
    mov $SYS_sendmsg, %eax
    syscall
    expect -14
    lea bytes(%rip), %rax
    mov %rax, send_vectors(%rip)
    movq $3, send_vectors+8(%rip)
    close_fd %r12d
    close_fd %r13d

    mov $4, %r15d
    /* Abstract AF_UNIX datagram addressing requires no filesystem cleanup. */
    mov $1, %edi
    mov $(2 | SOCK_FLAGS), %esi
    xor %edx, %edx
    mov $SYS_socket, %eax
    syscall
    nonnegative
    mov %eax, %r12d
    mov $SYS_socket, %eax
    syscall
    nonnegative
    mov %eax, %r13d
    mov %r13d, %edi
    lea dgram_address(%rip), %rsi
    mov $dgram_length, %edx
    mov $SYS_bind, %eax
    syscall
    expect 0
    mov %r12d, %edi
    lea bytes(%rip), %rsi
    mov $8, %edx
    mov $MSG_NOSIGNAL, %r10d
    lea dgram_address(%rip), %r8
    mov $dgram_length, %r9d
    mov $SYS_sendto, %eax
    syscall
    expect 8
    mov %r13d, %edi
    lea received(%rip), %rsi
    mov $8, %edx
    mov $MSG_DONTWAIT, %r10d
    lea returned_address(%rip), %r8
    lea address_length(%rip), %r9
    movl $128, address_length(%rip)
    mov $SYS_recvfrom, %eax
    syscall
    expect 8
    movabs $0x6867666564636261, %rax
    cmp %rax, received(%rip)
    jne fail
    /* Datagram message name + vectored payload use the dedicated nested ABI. */
    mov %r12d, %edi
    lea dgram_address(%rip), %rax
    mov %rax, send_header(%rip)
    movl $dgram_length, send_header+8(%rip)
    lea send_header(%rip), %rsi
    mov $MSG_NOSIGNAL, %edx
    mov $SYS_sendmsg, %eax
    syscall
    expect 8
    mov %r13d, %edi
    movq $128, recv_header+40(%rip)
    lea recv_header(%rip), %rsi
    mov $MSG_DONTWAIT, %edx
    mov $SYS_recvmsg, %eax
    syscall
    expect 8
    movabs $0x6867666564636261, %rax
    cmp %rax, received(%rip)
    jne fail
    /* MSG_TRUNC reports original datagram size without copying past capacity. */
    mov %r12d, %edi
    lea send_header(%rip), %rsi
    mov $MSG_NOSIGNAL, %edx
    mov $SYS_sendmsg, %eax
    syscall
    expect 8
    mov %r13d, %edi
    movq $-1, received(%rip)
    lea received(%rip), %rsi
    mov $2, %edx
    mov $(MSG_DONTWAIT | 0x20), %r10d
    xor %r8d, %r8d
    xor %r9d, %r9d
    mov $SYS_recvfrom, %eax
    syscall
    expect 8
    movabs $0xffffffffffff6261, %rax
    cmp %rax, received(%rip)
    jne fail
    /* F_DUPFD aliases the real socket; mode must never live on a guest fd. */
    mov %r13d, %edi
    xor %esi, %esi
    xor %edx, %edx
    mov $SYS_fcntl, %eax
    syscall
    nonnegative
    mov %eax, %r14d
    timestamp_case 29, 63, 1000, 8
    timestamp_case 35, 64, 1, 9
    timestamp_case 63, 29, 1000, 10
    timestamp_case 64, 35, 1, 11
    close_fd %r14d
    close_fd %r12d
    close_fd %r13d

    mov $5, %r15d
    /* Locally queued accept4, then accept: no thread, sleep, or outside peer. */
    mov $1, %edi
    mov $(1 | SOCK_FLAGS), %esi
    xor %edx, %edx
    mov $SYS_socket, %eax
    syscall
    nonnegative
    mov %eax, %r12d
    mov %r12d, %edi
    lea stream_address(%rip), %rsi
    mov $stream_length, %edx
    mov $SYS_bind, %eax
    syscall
    expect 0
    mov $2, %esi
    mov $SYS_listen, %eax
    syscall
    expect 0
    mov $1, %edi
    mov $(1 | SOCK_FLAGS), %esi
    xor %edx, %edx
    mov $SYS_socket, %eax
    syscall
    nonnegative
    mov %eax, %r13d
    mov %r13d, %edi
    lea stream_address(%rip), %rsi
    mov $stream_length, %edx
    mov $SYS_connect, %eax
    syscall
    expect 0
    mov %r12d, %edi
    lea returned_address(%rip), %rsi
    lea address_length(%rip), %rdx
    movl $128, address_length(%rip)
    mov $SOCK_FLAGS, %r10d
    mov $SYS_accept4, %eax
    syscall
    nonnegative
    mov %eax, %r14d
    mov %r14d, %edi
    mov $1, %esi
    mov $SYS_fcntl, %eax
    syscall
    expect 1
    mov $3, %esi
    mov $SYS_fcntl, %eax
    syscall
    nonnegative
    test $0x800, %eax
    jz fail
    mov %r13d, %edi
    lea returned_address(%rip), %rsi
    lea address_length(%rip), %rdx
    movl $128, address_length(%rip)
    mov $SYS_getpeername, %eax
    syscall
    expect 0
    cmpl $stream_length, address_length(%rip)
    jne fail
    cmpw $1, returned_address(%rip)
    jne fail
    lea bytes(%rip), %rsi
    mov $8, %edx
    mov $MSG_NOSIGNAL, %r10d
    xor %r8d, %r8d
    xor %r9d, %r9d
    mov $SYS_sendto, %eax
    syscall
    expect 8
    mov %r14d, %edi
    lea received(%rip), %rsi
    mov $8, %edx
    mov $MSG_DONTWAIT, %r10d
    mov $SYS_recvfrom, %eax
    syscall
    expect 8
    movabs $0x6867666564636261, %rax
    cmp %rax, received(%rip)
    jne fail
    mov %r13d, %edi
    mov $1, %esi
    mov $SYS_shutdown, %eax
    syscall
    expect 0
    mov %r14d, %edi
    lea received(%rip), %rsi
    mov $8, %edx
    mov $MSG_DONTWAIT, %r10d
    mov $SYS_recvfrom, %eax
    syscall
    expect 0
    close_fd %r14d
    close_fd %r13d
    mov $1, %edi
    mov $(1 | SOCK_FLAGS), %esi
    xor %edx, %edx
    mov $SYS_socket, %eax
    syscall
    nonnegative
    mov %eax, %r13d
    mov %r13d, %edi
    lea stream_address(%rip), %rsi
    mov $stream_length, %edx
    mov $SYS_connect, %eax
    syscall
    expect 0
    mov %r12d, %edi
    xor %esi, %esi
    xor %edx, %edx
    mov $SYS_accept, %eax
    syscall
    nonnegative
    mov %eax, %r14d
    mov %r14d, %edi
    mov $1, %esi
    mov $SYS_fcntl, %eax
    syscall
    expect 0
    close_fd %r14d
    close_fd %r13d
    close_fd %r12d

    mov $6, %r15d
    /* IPv4 loopback TCP uses the LKL stack only: ephemeral bind, queued
     * connect/accept, then an actual stream transfer. */
    mov $2, %edi
    mov $(1 | 0x80000), %esi
    xor %edx, %edx
    mov $SYS_socket, %eax
    syscall
    nonnegative
    mov %eax, %r12d
    mov %r12d, %edi
    lea ipv4_loopback(%rip), %rsi
    mov $16, %edx
    mov $SYS_bind, %eax
    syscall
    expect 0
    mov %r12d, %edi
    mov $2, %esi
    mov $SYS_listen, %eax
    syscall
    expect 0
    mov %r12d, %edi
    lea returned_address(%rip), %rsi
    lea address_length(%rip), %rdx
    movl $128, address_length(%rip)
    mov $SYS_getsockname, %eax
    syscall
    expect 0
    cmpl $16, address_length(%rip)
    jne fail
    cmpw $2, returned_address(%rip)
    jne fail
    cmpw $0, returned_address+2(%rip)
    je fail
    mov $2, %edi
    mov $(1 | 0x80000), %esi
    xor %edx, %edx
    mov $SYS_socket, %eax
    syscall
    nonnegative
    mov %eax, %r13d
    mov %r13d, %edi
    lea returned_address(%rip), %rsi
    mov $16, %edx
    mov $SYS_connect, %eax
    syscall
    expect 0
    mov %r12d, %edi
    xor %esi, %esi
    xor %edx, %edx
    mov $SOCK_FLAGS, %r10d
    mov $SYS_accept4, %eax
    syscall
    nonnegative
    mov %eax, %r14d
    mov %r13d, %edi
    lea bytes(%rip), %rsi
    mov $8, %edx
    mov $MSG_NOSIGNAL, %r10d
    xor %r8d, %r8d
    xor %r9d, %r9d
    mov $SYS_sendto, %eax
    syscall
    expect 8
    mov %r14d, %edi
    lea received(%rip), %rsi
    mov $8, %edx
    mov $MSG_DONTWAIT, %r10d
    xor %r8d, %r8d
    xor %r9d, %r9d
    mov $SYS_recvfrom, %eax
    syscall
    expect 8
    movabs $0x6867666564636261, %rax
    cmp %rax, received(%rip)
    jne fail
    close_fd %r14d
    close_fd %r13d
    close_fd %r12d

    /* IPv4 loopback UDP echo path and sockaddr output conversion. */
    mov $2, %edi
    mov $(2 | SOCK_FLAGS), %esi
    xor %edx, %edx
    mov $SYS_socket, %eax
    syscall
    nonnegative
    mov %eax, %r12d
    mov $2, %edi
    mov $(2 | SOCK_FLAGS), %esi
    xor %edx, %edx
    mov $SYS_socket, %eax
    syscall
    nonnegative
    mov %eax, %r13d
    mov %r13d, %edi
    lea ipv4_loopback(%rip), %rsi
    mov $16, %edx
    mov $SYS_bind, %eax
    syscall
    expect 0
    mov %r13d, %edi
    lea returned_address(%rip), %rsi
    lea address_length(%rip), %rdx
    movl $128, address_length(%rip)
    mov $SYS_getsockname, %eax
    syscall
    expect 0
    mov %r12d, %edi
    lea bytes(%rip), %rsi
    mov $8, %edx
    mov $MSG_NOSIGNAL, %r10d
    lea returned_address(%rip), %r8
    mov $16, %r9d
    mov $SYS_sendto, %eax
    syscall
    expect 8
    mov %r13d, %edi
    lea received(%rip), %rsi
    mov $8, %edx
    mov $MSG_DONTWAIT, %r10d
    xor %r8d, %r8d
    xor %r9d, %r9d
    mov $SYS_recvfrom, %eax
    syscall
    expect 8
    movabs $0x6867666564636261, %rax
    cmp %rax, received(%rip)
    jne fail
    close_fd %r12d
    close_fd %r13d

    /* Batched datagram scatter/gather updates every x86 mmsghdr length. */
    mov $1, %edi
    mov $(2 | SOCK_FLAGS), %esi
    xor %edx, %edx
    lea pair(%rip), %r10
    mov $SYS_socketpair, %eax
    syscall
    expect 0
    mov pair(%rip), %r12d
    mov pair+4(%rip), %r13d
    mov %r12d, %edi
    lea mmsg_send(%rip), %rsi
    mov $2, %edx
    mov $MSG_NOSIGNAL, %r10d
    mov $SYS_sendmmsg, %eax
    syscall
    expect 2
    cmpl $3, mmsg_send+56(%rip)
    jne fail
    cmpl $5, mmsg_send+120(%rip)
    jne fail
    mov %r13d, %edi
    lea mmsg_recv(%rip), %rsi
    mov $2, %edx
    mov $MSG_DONTWAIT, %r10d
    xor %r8d, %r8d
    mov $SYS_recvmmsg, %eax
    syscall
    expect 2
    cmpl $3, mmsg_recv+56(%rip)
    jne fail
    cmpl $5, mmsg_recv+120(%rip)
    jne fail
    movabs $0x6867666564636261, %rax
    cmp %rax, mmsg_received(%rip)
    jne fail
    /* SOCK_NONBLOCK remains an open-file status flag even without
     * MSG_DONTWAIT; an empty receive therefore wins over a zero timeout. */
    mov %r13d, %edi
    lea mmsg_recv(%rip), %rsi
    mov $1, %edx
    xor %r10d, %r10d
    lea mmsg_timeout(%rip), %r8
    mov $SYS_recvmmsg, %eax
    syscall
    expect -11
    close_fd %r12d
    close_fd %r13d

    /* AF_UNIX SOCK_SEQPACKET and AF_INET6 are native LKL socket families. */
    mov $1, %edi
    mov $(5 | SOCK_FLAGS), %esi
    xor %edx, %edx
    lea pair(%rip), %r10
    mov $SYS_socketpair, %eax
    syscall
    expect 0
    mov pair(%rip), %r12d
    mov pair+4(%rip), %r13d
    close_fd %r12d
    close_fd %r13d
    mov $10, %edi
    mov $(2 | SOCK_FLAGS), %esi
    xor %edx, %edx
    mov $SYS_socket, %eax
    syscall
    nonnegative
    mov %eax, %r12d
    mov %r12d, %edi
    lea ipv6_loopback(%rip), %rsi
    mov $28, %edx
    mov $SYS_bind, %eax
    syscall
    expect 0
    close_fd %r12d

    /* Entropy comes from LKL and unknown GRND bits remain an honest EINVAL. */
    lea random_bytes(%rip), %rdi
    mov $32, %esi
    xor %edx, %edx
    mov $SYS_getrandom, %eax
    syscall
    expect 32
    mov random_bytes(%rip), %rax
    or random_bytes+8(%rip), %rax
    or random_bytes+16(%rip), %rax
    or random_bytes+24(%rip), %rax
    jz fail
    lea random_bytes(%rip), %rdi
    mov $1, %esi
    mov $8, %edx
    mov $SYS_getrandom, %eax
    syscall
    expect -22

    mov $6, %r15d
    /* Real route socket and single bounded RTM_GETLINK for local loopback. */
    mov $16, %edi
    mov $(3 | SOCK_FLAGS), %esi
    xor %edx, %edx
    mov $SYS_socket, %eax
    syscall
    nonnegative
    mov %eax, %r12d
    mov %r12d, %edi
    lea netlink_address(%rip), %rsi
    mov $12, %edx
    mov $SYS_bind, %eax
    syscall
    expect 0
    mov $270, %esi
    mov $11, %edx /* NETLINK_EXT_ACK */
    lea one(%rip), %r10
    mov $4, %r8d
    mov $SYS_setsockopt, %eax
    syscall
    expect 0
    mov $10, %edx /* NETLINK_CAP_ACK */
    mov $SYS_setsockopt, %eax
    syscall
    expect 0
    mov $3, %edx /* NETLINK_PKTINFO */
    mov $SYS_setsockopt, %eax
    syscall
    expect 0
    lea returned_address(%rip), %rsi
    lea address_length(%rip), %rdx
    movl $128, address_length(%rip)
    mov $SYS_getsockname, %eax
    syscall
    expect 0
    cmpl $12, address_length(%rip)
    jne fail
    cmpw $16, returned_address(%rip)
    jne fail
    lea netlink_send_header(%rip), %rsi
    xor %edx, %edx
    mov $SYS_sendmsg, %eax
    syscall
    expect 32
    lea netlink_recv_header(%rip), %rsi
    mov $MSG_DONTWAIT, %edx
    mov $SYS_recvmsg, %eax
    syscall
    cmp $32, %rax
    jl fail
    cmp $4096, %rax
    jg fail
    cmpl $32, netlink_reply(%rip)
    jb fail
    cmpw $16, netlink_reply+4(%rip) /* RTM_NEWLINK, not synthetic echo */
    jne fail
    cmpl $0x12345678, netlink_reply+8(%rip)
    jne fail
    cmpl $1, netlink_reply+20(%rip)
    jne fail
    testl $8, netlink_reply+24(%rip) /* IFF_LOOPBACK */
    jz fail
    testl $0x28, netlink_recv_header+48(%rip) /* no data/control truncation */
    jnz fail
    cmpl $0, returned_address+4(%rip) /* kernel sender port id */
    jne fail
    cmpq $24, netlink_recv_header+40(%rip)
    jne fail
    cmpq $20, controls(%rip)
    jne fail
    cmpl $270, controls+8(%rip)
    jne fail
    cmpl $3, controls+12(%rip)
    jne fail
    close_fd %r12d
    /* NETLINK_KOBJECT_UEVENT is a real protocol endpoint, not a host shim. */
    mov $16, %edi
    mov $(2 | SOCK_FLAGS), %esi
    mov $15, %edx
    mov $SYS_socket, %eax
    syscall
    nonnegative
    mov %eax, %r12d
    close_fd %r12d

    mov $8, %r15d
    /* A single stream sendmsg/recvmsg request exceeds 1 MiB. Nonblocking
     * progress keeps the fixture single-task while exercising repeated
     * bounded worker-memory copies for one logical message request. */
    mov $1, %edi
    mov $(1 | SOCK_FLAGS), %esi
    xor %edx, %edx
    lea pair(%rip), %r10
    mov $SYS_socketpair, %eax
    syscall
    expect 0
    mov pair(%rip), %r12d
    mov pair+4(%rip), %r13d
    lea large_source(%rip), %rbx
    mov $(LARGE_PAYLOAD / 8), %ecx
    movabs $0x5aa55aa569963cc3, %rax
.Llarge_fill:
    mov %rax, (%rbx)
    add $8, %rbx
    loop .Llarge_fill
    xor %r8d, %r8d
    xor %r9d, %r9d
.Llarge_stream:
    cmp $LARGE_PAYLOAD, %r8
    je .Llarge_drain
    lea large_source(%rip), %rax
    add %r8, %rax
    mov %rax, large_send_vector(%rip)
    mov $LARGE_PAYLOAD, %rax
    sub %r8, %rax
    mov %rax, large_send_vector+8(%rip)
    mov %r12d, %edi
    lea large_send_header(%rip), %rsi
    mov $(MSG_DONTWAIT | MSG_NOSIGNAL), %edx
    mov $SYS_sendmsg, %eax
    syscall
    cmp $-11, %rax
    je .Llarge_drain
    test %rax, %rax
    jle fail
    add %rax, %r8
.Llarge_drain:
    cmp %r8, %r9
    je .Llarge_stream
    lea large_destination(%rip), %rax
    add %r9, %rax
    mov %rax, large_recv_vector(%rip)
    mov $LARGE_PAYLOAD, %rax
    sub %r9, %rax
    mov %rax, large_recv_vector+8(%rip)
    mov %r13d, %edi
    lea large_recv_header(%rip), %rsi
    mov $MSG_DONTWAIT, %edx
    mov $SYS_recvmsg, %eax
    syscall
    test %rax, %rax
    jle fail
    add %rax, %r9
    cmp $LARGE_PAYLOAD, %r9
    jne .Llarge_stream
    cmp $LARGE_PAYLOAD, %r8
    jne .Llarge_stream
    lea large_source(%rip), %rbx
    lea large_destination(%rip), %rdx
    mov $(LARGE_PAYLOAD / 8), %ecx
.Llarge_compare:
    mov (%rbx), %rax
    cmp (%rdx), %rax
    jne fail
    add $8, %rbx
    add $8, %rdx
    loop .Llarge_compare
    close_fd %r12d
    close_fd %r13d

    mov $9, %r15d
    /* AF_UNIX datagrams remain atomic above 1 MiB when SO_SNDBUF permits it;
     * MSG_PEEK preserves the packet and MSG_TRUNC reports its full length. */
    mov $1, %edi
    mov $(2 | SOCK_FLAGS), %esi
    xor %edx, %edx
    lea pair(%rip), %r10
    mov $SYS_socketpair, %eax
    syscall
    expect 0
    mov pair(%rip), %r12d
    mov pair+4(%rip), %r13d
    mov %r12d, %edi
    mov $1, %esi
    mov $32, %edx
    lea force_buffer_size(%rip), %r10
    mov $4, %r8d
    mov $SYS_setsockopt, %eax
    syscall
    expect 0
    mov %r13d, %edi
    mov $33, %edx
    mov $SYS_setsockopt, %eax
    syscall
    expect 0
    lea large_destination(%rip), %rdi
    mov $(LARGE_PAYLOAD / 8), %ecx
    xor %eax, %eax
    rep stosq
    lea large_source(%rip), %rax
    mov %rax, large_send_vector(%rip)
    movq $LARGE_PAYLOAD, large_send_vector+8(%rip)
    mov %r12d, %edi
    lea large_send_header(%rip), %rsi
    mov $MSG_NOSIGNAL, %edx
    mov $SYS_sendmsg, %eax
    syscall
    expect LARGE_PAYLOAD
    lea large_destination(%rip), %rax
    mov %rax, large_recv_vector(%rip)
    movq $LARGE_PAYLOAD, large_recv_vector+8(%rip)
    mov %r13d, %edi
    lea large_recv_header(%rip), %rsi
    mov $(MSG_DONTWAIT | MSG_PEEK), %edx
    mov $SYS_recvmsg, %eax
    syscall
    expect LARGE_PAYLOAD
    movq $SHORT_DGRAM, large_recv_vector+8(%rip)
    mov %r13d, %edi
    lea large_recv_header(%rip), %rsi
    mov $(MSG_DONTWAIT | MSG_TRUNC), %edx
    mov $SYS_recvmsg, %eax
    syscall
    expect LARGE_PAYLOAD
    testl $MSG_TRUNC, large_recv_header+48(%rip)
    jz fail
    mov large_source(%rip), %rax
    cmp large_destination(%rip), %rax
    jne fail
    mov large_source+SHORT_DGRAM-8(%rip), %rax
    cmp large_destination+SHORT_DGRAM-8(%rip), %rax
    jne fail

    mov $10, %r15d
    /* Buffer sizing and SO_PASSSEC are real per-socket kernel state. */
    movl $4, option_length(%rip)
    mov %r12d, %edi
    mov $1, %esi
    mov $7, %edx
    lea option(%rip), %r10
    lea option_length(%rip), %r8
    mov $SYS_getsockopt, %eax
    syscall
    expect 0
    cmpl $LARGE_PAYLOAD, option(%rip)
    jle fail
    movl $4, option_length(%rip)
    mov %r13d, %edi
    mov $8, %edx
    mov $SYS_getsockopt, %eax
    syscall
    expect 0
    cmpl $LARGE_PAYLOAD, option(%rip)
    jle fail
    mov %r13d, %edi
    mov $34, %edx
    lea one(%rip), %r10
    mov $4, %r8d
    mov $SYS_setsockopt, %eax
    syscall
    expect 0
    movl $4, option_length(%rip)
    lea option(%rip), %r10
    lea option_length(%rip), %r8
    mov $SYS_getsockopt, %eax
    syscall
    expect 0
    cmpl $1, option(%rip)
    jne fail
    mov %r13d, %edi
    mov $34, %edx
    lea zero(%rip), %r10
    mov $4, %r8d
    mov $SYS_setsockopt, %eax
    syscall
    expect 0
    mov $11, %r15d
    /* SO_PEEK_OFF advances on peeks and retreats when data is consumed. */
    mov %r12d, %edi
    lea bytes(%rip), %rsi
    mov $8, %edx
    mov $MSG_NOSIGNAL, %r10d
    xor %r8d, %r8d
    xor %r9d, %r9d
    mov $SYS_sendto, %eax
    syscall
    expect 8
    mov %r13d, %edi
    mov $1, %esi
    mov $42, %edx
    lea option(%rip), %r10
    movl $2, option(%rip)
    mov $4, %r8d
    mov $SYS_setsockopt, %eax
    syscall
    expect 0
    mov %r13d, %edi
    lea received(%rip), %rsi
    mov $2, %edx
    mov $(MSG_DONTWAIT | MSG_PEEK), %r10d
    xor %r8d, %r8d
    xor %r9d, %r9d
    mov $SYS_recvfrom, %eax
    syscall
    expect 2
    cmpw $0x6463, received(%rip)
    jne fail
    movl $4, option_length(%rip)
    mov %r13d, %edi
    mov $1, %esi
    mov $42, %edx
    lea option(%rip), %r10
    lea option_length(%rip), %r8
    mov $SYS_getsockopt, %eax
    syscall
    expect 0
    cmpl $4, option(%rip)
    jne fail
    mov %r13d, %edi
    lea received(%rip), %rsi
    mov $2, %edx
    mov $MSG_DONTWAIT, %r10d
    xor %r8d, %r8d
    xor %r9d, %r9d
    mov $SYS_recvfrom, %eax
    syscall
    expect 2
    cmpw $0x6261, received(%rip)
    jne fail
    movl $4, option_length(%rip)
    mov %r13d, %edi
    mov $1, %esi
    mov $42, %edx
    lea option(%rip), %r10
    lea option_length(%rip), %r8
    mov $SYS_getsockopt, %eax
    syscall
    expect 0
    cmpl $0, option(%rip)
    jne fail
    mov %r13d, %edi
    lea received(%rip), %rsi
    mov $8, %edx
    mov $MSG_DONTWAIT, %r10d
    xor %r8d, %r8d
    xor %r9d, %r9d
    mov $SYS_recvfrom, %eax
    syscall
    expect -11

    mov $12, %r15d
    /* Linux accepts at most SCM_MAX_FD=253 descriptors in one SCM_RIGHTS
     * element. All received descriptors must be published and CLOEXEC. */
    lea pipe_fds(%rip), %rdi
    mov $SYS_pipe, %eax
    syscall
    expect 0
    mov pipe_fds(%rip), %eax
    lea many_rights_control+16(%rip), %rbx
    mov $254, %ecx
.Lmany_rights_fill:
    mov %eax, (%rbx)
    add $4, %rbx
    loop .Lmany_rights_fill
    mov %r12d, %edi
    lea many_rights_header(%rip), %rsi
    mov $MSG_NOSIGNAL, %edx
    mov $SYS_sendmsg, %eax
    syscall
    expect -22
    mov pipe_fds+4(%rip), %edi
    lea bytes(%rip), %rsi
    mov $1, %edx
    mov $SYS_write, %eax
    syscall
    expect 1
    movq $1028, many_rights_control(%rip)
    mov %r12d, %edi
    lea many_rights_header(%rip), %rsi
    mov $MSG_NOSIGNAL, %edx
    mov $SYS_sendmsg, %eax
    syscall
    expect 1
    movq $4096, recv_header+40(%rip)
    mov %r13d, %edi
    lea recv_header(%rip), %rsi
    mov $(MSG_DONTWAIT | MSG_CMSG_CLOEXEC), %edx
    mov $SYS_recvmsg, %eax
    syscall
    expect 1
    cmpq $1028, controls(%rip)
    jne fail
    cmpl $1, controls+8(%rip)
    jne fail
    cmpl $1, controls+12(%rip)
    jne fail
    mov controls+16(%rip), %edi
    lea received(%rip), %rsi
    mov $1, %edx
    mov $SYS_read, %eax
    syscall
    expect 1
    cmpb $'a', received(%rip)
    jne fail
    lea controls+16(%rip), %rbx
    mov $253, %ebp
.Lmany_rights_close:
    mov (%rbx), %edi
    mov $1, %esi
    mov $SYS_fcntl, %eax
    syscall
    expect 1
    mov (%rbx), %edi
    mov $SYS_close, %eax
    syscall
    expect 0
    add $4, %rbx
    dec %ebp
    jnz .Lmany_rights_close
    close_fd pipe_fds(%rip)
    close_fd pipe_fds+4(%rip)
    close_fd %r12d
    close_fd %r13d

    mov $7, %r15d
    /* Fill bounded fd namespace. A pair with one free slot must roll back. */
    xor %ebp, %ebp
    lea held_descriptors(%rip), %rbx
fill_fds:
    mov $1, %edi
    mov $(2 | SOCK_FLAGS), %esi
    xor %edx, %edx
    mov $SYS_socket, %eax
    syscall
    cmp $-24, %rax
    je full_fds
    nonnegative
    cmp $1024, %ebp
    jae fail
    mov %eax, (%rbx,%rbp,4)
    inc %ebp
    jmp fill_fds
full_fds:
    test %ebp, %ebp
    jz fail
    dec %ebp
    mov (%rbx,%rbp,4), %r12d
    close_fd %r12d
    movq $-1, pair(%rip)
    mov $1, %edi
    mov $(2 | SOCK_FLAGS), %esi
    xor %edx, %edx
    lea pair(%rip), %r10
    mov $SYS_socketpair, %eax
    syscall
    expect -24
    cmpq $-1, pair(%rip)
    jne fail
    mov $SYS_socket, %eax
    syscall
    cmp %r12d, %eax
    jne fail
    close_fd %r12d
release_fds:
    test %ebp, %ebp
    jz success
    dec %ebp
    mov (%rbx,%rbp,4), %edi
    mov $SYS_close, %eax
    syscall
    expect 0
    jmp release_fds
success:
    xor %edi, %edi
    mov $SYS_exit, %eax
    syscall
fail:
    mov %r15d, %edi
    mov $SYS_exit, %eax
    syscall
.section .note.GNU-stack,"",@progbits
