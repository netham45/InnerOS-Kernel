#ifndef PS5_IFACE_FUNCTION_SOCKET_H
#define PS5_IFACE_FUNCTION_SOCKET_H
#include "ps5/iface/runtime/callback_wait.h"
#ifndef PS5_ROUTE_KERNEL_ENV
#define PS5_ROUTE_KERNEL_ENV 1
#endif
#include "ps5/iface/runtime/cfi_route.h"

/* Target 10.60 ABIs: ~/ps5_kernel/research/G_sockfile.md Q32--34.
 * These are kernel-buffer adapters, NOT casts of syscall wrappers to the
 * incompatible native direct-argument signatures. No user memory is used.
 * Every descriptor, name allocation and file hold belongs to this invocation.
 */
struct thread; struct file; struct socket; struct sockaddr; struct ucred;
struct mbuf; struct uio; struct socket_args; struct listen_args;
struct shutdown_args; struct malloc_type;
struct ps5_io_iovec { void *base; uint64_t length; };
struct ps5_io_uio {
    struct ps5_io_iovec *iov;
    int32_t iovcnt, padding;
    int64_t offset, resid;
    int32_t segflg, rw;
    struct thread *td;
};
struct ps5_io_addr {
    uint8_t sin_len, sin_family;
    uint16_t sin_port;
    struct { uint32_t s_addr; } sin_addr;
    uint8_t zero[8];
};
struct ps5_io_sockopt {
    int32_t direction, level, name, padding;
    void *value;
    uint64_t size;
    struct thread *td;
};
_Static_assert(sizeof(struct ps5_io_uio) == 48, "target uio extent");
_Static_assert(sizeof(struct ps5_io_addr) == 16, "target IPv4 sockaddr extent");
_Static_assert(offsetof(struct ps5_io_sockopt, td) == 32, "kernel option selector");

/* Every callable and DATA operand is generated from a typed family binding.
 * No handwritten image addresses are executable in this fixture. */
#define PS5_IO_SOCKET PS5_BINDING_KIMPORTS_KERN_SOCKET_TEXT_OFFSET
#define PS5_IO_BIND PS5_BINDING_KIMPORTS_KERN_BINDAT_TEXT_OFFSET
#define PS5_IO_CONNECT PS5_BINDING_KIMPORTS_KERN_CONNECTAT_TEXT_OFFSET
#define PS5_IO_NAME PS5_BINDING_KIMPORTS_KERN_GETSOCKNAME_TEXT_OFFSET
#define PS5_IO_ACCEPT PS5_BINDING_KIMPORTS_KERN_ACCEPT_TEXT_OFFSET
#define PS5_IO_LISTEN PS5_BINDING_KIMPORTS_KERN_LISTEN_TEXT_OFFSET
#define PS5_IO_SHUTDOWN PS5_BINDING_KIMPORTS_KERN_SHUTDOWN_TEXT_OFFSET
#define PS5_IO_FGET PS5_BINDING_HELPERS_FGET_TEXT_OFFSET
#define PS5_IO_FDROP PS5_BINDING_HELPERS_FDROP_TEXT_OFFSET
#define PS5_IO_CLOSE PS5_BINDING_KIMPORTS_KERN_CLOSE_TEXT_OFFSET
#define PS5_IO_FREE PS5_BINDING_HELPERS_FREE_TEXT_OFFSET
#define PS5_IO_SONAME PS5_BINDING_SYMBOL_M_SONAME_DATA_OFFSET
#define PS5_IO_SEND PS5_BINDING_HELPERS_SOSEND_TEXT_OFFSET
#define PS5_IO_RECEIVE PS5_BINDING_HELPERS_SORECEIVE_TEXT_OFFSET
#define PS5_IO_SETOPT PS5_BINDING_HELPERS_SOSETOPT_TEXT_OFFSET
#define PS5_IO_GETOPT PS5_BINDING_HELPERS_SOGETOPT_TEXT_OFFSET
#define PS5_IO_POLL PS5_BINDING_KIMPORTS_SOPOLL_TEXT_OFFSET
#define PS5_IO_LOCK PS5_BINDING_KIMPORTS_MTX_LOCK_FLAGS_TEXT_OFFSET
#define PS5_IO_UNLOCK PS5_BINDING_KIMPORTS_MTX_UNLOCK_FLAGS_TEXT_OFFSET
#define PS5_IO_IOCTL PS5_BINDING_KIMPORTS_KERN_IOCTL_TEXT_OFFSET
#define PS5_IO_FN(uap, offset, type) ((type)(uintptr_t)((uap)[1] + (offset)))
#define PS5_IO_READY_ATTEMPTS 256u
#define PS5_IO_READY_TICK_SBT 4294967LL /* one millisecond */

static int ps5_io_pointer(uintptr_t value)
{
    return value != 0 && (value & 7) == 0 && (value >> 48) == 0xffff;
}

static int ps5_io_context(void *td, const uint64_t uap[6])
{
    return td && uap && ps5_io_pointer((uintptr_t)td) &&
        ps5_io_pointer(uap[1]) && !(uap[1] & 0xfff) &&
        ps5_io_pointer(uap[3]) && !(uap[3] & 0xfff);
}

static uint64_t ps5_io_result(struct iface_checks checks)
{
    return IFACE_WORD(checks.failed ? IFACE_STATUS_FAIL : IFACE_STATUS_PASS,
                      checks.count, checks.failed);
}

static int ps5_io_errno(struct iface_checks *checks, int error, int expected,
                        const char *description)
{
    return IFACE_SHARED_SOCKET_ERRNO(checks, error, expected, description);
}

static int ps5_io_drop(void *td, const uint64_t uap[6], struct file *fp)
{
    return PS5_IO_FN(uap, PS5_IO_FDROP,
        int (*)(struct file *, struct thread *))(fp, td);
}

static int ps5_io_get(void *td, const uint64_t uap[6], int fd, struct file **fp)
{
    *fp = NULL;
    /* Native fixtures request NULL rights; no requested rights are discarded. */
    return PS5_IO_FN(uap, PS5_IO_FGET,
        int (*)(struct thread *, int, struct file **, int))(td, fd, fp, 0);
}

static void ps5_io_close(struct iface_checks *checks, void *td,
                          const uint64_t uap[6], int fd)
{
    if (fd >= 0)
        ps5_io_errno(checks, PS5_IO_FN(uap, PS5_IO_CLOSE,
            int (*)(struct thread *, int))(td, fd), 0,
            "close owned native descriptor");
}

static int ps5_io_socket(struct iface_checks *checks, void *td,
                         const uint64_t uap[6], int type)
{
    uint64_t args[3] = {2, (uint64_t)(type | ps5_iface_value(PS5_FW_PS5_CONST_SOCKET_NONBLOCK_FLAG)), 0};
    struct file *fp = NULL;
    int fd, error;
    error = PS5_IO_FN(uap, PS5_IO_SOCKET,
        int (*)(struct thread *, struct socket_args *))(td, (void *)args);
    if (!ps5_io_errno(checks, error, 0, "create private nonblocking IPv4 socket"))
        return -1;
    fd = (int)*(const uint64_t *)((const uint8_t *)td +
        PS5_BINDING_KABI_OFFSET_THREAD_TD_RETVAL_FIELD_OFFSET);
    if (!iface_check(checks, fd >= 0 && fd <= 1048576,
                     "socket returns an owned descriptor"))
        return -1;
    error = ps5_io_get(td, uap, fd, &fp);
    if (ps5_io_errno(checks, error, 0, "resolve created socket") &&
        iface_check(checks, ps5_io_pointer((uintptr_t)fp), "live socket file pointer")) {
        /* G_sockfile Q34: target file type +0x20, flags +0x24. */
        IFACE_SHARED_SOCKET_FILE(checks,
            *(const uint16_t *)((const uint8_t *)fp +
                PS5_BINDING_HELPERS_FILE_F_TYPE_FIELD_OFFSET),
            *(const uint32_t *)((const uint8_t *)fp +
                PS5_BINDING_HELPERS_FILE_F_FLAG_FIELD_OFFSET),
            ps5_iface_value(PS5_FW_PS5_CONST_DTYPE_SOCKET),
            ps5_iface_value(PS5_FW_PS5_CONST_FFLAG_NONBLOCK));
        ps5_io_errno(checks, ps5_io_drop(td, uap, fp), 0, "release socket lookup hold");
    }
    return fd;
}

static int ps5_io_held_socket(struct iface_checks *checks, void *td,
                              const uint64_t uap[6], int fd,
                              struct file **fp, struct socket **so)
{
    int error = ps5_io_get(td, uap, fd, fp);
    if (error != 0)
        return error;
    if (!iface_check(checks, ps5_io_pointer((uintptr_t)*fp), "held file pointer"))
        return 22;
    if (!iface_check(checks,
        *(const uint16_t *)((const uint8_t *)*fp +
            PS5_BINDING_HELPERS_FILE_F_TYPE_FIELD_OFFSET) ==
                ps5_iface_value(PS5_FW_PS5_CONST_DTYPE_SOCKET),
        "held file is a socket")) {
        ps5_io_drop(td, uap, *fp);
        *fp = NULL;
        return 38;
    }
    *so = *(struct socket **)((uint8_t *)*fp +
        PS5_BINDING_KABI_OFFSET_FILE_F_DATA_FIELD_OFFSET);
    if (!iface_check(checks, ps5_io_pointer((uintptr_t)*so), "live socket data pointer")) {
        ps5_io_drop(td, uap, *fp);
        *fp = NULL;
        return 22;
    }
    return 0;
}

static int ps5_io_bound(struct iface_checks *checks, void *td,
                        const uint64_t uap[6], int fd, struct ps5_io_addr *address)
{
    struct sockaddr *name = NULL;
    unsigned length = sizeof(*address);
    int error, valid = 0;
    struct ps5_io_addr requested = {16, 2, 0, {0x0100007f}, {0}};
    error = PS5_IO_FN(uap, PS5_IO_BIND,
        int (*)(struct thread *, int, int, struct sockaddr *))
        (td, -100, fd, (void *)&requested);
    if (!ps5_io_errno(checks, error, 0, "bind private loopback ephemeral address"))
        return 0;
    error = PS5_IO_FN(uap, PS5_IO_NAME,
        int (*)(struct thread *, int, struct sockaddr **, unsigned *))
        (td, fd, &name, &length);
    if (ps5_io_errno(checks, error, 0, "read back bound native socket address") &&
        iface_check(checks, ps5_io_pointer((uintptr_t)name) && length == 16,
            "getsockname returns complete allocated IPv4 address")) {
        *address = *(const struct ps5_io_addr *)name;
        valid = IFACE_SHARED_BOUND_ADDR(checks, address, 2, 0x0100007f);
    }
    if (ps5_io_pointer((uintptr_t)name))
        PS5_IO_FN(uap, PS5_IO_FREE, void (*)(void *, struct malloc_type *))
            (name, (void *)(uintptr_t)(uap[3] + PS5_IO_SONAME));
    return valid;
}

static int ps5_io_option(struct iface_checks *checks, void *td,
                         const uint64_t uap[6], int fd, int set, int name,
                         void *value, uint64_t *length)
{
    struct file *fp = NULL;
    struct socket *so = NULL;
    struct ps5_io_sockopt option = {set, 0xffff, name, 0, value, *length, NULL};
    int error = ps5_io_held_socket(checks, td, uap, fd, &fp, &so);
    if (error != 0)
        return error;
    /* sockopt.td=NULL selects kernel memcpy, not user copyin/copyout.
     * G_sockfile Q32, instructions 0x532734/0x533d12. */
    if (set)
        error = PS5_IO_FN(uap, PS5_IO_SETOPT,
            int (*)(struct socket *, struct ps5_io_sockopt *, struct thread *))
            (so, &option, td);
    else
        error = PS5_IO_FN(uap, PS5_IO_GETOPT,
            int (*)(struct socket *, struct ps5_io_sockopt *))(so, &option);
    *length = option.size;
    ps5_io_errno(checks, ps5_io_drop(td, uap, fp), 0, "release option file hold");
    return error;
}
/* The syscall-level option entrypoints are also proven bindings. Exercise
 * their fd rejection on a kernel-owned argument record, while successful
 * kernel-buffer transfers use the SYSSPACE socket-level engine above. */
static void ps5_io_option_wrapper(struct iface_checks *checks, void *td,
                                  const uint64_t uap[6], int get)
{
    uint64_t args[5] = {(uint64_t)-1, 0xffff, 4, 0, 0};
    int error = PS5_IO_FN(uap, get ?
        PS5_BINDING_KIMPORTS_KERN_GETSOCKOPT_TEXT_OFFSET :
        PS5_BINDING_KIMPORTS_KERN_SETSOCKOPT_TEXT_OFFSET,
        int (*)(struct thread *, void *))(td, args);
    ps5_io_errno(checks, error, 9, "socket option syscall rejects invalid descriptor");
}


static void ps5_io_uio_init(struct ps5_io_uio *uio, struct ps5_io_iovec *iov,
                             void *bytes, uint64_t length, int rw, void *td)
{
    *iov = (struct ps5_io_iovec){bytes, length};
    *uio = (struct ps5_io_uio){iov, 1, 0, 0, (int64_t)length, 1, rw, td};
}

static int ps5_io_send(struct iface_checks *checks, void *td,
                       const uint64_t uap[6], int fd, void *bytes, uint64_t length)
{
    struct file *fp = NULL;
    struct socket *so = NULL;
    struct ps5_io_iovec iov;
    struct ps5_io_uio uio;
    int error = ps5_io_held_socket(checks, td, uap, fd, &fp, &so);
    if (error != 0)
        return error;
    ps5_io_uio_init(&uio, &iov, bytes, length, 1, td);
    error = PS5_IO_FN(uap, PS5_IO_SEND,
        int (*)(struct socket *, struct sockaddr *, struct uio *, struct mbuf *,
                struct mbuf *, int, struct thread *))
        (so, NULL, (void *)&uio, NULL, NULL, ps5_iface_value(PS5_FW_PS5_CONST_SOSEND_KERNEL_FLAGS), td);
    if (error == 0)
        iface_check(checks, uio.resid == 0,
                     "kernel-space sosend consumed exact payload length");
    ps5_io_errno(checks, ps5_io_drop(td, uap, fp), 0, "release send file hold");
    return error;
}

static int ps5_io_receive(struct iface_checks *checks, void *td,
                          const uint64_t uap[6], int fd, struct ps5_io_uio *uio,
                          struct mbuf **mbufs)
{
    struct file *fp = NULL;
    struct socket *so = NULL;
    int flags = 0x80;
    int64_t before = uio->resid;
    int error = ps5_io_held_socket(checks, td, uap, fd, &fp, &so);
    if (error != 0)
        return error;
    error = PS5_IO_FN(uap, PS5_IO_RECEIVE,
        int (*)(struct socket *, struct sockaddr **, struct uio *, struct mbuf **,
                struct mbuf **, int *))
        (so, NULL, (void *)uio, mbufs, NULL, &flags);
    if (error == 0)
        iface_check(checks, uio->resid >= 0 && uio->resid <= before,
                     "kernel-space soreceive reports bounded transferred bytes");
    ps5_io_errno(checks, ps5_io_drop(td, uap, fp), 0, "release receive file hold");
    return error;
}

static int ps5_io_equal(const void *left, const void *right, uint64_t length)
{
    const uint8_t *a = left, *b = right;
    uint64_t n;
    for (n = 0; n < length; n++)
        if (a[n] != b[n])
            return 0;
    return 1;
}

static void ps5_io_lock(const uint64_t uap[6], struct socket *so, unsigned offset, int lock)
{
    PS5_IO_FN(uap, lock ? PS5_IO_LOCK : PS5_IO_UNLOCK,
        void (*)(volatile uintptr_t *, int, const char *, int))
        ((volatile uintptr_t *)((uint8_t *)so + offset), 0, NULL, 0);
}

static int ps5_io_wait_tick(struct iface_checks *checks, const uint64_t uap[6])
{
    /* No socket lock survives into this one-millisecond, user-origin sleep. */
    int error = PS5_IO_FN(uap, PS5_BINDING_KIMPORTS_PAUSE_SBT_TEXT_OFFSET,
        int (*)(const char *, int64_t, int64_t, int))
        ("ifaceio", PS5_IO_READY_TICK_SBT, 0, ps5_iface_value(PS5_FW_PS5_CONST_PAUSE_CATCH));
    return ps5_io_errno(checks, error, 35,
                       "bounded socket readiness pause must time out normally");
}

/* A finite owned loopback fixture. The syscall wrappers are adapted only at
 * their binding boundary; assertions are the native ia_network/ib_receive
 * assertions shared through iface_shared_cases.h. */
enum ps5_io_operation {
    PS5_IO_OP_SOCKET, PS5_IO_OP_BIND, PS5_IO_OP_CONNECT, PS5_IO_OP_NAME,
    PS5_IO_OP_SETOPT, PS5_IO_OP_GETOPT, PS5_IO_OP_SEND, PS5_IO_OP_RECEIVE,
    PS5_IO_OP_POLL, PS5_IO_OP_SHUTDOWN, PS5_IO_OP_ACCEPT,
    PS5_IO_OP_IOCTL, PS5_IO_OP_UIO, PS5_IO_OP_FILE_LAYOUT
};

static uint64_t ps5_io_network(unsigned operation, unsigned field, void *td,
                                const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct ps5_io_addr address, peer;
    struct ps5_io_iovec iov;
    struct ps5_io_uio uio;
    struct file *held = NULL, *accepted_file = NULL;
    struct socket *so = NULL;
    static const char payload[] = "iface native datagram";
    uint8_t got[sizeof(payload)] = {0};
    unsigned length, attempt;
    uint64_t size;
    int fd = -1, other = -1, accepted = -1, error, value, events;
    if (!iface_check(&checks, ps5_io_context(td, uap), "valid kernel IO context"))
        return ps5_io_result(checks);
    fd = ps5_io_socket(&checks, td, uap, operation == PS5_IO_OP_ACCEPT ? 1 : 2);
    if (fd < 0)
        goto out;
    if (operation == PS5_IO_OP_SOCKET) {
        uint64_t args[3] = {0, 0x20000002, 0};
        error = PS5_IO_FN(uap, PS5_IO_SOCKET,
            int (*)(struct thread *, struct socket_args *))(td, (void *)args);
        ps5_io_errno(&checks, error, 47, "socket rejects an invalid address family");
        if (error == 0)
            ps5_io_close(&checks, td, uap, (int)*(uint64_t *)((uint8_t *)td +
                PS5_BINDING_KABI_OFFSET_THREAD_TD_RETVAL_FIELD_OFFSET));
        goto out;
    }
    if (!ps5_io_bound(&checks, td, uap, fd, &address))
        goto out;
    if (operation == PS5_IO_OP_BIND) {
        error = PS5_IO_FN(uap, PS5_IO_BIND,
            int (*)(struct thread *, int, int, struct sockaddr *))
            (td, -100, -1, (void *)&address);
        ps5_io_errno(&checks, error, 9, "bindat rejects invalid descriptor");
        goto out;
    }
    if (operation == PS5_IO_OP_NAME) {
        struct sockaddr *name = NULL;
        length = sizeof(address);
        error = PS5_IO_FN(uap, PS5_IO_NAME,
            int (*)(struct thread *, int, struct sockaddr **, unsigned *))
            (td, -1, &name, &length);
        ps5_io_errno(&checks, error, 9, "getsockname rejects invalid descriptor");
        if (ps5_io_pointer((uintptr_t)name))
            PS5_IO_FN(uap, PS5_IO_FREE, void (*)(void *, struct malloc_type *))
                (name, (void *)(uintptr_t)(uap[3] + PS5_IO_SONAME));
        goto out;
    }
    if (operation == PS5_IO_OP_SETOPT || operation == PS5_IO_OP_GETOPT) {
        value = 1; size = sizeof(value);
        if (!ps5_io_errno(&checks,
            ps5_io_option(&checks, td, uap, fd, 1, 4, &value, &size), 0,
            "setsockopt SO_REUSEADDR"))
            goto out;
        value = 0; size = sizeof(value);
        if (ps5_io_errno(&checks,
            ps5_io_option(&checks, td, uap, fd, 0, 4, &value, &size), 0,
            "getsockopt reads changed native option"))
            iface_check(&checks, size == sizeof(value) && value != 0,
                         "socket option update is observable");
        ps5_io_errno(&checks,
            ps5_io_option(&checks, td, uap, -1, operation == PS5_IO_OP_SETOPT,
                          4, &value, &size), 9,
            "socket option rejects invalid descriptor");
        ps5_io_option_wrapper(&checks, td, uap, operation == PS5_IO_OP_GETOPT);
        goto out;
    }
    if (operation == PS5_IO_OP_ACCEPT) {
        uint64_t args[2] = {(uint64_t)fd, 1};
        error = PS5_IO_FN(uap, PS5_IO_LISTEN,
            int (*)(struct thread *, struct listen_args *))(td, (void *)args);
        if (!ps5_io_errno(&checks, error, 0, "listen on private nonblocking socket"))
            goto out;
        error = PS5_IO_FN(uap, PS5_IO_ACCEPT,
            int (*)(struct thread *, int, struct sockaddr **, unsigned *, int, struct file **))
            (td, fd, NULL, NULL, 1, &accepted_file);
        ps5_io_errno(&checks, error, 35, "empty nonblocking accept does not sleep");
        if (error == 0) {
            accepted = (int)*(uint64_t *)((uint8_t *)td +
                PS5_BINDING_KABI_OFFSET_THREAD_TD_RETVAL_FIELD_OFFSET);
            goto out;
        }
        other = ps5_io_socket(&checks, td, uap, 1);
        if (other < 0)
            goto out;
        { int linger[2] = {1, 0}; size = sizeof(linger);
          if (!ps5_io_errno(&checks, ps5_io_option(&checks, td, uap, other,
              1, 0x80, linger, &size), 0, "set abortive cleanup before TCP connect"))
              goto out; }
        error = PS5_IO_FN(uap, PS5_IO_CONNECT,
            int (*)(struct thread *, int, int, struct sockaddr *))
            (td, -100, other, (void *)&address);
        if (!iface_check(&checks, error == 0 || error == 36,
                         "nonblocking loopback TCP connect"))
            goto out;
        for (attempt = 0; attempt < PS5_IO_READY_ATTEMPTS; attempt++) {
            error = PS5_IO_FN(uap, PS5_IO_ACCEPT,
                int (*)(struct thread *, int, struct sockaddr **, unsigned *, int, struct file **))
                (td, fd, NULL, NULL, 1, &accepted_file);
            if (error != 35 || attempt + 1 == PS5_IO_READY_ATTEMPTS ||
                !ps5_io_wait_tick(&checks, uap))
                break;
        }
        if (ps5_io_errno(&checks, error, 0, "accept bounded loopback connection")) {
            accepted = (int)*(uint64_t *)((uint8_t *)td +
                PS5_BINDING_KABI_OFFSET_THREAD_TD_RETVAL_FIELD_OFFSET);
            if (iface_check(&checks, ps5_io_pointer((uintptr_t)accepted_file),
                            "accept returns caller-owned native file hold"))
                iface_check(&checks,
                    *(const uint16_t *)((const uint8_t *)accepted_file +
                        PS5_BINDING_HELPERS_FILE_F_TYPE_FIELD_OFFSET) ==
                            ps5_iface_value(PS5_FW_PS5_CONST_DTYPE_SOCKET),
                    "accepted file is a socket");
        }
        goto out;
    }
    other = ps5_io_socket(&checks, td, uap, 2);
    if (other < 0 || !ps5_io_bound(&checks, td, uap, other, &peer))
        goto out;
    error = PS5_IO_FN(uap, PS5_IO_CONNECT,
        int (*)(struct thread *, int, int, struct sockaddr *))
        (td, -100, fd, (void *)&peer);
    if (!ps5_io_errno(&checks, error, 0, "connect UDP socket to owned loopback peer"))
        goto out;
    if (operation == PS5_IO_OP_CONNECT) {
        error = PS5_IO_FN(uap, PS5_IO_CONNECT,
            int (*)(struct thread *, int, int, struct sockaddr *))
            (td, -100, -1, (void *)&peer);
        ps5_io_errno(&checks, error, 9, "connectat rejects invalid descriptor");
        goto out;
    }
    if (!ps5_io_errno(&checks,
        ps5_io_held_socket(&checks, td, uap, other, &held, &so), 0,
        "hold private receive socket"))
        goto out;
    if (operation == PS5_IO_OP_FILE_LAYOUT) {
        if (!iface_check(&checks, field <= 0x28, "file data offset stays inside live file"))
            goto out;
        iface_check(&checks, *(struct socket **)((uint8_t *)held + field) == so,
                     "typed file data identifies independently exercised socket");
    }
    ps5_io_uio_init(&uio, &iov, got, sizeof(got), 0, td);
    ps5_io_errno(&checks, ps5_io_receive(&checks, td, uap, other, &uio, NULL),
                  35, "empty nonblocking soreceive did not return EWOULDBLOCK");
    IFACE_SHARED_UIO_EMPTY(&checks, uio.resid, sizeof(got));
    if (!ps5_io_errno(&checks,
        ps5_io_send(&checks, td, uap, fd, (void *)payload, sizeof(payload)), 0,
        "send real UDP payload to private peer"))
        goto out;
    /* Poll only after observing readable data: no persistent selrecord.
     * All observations are bounded and protected by the actual receive lock. */
    value = 0;
    for (attempt = 0; attempt < PS5_IO_READY_ATTEMPTS; attempt++) {
        ps5_io_lock(uap, so, PS5_BINDING_HELPERS_SOCKET_SO_RCV_LOCK_FIELD_OFFSET, 1);
        value = *(const uint32_t *)((const uint8_t *)so +
            PS5_BINDING_HELPERS_SOCKET_SO_RCV_CC_FIELD_OFFSET);
        ps5_io_lock(uap, so, PS5_BINDING_HELPERS_SOCKET_SO_RCV_LOCK_FIELD_OFFSET, 0);
        if (value != 0 || attempt + 1 == PS5_IO_READY_ATTEMPTS ||
            !ps5_io_wait_tick(&checks, uap))
            break;
    }
    if (!iface_check(&checks, value >= (int)sizeof(payload),
                     "owned datagram is queued within bounded observation"))
        goto out;
    if (operation == PS5_IO_OP_POLL) {
        struct ucred *cred = *(struct ucred **)((uint8_t *)td +
            PS5_BINDING_KABI_OFFSET_THREAD_TD_UCRED_FIELD_OFFSET);
        if (!iface_check(&checks, ps5_io_pointer((uintptr_t)cred), "active socket credential"))
            goto out;
        events = PS5_IO_FN(uap, PS5_IO_POLL,
            int (*)(struct socket *, int, struct ucred *, struct thread *))
            (so, ps5_iface_value(PS5_FW_PS5_CONST_POLL_READ_EVENTS), cred, td);
        iface_check(&checks, (events & ps5_iface_value(PS5_FW_PS5_CONST_POLL_READ_EVENTS)) == ps5_iface_value(PS5_FW_PS5_CONST_POLL_READ_EVENTS),
                     "sopoll reports queued native datagram readable");
    }
    if (operation == PS5_IO_OP_IOCTL) {
        int observed = -1;
        error = PS5_IO_FN(uap, PS5_IO_IOCTL,
            int (*)(struct thread *, int, unsigned long, void *))
            (td, other, ps5_iface_value(PS5_FW_PS5_CONST_FIONREAD), &observed);
        if (ps5_io_errno(&checks, error, 0, "FIONREAD reads native receive queue"))
            iface_check(&checks, observed == value && observed >= (int)sizeof(payload),
                         "FIONREAD disagrees with native receive accounting");
        ps5_io_errno(&checks, PS5_IO_FN(uap, PS5_IO_IOCTL,
            int (*)(struct thread *, int, unsigned long, void *))
            (td, -1, ps5_iface_value(PS5_FW_PS5_CONST_FIONREAD), &observed), 9,
            "ioctl rejects invalid descriptor");
    }
    ps5_io_uio_init(&uio, &iov, got, sizeof(got), 0, td);
    error = ps5_io_receive(&checks, td, uap, other, &uio, NULL);
    if (!ps5_io_errno(&checks, error, 0, "soreceive receives owned datagram"))
        goto out;
    IFACE_SHARED_UIO_TRANSFER(&checks, uio.resid,
        ps5_io_equal(got, payload, sizeof(payload)));
    if (operation == PS5_IO_OP_UIO) {
        /* A real kernel receive has consumed this object. The observations
         * are independent of the survey: actual payload, td and iovec. */
        uint64_t observed, expected = 0;
        const unsigned slot = field & 0xffff, which = field >> 16;
        if (!iface_check(&checks, slot <= sizeof(uio) - 8,
                         "uio field offset stays inside consumed object"))
            goto out;
        observed = which == 1 || which == 4 || which == 5 ?
            *(const uint32_t *)((const uint8_t *)&uio + slot) :
            *(const uint64_t *)((const uint8_t *)&uio + slot);
        switch (which) {
        case 0: expected = (uintptr_t)&iov; break;
        case 1: expected = 1; break;
        case 2: expected = sizeof(payload); break;
        case 3: expected = 0; break;
        case 4: expected = 0; break;
        case 5: expected = 1; break;
        case 6: expected = (uintptr_t)td; break;
        }
        iface_check(&checks, observed == expected,
                     "consumed live uio field matches independently known operation");
    }
    ps5_io_uio_init(&uio, &iov, got, sizeof(got), 0, td);
    ps5_io_errno(&checks, ps5_io_receive(&checks, td, uap, other, &uio, NULL), 35,
                  "drained nonblocking receive returns EWOULDBLOCK");
    /* User-copy wrappers cannot receive our kernel buffers. Their proven
     * argument-validation path is tested separately; actual bytes above
     * travel via the target SYSSPACE sosend/soreceive implementations. */
    if (operation == PS5_IO_OP_SEND) {
        error = PS5_IO_FN(uap, PS5_BINDING_KIMPORTS_KERN_SENDIT_TEXT_OFFSET,
            int (*)(struct thread *, int, void *, int))
            (td, -1, NULL, 0x40000001);
        ps5_io_errno(&checks, error, 22,
                      "sendit syscall rejects unsupported flags before user copy");
    }
    if (operation == PS5_IO_OP_RECEIVE) {
        uint8_t invalid_message[48] = {0};
        *(uint32_t *)(invalid_message + 44) = 0x40000002u;
        error = PS5_IO_FN(uap, PS5_BINDING_KIMPORTS_KERN_RECVIT_TEXT_OFFSET,
            int (*)(struct thread *, int, void *))
            (td, -1, invalid_message);
        /* 10.60 kern_recvit validates the descriptor before the flags: fd -1 gives EBADF (observed), not EINVAL */
        if (!ps5_io_errno(&checks, error, 9,
                      "recvit syscall rejects an invalid descriptor before it looks at the flags"))
            iface_observe(td, (1ULL << 32) | (uint32_t)error);   /* errno recvit really returned */
    }
    IFACE_SHARED_UIO_EMPTY(&checks, uio.resid, sizeof(got));
    if (operation == PS5_IO_OP_SEND)
        ps5_io_errno(&checks, ps5_io_send(&checks, td, uap, -1,
            (void *)payload, sizeof(payload)), 9, "sendit rejects invalid descriptor");
    if (operation == PS5_IO_OP_RECEIVE) {
        error = ps5_io_receive(&checks, td, uap, -1, &uio, NULL);
        if (!ps5_io_errno(&checks, error, 9, "recvit rejects invalid descriptor"))
            iface_observe(td, (2ULL << 32) | (uint32_t)error);
    }
    if (operation == PS5_IO_OP_SHUTDOWN) {
        /* Native locked state assertions, translated using the actual target
         * writers 0x924410/0x924640 and lock callers 0x924610/0x9246f0. */
        uint64_t args[2] = {(uint64_t)fd, 2};
        struct file *sendfp = NULL;
        struct socket *sendso = NULL;
        error = PS5_IO_FN(uap, PS5_IO_SHUTDOWN,
            int (*)(struct thread *, struct shutdown_args *))(td, (void *)args);
        if (ps5_io_errno(&checks, error, 0, "shutdown connected native socket") &&
            ps5_io_errno(&checks, ps5_io_held_socket(&checks, td, uap, fd,
                &sendfp, &sendso), 0, "inspect shut-down socket")) {
            ps5_io_lock(uap, sendso,
                PS5_BINDING_HELPERS_SOCKET_SO_SND_LOCK_FIELD_OFFSET, 1);
            iface_check(&checks,
                (*(const uint8_t *)((const uint8_t *)sendso +
                    PS5_BINDING_HELPERS_SOCKET_SO_SND_STATE_FIELD_OFFSET) &
                    PS5_BINDING_HELPERS_SOCKET_SND_SHUTDOWN_MASK_VALUE) != 0,
                "shutdown disables native send buffer");
            ps5_io_lock(uap, sendso,
                PS5_BINDING_HELPERS_SOCKET_SO_SND_LOCK_FIELD_OFFSET, 0);
            ps5_io_lock(uap, sendso,
                PS5_BINDING_HELPERS_SOCKET_SO_RCV_LOCK_FIELD_OFFSET, 1);
            iface_check(&checks,
                (*(const uint8_t *)((const uint8_t *)sendso +
                    PS5_BINDING_HELPERS_SOCKET_SO_RCV_STATE_FIELD_OFFSET) &
                    PS5_BINDING_HELPERS_SOCKET_RCV_SHUTDOWN_MASK_VALUE) != 0,
                "shutdown disables native receive buffer");
            ps5_io_lock(uap, sendso,
                PS5_BINDING_HELPERS_SOCKET_SO_RCV_LOCK_FIELD_OFFSET, 0);
            ps5_io_errno(&checks, ps5_io_drop(td, uap, sendfp), 0,
                          "release shutdown file hold");
        }
        args[0] = (uint64_t)-1;
        ps5_io_errno(&checks, PS5_IO_FN(uap, PS5_IO_SHUTDOWN,
            int (*)(struct thread *, struct shutdown_args *))(td, (void *)args),
            9, "shutdown rejects invalid descriptor");
    }
out:
    if (ps5_io_pointer((uintptr_t)held))
        ps5_io_errno(&checks, ps5_io_drop(td, uap, held), 0, "release receive oracle hold");
    ps5_io_close(&checks, td, uap, other);
    ps5_io_close(&checks, td, uap, accepted);
    if (ps5_io_pointer((uintptr_t)accepted_file))
        ps5_io_errno(&checks, ps5_io_drop(td, uap, accepted_file), 0, "release accepted file hold");
    ps5_io_close(&checks, td, uap, fd);
    return ps5_io_result(checks);
}

struct ps5_io_upcall_state {
    struct ps5_iface_callback_completion completion;
    struct socket *expected;
    unsigned invalid;
};
_Static_assert(sizeof(struct ps5_io_upcall_state) <= 256,
               "callback owner allocation must stay within 256 bytes");

/* Kernel wake invokes this under the receive-sockbuf lock. No allocations,
 * locks, sleeps, or kernel calls are made from module text. Returning zero
 * retains registration until the owner clears it under that same lock. */
static int ps5_io_upcall(struct socket *so, void *opaque, int nowait)
{
    struct ps5_io_upcall_state *state = opaque;
    if (so != state->expected || nowait != 1)
        __atomic_fetch_add(&state->invalid, 1, __ATOMIC_RELAXED);
    ps5_iface_callback_mark(&state->completion);
    return 0;
}

static uint64_t ps5_io_upcall_case(void *td, const uint64_t uap[6],
                                   uint64_t clear_offset)
{
    struct iface_checks checks = {0, 0};
    struct ps5_io_addr address, peer;
    struct ps5_io_upcall_state *state = NULL;
    struct file *held = NULL;
    struct socket *so = NULL;
    static const char payload[] = "iface upcall";
    int fd = -1, sender = -1, error, registered = 0;
    int timed_out = 0;
    struct ps5_cfi_route route;
    /* The completion wait has a fixed 256 ms deadline. */
    uint8_t *flags;
    void **callback, **argument;
    if (!iface_check(&checks, ps5_io_context(td, uap),
                     "valid callback-phase socket context"))
        return ps5_io_result(checks);
    state = ps5_iface_callback_alloc(uap[3], uap[3], sizeof(*state));
    if (!iface_check(&checks, ps5_io_pointer((uintptr_t)state),
                     "allocate persistent socket callback state"))
        return ps5_io_result(checks);
    __builtin_memset(&route, 0, sizeof(route));
    if (!iface_check(&checks, ps5_cfi_route_install(&ps5_route_kernel_env, uap[1], PS5_ROUTE_SPEC_SOUPCALL,
                                                    (uint64_t)(uintptr_t)&ps5_io_upcall, &route) == 0,
                     "CFI route for the socket upcall thunk installs on stock bytes"))
        return ps5_io_result(checks);
    fd = ps5_io_socket(&checks, td, uap, 2);
    if (fd < 0 || !ps5_io_bound(&checks, td, uap, fd, &address))
        goto out;
    sender = ps5_io_socket(&checks, td, uap, 2);
    if (sender < 0 || !ps5_io_bound(&checks, td, uap, sender, &peer))
        goto out;
    error = PS5_IO_FN(uap, PS5_IO_CONNECT,
        int (*)(struct thread *, int, int, struct sockaddr *))
        (td, -100, sender, (void *)&address);
    if (!ps5_io_errno(&checks, error, 0, "connect private upcall sender"))
        goto out;
    if (!ps5_io_errno(&checks,
        ps5_io_held_socket(&checks, td, uap, fd, &held, &so), 0,
        "hold callback receiver"))
        goto out;
    state->expected = so;
    flags = (uint8_t *)so +
        PS5_BINDING_HELPERS_SOCKET_SO_RCV_UPCALL_STATE_FIELD_FIELD_OFFSET;
    callback = (void **)((uint8_t *)so +
        PS5_BINDING_HELPERS_SOCKET_SO_RCV_UPCALL_FUNCTION_FIELD_FIELD_OFFSET);
    argument = (void **)((uint8_t *)so +
        PS5_BINDING_HELPERS_SOCKET_SO_RCV_UPCALL_ARGUMENT_FIELD_FIELD_OFFSET);
    ps5_io_lock(uap, so, PS5_BINDING_HELPERS_SOCKET_SO_RCV_LOCK_FIELD_OFFSET, 1);
    if (iface_check(&checks,
        (*flags & PS5_BINDING_HELPERS_SOCKET_UPCALL_MASK_VALUE) == 0 &&
        *callback == NULL && *argument == NULL,
        "test-created socket has no prior upcall")) {
        *callback = (void *)(uintptr_t)route.thunk_va;   /* sowakeup range-checks the upcall (0x924528-0x924555): a CFI-valid thunk routed to ps5_io_upcall */
        *argument = state;
        *flags |= PS5_BINDING_HELPERS_SOCKET_UPCALL_MASK_VALUE;
        registered = 1;
    }
    ps5_io_lock(uap, so, PS5_BINDING_HELPERS_SOCKET_SO_RCV_LOCK_FIELD_OFFSET, 0);
    if (!registered)
        goto out;
    if (!ps5_io_errno(&checks, ps5_io_send(&checks, td, uap, sender,
        (void *)payload, sizeof(payload)), 0, "send private callback datagram"))
        goto out;
    timed_out = !ps5_iface_callback_wait(uap[1], &state->completion, 256);
out:
    if (registered) {
        /* This lock serializes the in-flight wake callback with unregistration.
         * A timeout retains persistent callback state even after clear+close. */
        ps5_io_lock(uap, so, PS5_BINDING_HELPERS_SOCKET_SO_RCV_LOCK_FIELD_OFFSET, 1);
        PS5_IO_FN(uap, clear_offset,
            void (*)(struct socket *, int))(so, 1);
        if (!iface_check(&checks, *callback == NULL && *argument == NULL &&
            (*flags & PS5_BINDING_HELPERS_SOCKET_UPCALL_MASK_VALUE) == 0,
            "soupcall_clear retires callback before state lifetime ends"))
            timed_out = 2;
        if (!timed_out)
            iface_check(&checks,
                ps5_iface_callback_count(&state->completion) == 1 &&
                __atomic_load_n(&state->invalid, __ATOMIC_RELAXED) == 0,
                "exactly one well-formed owned socket callback completed");
        ps5_io_lock(uap, so, PS5_BINDING_HELPERS_SOCKET_SO_RCV_LOCK_FIELD_OFFSET, 0);
    }
    if (ps5_io_pointer((uintptr_t)held))
        ps5_io_errno(&checks, ps5_io_drop(td, uap, held), 0,
                      "release registered socket hold");
    ps5_io_close(&checks, td, uap, sender);
    ps5_io_close(&checks, td, uap, fd);
    /* The callback was cleared under the socket lock: restore the stock int3 landing unless a timeout may leave a late entrant. */
    if (!timed_out && ps5_cfi_route_remove(&ps5_route_kernel_env, uap[1], &route))
        iface_check(&checks, 0, "stock int3 landing restored after the socket upcall");
    /* The callback owner is intentionally pinned even after successful clear:
     * a kernel entrant may have observed module handler text before teardown. */
    return timed_out ?
        IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, timed_out, 1) :
        ps5_io_result(checks);
}

static uint64_t ps5_iface_function_socket(unsigned index, void *td,
                                          const uint64_t uap[6])
{
    unsigned operation;
    switch (index) {
    case PS5_CASE_FUNCTION_SOCKET_KIMPORTS_KERN_SOCKET_INDEX:
    case PS5_CASE_FUNCTION_SOCKET_LOADER_KERN_SOCKET_INDEX: operation = PS5_IO_OP_SOCKET; break;
    case PS5_CASE_FUNCTION_SOCKET_KIMPORTS_KERN_BINDAT_INDEX:
    case PS5_CASE_FUNCTION_SOCKET_LOADER_KERN_BINDAT_INDEX: operation = PS5_IO_OP_BIND; break;
    case PS5_CASE_FUNCTION_SOCKET_KIMPORTS_KERN_CONNECTAT_INDEX:
    case PS5_CASE_FUNCTION_SOCKET_LOADER_KERN_CONNECTAT_INDEX: operation = PS5_IO_OP_CONNECT; break;
    case PS5_CASE_FUNCTION_SOCKET_KIMPORTS_KERN_GETSOCKNAME_INDEX:
    case PS5_CASE_FUNCTION_SOCKET_LOADER_KERN_GETSOCKNAME_INDEX: operation = PS5_IO_OP_NAME; break;
    case PS5_CASE_FUNCTION_SOCKET_KIMPORTS_KERN_SETSOCKOPT_INDEX:
    case PS5_CASE_FUNCTION_SOCKET_LOADER_KERN_SETSOCKOPT_INDEX: operation = PS5_IO_OP_SETOPT; break;
    case PS5_CASE_FUNCTION_SOCKET_KIMPORTS_KERN_GETSOCKOPT_INDEX:
    case PS5_CASE_FUNCTION_SOCKET_LOADER_KERN_GETSOCKOPT_INDEX: operation = PS5_IO_OP_GETOPT; break;
    case PS5_CASE_FUNCTION_SOCKET_KIMPORTS_KERN_SENDIT_INDEX:
    case PS5_CASE_FUNCTION_SOCKET_LOADER_KERN_SENDIT_INDEX: operation = PS5_IO_OP_SEND; break;
    case PS5_CASE_FUNCTION_SOCKET_KIMPORTS_KERN_RECVIT_INDEX:
    case PS5_CASE_FUNCTION_SOCKET_LOADER_KERN_RECVIT_INDEX: operation = PS5_IO_OP_RECEIVE; break;
    case PS5_CASE_FUNCTION_SOCKET_KIMPORTS_SOPOLL_INDEX:
    case PS5_CASE_FUNCTION_SOCKET_LOADER_SOPOLL_INDEX: operation = PS5_IO_OP_POLL; break;
    case PS5_CASE_FUNCTION_SOCKET_KIMPORTS_KERN_SHUTDOWN_INDEX:
    case PS5_CASE_FUNCTION_SOCKET_LOADER_KERN_SHUTDOWN_INDEX: operation = PS5_IO_OP_SHUTDOWN; break;
    case PS5_CASE_FUNCTION_SOCKET_KIMPORTS_KERN_ACCEPT_INDEX:
    case PS5_CASE_FUNCTION_SOCKET_LOADER_KERN_ACCEPT_INDEX: operation = PS5_IO_OP_ACCEPT; break;
    case PS5_CASE_FUNCTION_SOCKET_KIMPORTS_SORECEIVE_INDEX:
    case PS5_CASE_FUNCTION_SOCKET_LOADER_SORECEIVE_INDEX: operation = PS5_IO_OP_RECEIVE; break;
    case PS5_CASE_FUNCTION_SOCKET_KIMPORTS_SOUPCALL_CLEAR_INDEX:
        return ps5_io_upcall_case(td, uap,
            PS5_CASE_FUNCTION_SOCKET_KIMPORTS_SOUPCALL_CLEAR_TEXT_OFFSET);
    case PS5_CASE_FUNCTION_SOCKET_LOADER_SOUPCALL_CLEAR_INDEX:
        return ps5_io_upcall_case(td, uap,
            PS5_CASE_FUNCTION_SOCKET_LOADER_SOUPCALL_CLEAR_TEXT_OFFSET);
    default: return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
    return ps5_io_network(operation, 0, td, uap);
}
#endif
