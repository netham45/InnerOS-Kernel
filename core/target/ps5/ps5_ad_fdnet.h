/*
 * ps5_ad_fdnet.h - adapters from the core's FreeBSD-11-shaped file-descriptor / socket imports to the Sony 10.60 entries (package fdnet).
 * Evidence for every constant: docs/ps5_ad/fdnet.md (instruction offsets of kernel_1060.bin, raw image offsets relative to the kernel TEXT base).
 *
 * Same contract as ps5_adapt.h: an adapter calls one or a few raw entries through `struct ps5_fdnet_raw` (bound to text base + raw offset by
 * ps5_ad_fdnet_bind(), to mocks by tests/ps5_ad_fdnet_host.c); a request the Sony shape cannot express is REFUSED: the adapter returns the import's own
 * failure value (errno PS5_FDNET_ENOSYS for the int imports), writes ONE lkl_printf ring line and calls nothing.
 *
 * Socket upcalls: the kernel's wake path calls the sockbuf's callback only when it is one of the 0xa5 CFI thunks of [text + 0x2b7670, +0xa5 * 8) (anything else is `ud2`,
 * ps5/iface/session2-soupcall-wedge.md).  The core's handlers are ordinary functions, so ps5_ki_soupcall_set stores the thunk of ONE route (PS5_ROUTE_UPCALL, installed by the stage, landing in
 * ps5_upcall_dispatch) as every callback and a record {fn, arg, so, which, generation} of a static table as its argument; ps5_upcall_dispatch calls rec->fn(so, rec->arg, waitflag).  Without
 * the route the setters refuse (nothing stored).  They never install a route themselves.  docs/ps5_ad/upcall.md.
 */
#ifndef PS5_AD_FDNET_H
#define PS5_AD_FDNET_H

#include "ps5_abi.h"

struct lkl_kimports;

/* Raw 10.60 entries (raw image offsets).  The proof of each is in docs/ps5_ad/fdnet.md. */
#define PS5_FDNET_RAW_FGET            0x749750ull   /* int (td, fd, struct file **out, int mode): out zeroed first, mode 0 = no access-mode check */
#define PS5_FDNET_RAW_FDROP           0x749240ull   /* int (fp, td) */
#define PS5_FDNET_RAW_OPENAT          0x8fc610ull   /* int (td, dirfd, path, pathseg, flags, mode, int seventh): called with seventh = 0, the shape the console fixture ran (ps5_io_open) */
#define PS5_FDNET_RAW_FSYNC           0x9009c0ull   /* int (td, fd, fullsync): fullsync is never read as a selector */
#define PS5_FDNET_RAW_SOCKET_BODY     0x5557f0ull   /* int (td, args *): args = {domain, type, protocol} at +0/+8/+0x10; fd -> td+0x408 */
#define PS5_FDNET_RAW_LISTEN_BODY     0x5566f0ull   /* int (td, args *): args = {fd, backlog} at +0/+8 */
#define PS5_FDNET_RAW_ACCEPT4         0x5567c0ull   /* int (td, fd, sockaddr **name, u32 *namelen, int flags, file **fpp); fd -> td+0x408 */
#define PS5_FDNET_RAW_GETSOCK         0x5556b0ull   /* int (td, fd, rights *, file **fpp, u32 *flagsp, filecaps *): the socket lookup of every syscall body above */
#define PS5_FDNET_RAW_SOSHUTDOWN      0x5324c0ull   /* int (so, how) */
#define PS5_FDNET_RAW_SOSEND          0x530ac0ull   /* int (so, to, uio *, top, control, flags, td) (td on the stack) */
#define PS5_FDNET_RAW_SOSETOPT        0x532790ull   /* int (so, sockopt *, td) */
#define PS5_FDNET_RAW_SOGETOPT        0x533780ull   /* int (so, sockopt *) */
#define PS5_FDNET_RAW_M_FREEM         0x4689c0ull   /* void (m) */
#define PS5_FDNET_RAW_SOUPCALL_CLEAR  0x534cc0ull   /* void (so, which): which 1 = so+0x88 receive, 2 = so+0x1d0 send; caller holds that sockbuf's lock */
#define PS5_FDNET_RAW_MTX_LOCK        0x4eec40ull   /* void (lock word, opts, file, line) */
#define PS5_FDNET_RAW_MTX_UNLOCK      0x4ef1d0ull   /* void (lock word, opts, file, line) */
#define PS5_FDNET_RAW_TDSIGNAL        0x5877a0ull   /* void (td, sig) */
#define PS5_FDNET_UPCALL_TABLE        0x2b7670ull   /* first of the 0xa5 eight-byte CFI thunks a socket upcall may point to (0x924528-0x924540) */
#define PS5_FDNET_UPCALL_THUNKS       0xa5u
#define PS5_FDNET_UPCALL_RECORDS      4096u         /* armed sockbufs at once (a power of two, 128 KiB bss): net SOCK_LIMIT 1024 x 2 + bridge CONN_MAX 64 x 2 + RELAY_MAX 32 = 2208 worst case; a full table refuses the arm, stores nothing */

struct ps5_fdnet_raw {
    int (*fget)(void *td, int fd, void **out, int mode);
    int (*fdrop)(void *fp, void *td);
    int (*openat)(void *td, int dirfd, const char *path, int pathseg, int flags, int mode, int seventh);
    int (*fsync)(void *td, int fd, int fullsync);
    int (*socket_body)(void *td, const ps5_u64 *args);
    int (*listen_body)(void *td, const ps5_u64 *args);
    int (*accept4)(void *td, int fd, void **name, ps5_u32 *namelen, int flags, void **fpp);
    int (*getsock)(void *td, int fd, const ps5_u64 *rights, void **fpp, ps5_u32 *flagsp, void *filecaps);
    int (*soshutdown)(void *so, int how);
    int (*sosend)(void *so, void *to, void *uio, void *top, void *control, int flags, void *td);
    int (*sosetopt)(void *so, void *sopt, void *td);
    int (*sogetopt)(void *so, void *sopt);
    void (*m_freem)(void *m);
    void (*soupcall_clear)(void *so, int which);
    void (*mtx_lock)(void *word, int opts, const char *file, int line);
    void (*mtx_unlock)(void *word, int opts, const char *file, int line);
    void (*tdsignal)(void *td, int sig);
    ps5_u64 upcall_lo;                  /* address of the first CFI thunk of the upcall table */
    ps5_u32 upcall_n;                   /* number of thunks */
    ps5_u32 uio_sysspace;               /* UIO_SYSSPACE (1) */
};

/* Fills the raw table from text + raw offsets and installs it. */
void ps5_ad_fdnet_bind(const struct ps5_bases *b);
/* Tests bind mocks here. */
void ps5_ad_fdnet_bind_raw(const struct ps5_fdnet_raw *raw);
/* The table currently bound (tests check ps5_ad_fdnet_bind() against text + raw offsets). */
void ps5_ad_fdnet_raw_get(struct ps5_fdnet_raw *out);
/* Stores the adapters into the kimports table (fget, kern_openat, kern_fsync, kern_socket, kern_listen, kern_accept, kern_sendit, kern_recvit,
 * kern_setsockopt, kern_getsockopt, kern_shutdown, soupcall_set, soupcall_clear, solisten_upcall_set). */
void ps5_ad_fdnet_install(struct lkl_kimports *imp);

/* 1 when `func` is a CFI thunk of the socket-upcall table (0x924528-0x924540: ((func - table) ror 3) <= 0xa4); the setters apply it to the ROUTED thunk before they store it. */
int ps5_ad_fdnet_upcall_ok(ps5_u64 func);
/* Called by the kernel (through the routed thunk: sowakeup, sockbuf mutex held, rsi = the record the setter stored) as `int upcall(struct socket *so, void *arg, int waitflag)`; runs the armed
 * handler of that record.  A record that is not armed for `so`, or changed while it was read, is counted in stats.upcall_stale, never called, and answers 0 (SU_OK). */
int ps5_upcall_dispatch(void *so, void *rec, int waitflag);
#ifdef PS5_HOST_TEST
extern void (*ps5_upcall_test_hook)(void);      /* host test only: called inside ps5_upcall_dispatch between reading the record and re-checking its generation */
#endif

/* kimports-shaped adapters (lkl_kimports.h signatures; lki_ptr = void *). */
int ps5_ki_fget(void *td, int fd, const void *cap_rights, void **fpp);
int ps5_ki_kern_openat(void *td, int fd, const char *path, int pathseg, int flags, int mode);
int ps5_ki_kern_fsync(void *td, int fd, _Bool fullsync);
int ps5_ki_kern_socket(void *td, int domain, int type, int protocol);
int ps5_ki_kern_listen(void *td, int s, int backlog);
int ps5_ki_kern_accept(void *td, int s, void **name, unsigned int *namelen, void **fp);
int ps5_ki_kern_sendit(void *td, int s, void *msghdr, int flags, void *control, int segflg);
int ps5_ki_kern_recvit(void *td, int s, void *msghdr, int fromseg, void **controlp);
int ps5_ki_kern_setsockopt(void *td, int s, int level, int name, const void *val, int valseg, unsigned int valsize);
int ps5_ki_kern_getsockopt(void *td, int s, int level, int name, void *val, int valseg, unsigned int *valsize);
int ps5_ki_kern_shutdown(void *td, int s, int how);
void ps5_ki_soupcall_set(void *so, int which, int (*func)(void *so, void *arg, int waitflag), void *arg);
void ps5_ki_soupcall_clear(void *so, int which);
void ps5_ki_solisten_upcall_set(void *so, int (*func)(void *so, void *arg, int waitflag), void *arg);

#define PS5_FDNET_ENOSYS 78

/* Counters (diagnostics; read by the host test). */
struct ps5_fdnet_stats {
    ps5_u32 refused;            /* requests refused (one ring line each) */
    ps5_u32 upcall_refused;     /* of those: invalid selector or handler, upcall route not installed, record table full */
    ps5_u32 sigpipe;            /* SIGPIPEs queued by kern_sendit */
    ps5_u32 upcall_live;        /* records armed now (set minus clear); the route must not be removed while this is non-zero */
    ps5_u32 upcall_calls;       /* handlers called by ps5_upcall_dispatch */
    ps5_u32 upcall_stale;       /* dispatches refused: record not armed for that socket, or changed while it was read */
    ps5_u32 upcall_full;        /* soupcall_set refusals because every record was armed */
    ps5_u32 upcall_stale_released;  /* records released because the sockbuf no longer named them when the layer cleared (the kernel destroyed the socket first) */
};
void ps5_ad_fdnet_stats(struct ps5_fdnet_stats *out);
void ps5_ad_fdnet_dump_armed(unsigned max);    /* ring lines for the armed records (FINI refusal diagnostic) */

#endif
