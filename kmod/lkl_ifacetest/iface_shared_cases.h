#ifndef LKL_IFACETEST_SHARED_CASES_H
#define LKL_IFACETEST_SHARED_CASES_H

/* Both targets run these same fixture bodies. The binding supplies real kernel
 * function pointers or live scalar addresses; iface_check records each result. */
#define IFACE_SHARED_TIME_OBSERVATIONS(ctx, before, sample, after) do { \
    iface_check((ctx), (sample).tv_nsec >= 0 && (sample).tv_nsec < 1000000000L, \
        "native time returned invalid nanoseconds"); \
    iface_check((ctx), \
        ((before).tv_sec < (sample).tv_sec || \
         ((before).tv_sec == (sample).tv_sec && (before).tv_nsec <= (sample).tv_nsec)) && \
        ((sample).tv_sec < (after).tv_sec || \
         ((sample).tv_sec == (after).tv_sec && (sample).tv_nsec <= (after).tv_nsec)), \
        "imported time outside native before/after samples"); \
} while (0)

#define IFACE_SHARED_TIME(ctx, native_clock, imported_clock, time_type) do { \
    time_type before, sample, after; \
    (native_clock)(&before); \
    (imported_clock)(&sample); \
    (native_clock)(&after); \
    IFACE_SHARED_TIME_OBSERVATIONS((ctx), before, sample, after); \
} while (0)

#define IFACE_SHARED_ARC4RAND(ctx, draw) do { \
    uint8_t buf[2][80]; \
    unsigned k, differ = 0; \
    int guard_ok = 1; \
    if (iface_check((ctx), (draw) != NULL, "arc4rand import is unbound")) { \
        for (k = 0; k < sizeof(buf); k++) ((uint8_t *)buf)[k] = 0xa5; \
        (draw)(&buf[0][8], 64, 0); \
        (draw)(&buf[1][8], 64, 0); \
        for (k = 0; k < 8; k++) \
            guard_ok &= buf[0][k] == 0xa5 && buf[0][72 + k] == 0xa5 && \
                        buf[1][k] == 0xa5 && buf[1][72 + k] == 0xa5; \
        for (k = 0; k < 64; k++) differ += buf[0][8 + k] != buf[1][8 + k]; \
        iface_check((ctx), guard_ok, "arc4rand wrote outside the requested 64 bytes"); \
        iface_check((ctx), differ > 32, \
            "two arc4rand draws are (nearly) all different bytes"); \
    } \
} while (0)

#define IFACE_SHARED_SCALAR(ctx, address, alignment, predicate, align_error, value_error) do { \
    iface_check((ctx), (uintptr_t)(address) != 0 && \
        ((uintptr_t)(address) % (alignment)) == 0, (align_error)); \
    iface_check((ctx), (predicate), (value_error)); \
} while (0)

/* Only assertions are shared: the target adapter owns resources, call ordering
 * and cleanup, and must never treat a surveyed value as an observation. */
#define IFACE_SHARED_SELECTOR(ctx, value) \
    iface_check((ctx), (value) != 0 && ((value) & 3) == 3, \
        "user selector is not a ring-3 selector")
#define IFACE_SHARED_LDT(ctx, value) \
    iface_check((ctx), (value) > 0 && (value) <= 8192, \
        "native LDT tunable is outside the kernel's supported range")
#define IFACE_SHARED_CURTHREAD(ctx, observed, td) \
    iface_check((ctx), (observed) == (td), \
        "curthread does not identify the invoking thread")
#define IFACE_SHARED_COMPARE(ctx, cmp, a, b, n) \
    iface_check((ctx), (cmp)((a), (b), (n)) == 0, \
        "native memory comparison disagrees on equal bytes")
#define IFACE_SHARED_COMPARE_PAIR(ctx, first, second, a, b, n) \
    iface_check((ctx), (first)((a), (b), (n)) == 0 && \
        (second)((a), (b), (n)) == 0, \
        "native memory comparison disagrees on equal bytes")
#define IFACE_SHARED_CPU_ID(ctx, observed, expected) \
    iface_check((ctx), (observed) == (expected), \
        "pc_cpuid does not identify the executing CPU")

#define IFACE_SHARED_MUTEX_INIT(ctx, predicate) \
    iface_check((ctx), (predicate), "mtx_init did not initialize an unowned mutex")
#define IFACE_SHARED_MUTEX_OWNED(ctx, predicate) \
    iface_check((ctx), (predicate), "mtx_lock did not install current owner")
#define IFACE_SHARED_MUTEX_RELEASED(ctx, predicate) \
    iface_check((ctx), (predicate), "mtx_unlock did not release owner")
#define IFACE_SHARED_MUTEX_DESTROYED(ctx, predicate) \
    iface_check((ctx), (predicate), "mtx_destroy left initialized lock")
#define IFACE_SHARED_SX_INIT(ctx, predicate) \
    iface_check((ctx), (predicate), "sx_init did not initialize an unlocked sx")
#define IFACE_SHARED_SX_XOWNED(ctx, predicate) \
    iface_check((ctx), (predicate), "sx_xlock did not install current owner")
#define IFACE_SHARED_SX_XRELEASED(ctx, predicate) \
    iface_check((ctx), (predicate), "sx_xunlock did not release owner")
#define IFACE_SHARED_SX_SOWNED(ctx, predicate) \
    iface_check((ctx), (predicate), "sx_slock did not acquire one share")
#define IFACE_SHARED_SX_SRELEASED(ctx, predicate) \
    iface_check((ctx), (predicate), "sx_sunlock did not release share")
#define IFACE_SHARED_SX_DESTROYED(ctx, predicate) \
    iface_check((ctx), (predicate), "sx_destroy did not mark destroyed lock")
#define IFACE_SHARED_CRITICAL_ENTER(ctx, predicate) \
    iface_check((ctx), (predicate), "critical_enter increments invoking thread nesting")
#define IFACE_SHARED_CRITICAL_EXIT(ctx, predicate) \
    iface_check((ctx), (predicate), "critical_exit restores invoking thread nesting")

#define IFACE_SHARED_SOCKET_FILE(ctx, type, flags, socket_type, nonblock_flag) \
    iface_check((ctx), (type) == (socket_type) && ((flags) & (nonblock_flag)) != 0, \
        "kern_socket creates native nonblocking socket file")
#define IFACE_SHARED_BOUND_ADDR(ctx, addr, family, loopback) \
    iface_check((ctx), (addr)->sin_family == (family) && \
        (addr)->sin_addr.s_addr == (loopback) && (addr)->sin_port != 0, \
        "bound socket gets an ephemeral loopback port")
#define IFACE_SHARED_SOCKET_ERRNO(ctx, error, expected, message) \
    iface_check((ctx), (error) == (expected), (message))
#define IFACE_SHARED_UIO_TRANSFER(ctx, resid, equal) \
    iface_check((ctx), (resid) == 0 && (equal), \
        "soreceive did not transfer exact native datagram bytes")
#define IFACE_SHARED_UIO_EMPTY(ctx, resid, length) \
    iface_check((ctx), (resid) == (length), \
        "empty soreceive changed residual length")
#define IFACE_SHARED_FILE_HOLD(ctx, count, flags, read_write) \
    iface_check((ctx), (count) >= 2 && ((flags) & (read_write)) == (read_write), \
        "fget returns referenced readable writable native file")
#define IFACE_SHARED_FDROP(ctx, error) \
    iface_check((ctx), (error) == 0, "fdrop releases final native file hold")

#define IFACE_SHARED_POINTER(ctx, address, value) do { \
    iface_check((ctx), (uintptr_t)(address) != 0 && \
        ((uintptr_t)(address) % sizeof(void *)) == 0, "symbol address is invalid"); \
    iface_check((ctx), (value) != 0, "live symbol is null"); \
} while (0)
#define IFACE_SHARED_PROC0(ctx, address, pid, vector) do { \
    iface_check((ctx), (uintptr_t)(address) != 0 && \
        ((uintptr_t)(address) % sizeof(void *)) == 0, "proc0 address is invalid"); \
    iface_check((ctx), (pid) == 0, "proc0 does not have pid zero"); \
    iface_check((ctx), (vector) != 0, "proc0 has no syscall vector"); \
} while (0)
#define IFACE_SHARED_INITIALIZED(ctx, address, flags) do { \
    iface_check((ctx), (uintptr_t)(address) != 0 && \
        ((uintptr_t)(address) % sizeof(void *)) == 0, "lock address is invalid"); \
    iface_check((ctx), ((flags) & 0x10000) != 0, "native lock is not initialized"); \
} while (0)
#define IFACE_SHARED_MALLOC_TYPE(ctx, address, actual, magic) do { \
    iface_check((ctx), (uintptr_t)(address) != 0 && \
        ((uintptr_t)(address) % sizeof(void *)) == 0, "malloc-type address is invalid"); \
    iface_check((ctx), (actual) == (magic), "invalid native malloc-type metadata"); \
} while (0)
#define IFACE_SHARED_SYSCTL_NODE(ctx, address, kind, children) do { \
    iface_check((ctx), (uintptr_t)(address) != 0 && \
        ((uintptr_t)(address) % sizeof(void *)) == 0, "_kern sysctl node address is invalid"); \
    iface_check((ctx), ((kind) & 15) == 1, "_kern is not a live sysctl node"); \
    iface_check((ctx), (children) != 0, "_kern has no child list"); \
} while (0)
#define IFACE_SHARED_PRIV_CHECK(ctx, error) \
    iface_check((ctx), (error) == 0 || (error) == 1, \
        "priv_check returned an unexpected errno")

#define IFACE_SHARED_RIGHTS_INIT(ctx, predicate) \
    iface_check((ctx), (predicate), \
        "native cap_rights initialization escaped its extent or lost rights")
#define IFACE_SHARED_RIGHTS_MUTATE(ctx, predicate) \
    iface_check((ctx), (predicate), \
        "native cap_rights mutation lost READ, retained WRITE or hit a canary")
#define IFACE_SHARED_CRHOLD_IDENTITY(ctx, held, cred) \
    iface_check((ctx), (held) == (cred), "crhold preserves credential identity")
#define IFACE_SHARED_CRHOLD_REFS(ctx, refs) \
    iface_check((ctx), (refs) >= 2, "crhold adds a live credential reference")
#define IFACE_SHARED_CRFREE_REFS(ctx, refs) \
    iface_check((ctx), (refs) > 0, "crfree preserves caller credential owner")
#define IFACE_SHARED_CREDENTIAL_IDENTITY(ctx, observed, cred) \
    iface_check((ctx), (observed) == (cred), \
        "reference operations do not replace caller credential")

#define IFACE_SHARED_WAIT_RESULT(ctx, predicate) \
    iface_check((ctx), (predicate), \
        "bounded native sleep did not time out with EWOULDBLOCK")
#define IFACE_SHARED_PAUSE_RESULT(ctx, predicate) \
    iface_check((ctx), (predicate), \
        "bounded native pause returned an unexpected errno")
#define IFACE_SHARED_WAIT_ELAPSED(ctx, predicate) \
    iface_check((ctx), (predicate), \
        "pause_sbt returned before requested interval")
#define IFACE_SHARED_WAIT_BOUNDED(ctx, predicate) \
    iface_check((ctx), (predicate), "pause_sbt exceeded deadline")

#define IFACE_SHARED_ALLPROC_PID(ctx, pid) \
    iface_check((ctx), (pid) >= 0, "allproc begins with an invalid pid")

#define IFACE_SHARED_NULL_EOF(ctx, resid, returned, unchanged) \
    iface_check((ctx), (resid) == 1 && (returned) == 0 && (unchanged), \
        "preadv EOF consumes no buffer bytes")
#define IFACE_SHARED_PREAD_EOF(ctx, resid, returned, unchanged) \
    IFACE_SHARED_NULL_EOF((ctx), (resid), (returned), (unchanged))
#define IFACE_SHARED_PWRITE_TRANSFER(ctx, resid, returned) \
    iface_check((ctx), (resid) == 0 && (returned) == 1, \
        "pwritev accounts transferred byte")
#define IFACE_SHARED_FINSTALL_IDENTITY(ctx, again, fp) \
    iface_check((ctx), (again) == (fp), "finstall preserves file identity")
#define IFACE_SHARED_PEER_ENDPOINT(ctx, predicate) \
    iface_check((ctx), (predicate), "getpeername reports actual connected endpoint")
#define IFACE_SHARED_VFS_RIGHTS(ctx, valid, equal) \
    iface_check((ctx), (valid) && (equal), \
        "native 11 NDINIT did not initialize its empty rights value")
#define IFACE_SHARED_PRINTF_EMPTY(ctx, written) \
    iface_check((ctx), (written) == 0, \
        "zero-output printf returned a nonzero character count")
#define IFACE_SHARED_YIELD(ctx, predicate) \
    iface_check((ctx), (predicate), \
        "kern_yield resumes same thread with balanced critical nesting")

#define IFACE_SHARED_KVA_RESERVED(ctx, address) \
    iface_check((ctx), (address) != 0, "native KVA reservation failed")

#endif
