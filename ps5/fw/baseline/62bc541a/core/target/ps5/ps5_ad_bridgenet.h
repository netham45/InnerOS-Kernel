/*
 * ps5_ad_bridgenet.h - adapters from the core's relay / bridge imports (lkl_kimports.h v4/v5: kern_socketpair, kern_writev, kern_readv, m_get2) to the Sony
 * 10.60 entries (package bridgenet).  Evidence for every constant: docs/ps5_ad/bridgenet.md (instruction offsets of kernel_1060.bin, raw image offsets relative
 * to the kernel TEXT base).
 *
 * Same contract as ps5_ad_fdnet.h: an adapter calls raw entries through `struct ps5_bridgenet_raw` (bound to text base + raw offset by ps5_ad_bridgenet_bind(),
 * to mocks by tests/ps5_ad_bridgenet_host.c); a request the Sony shape cannot express is REFUSED: the adapter returns the import's own failure value (errno
 * PS5_BRIDGENET_ENOSYS for the int imports), writes ONE lkl_printf ring line and calls nothing.
 *
 * None of the four Sony entries exists under the FreeBSD name: kern_readv / kern_writev are the inlined tails of the syscall bodies sys_readv (0x513920) and
 * sys_writev (0x513f40), kern_socketpair is the inlined middle of sys_socketpair (0x557650: its tail copies the two descriptors OUT to a user pointer, which a
 * kernel array cannot be).  The adapters rebuild those tails from the very entries the Sony bodies call, in the same order.  m_get2 exists, identical (0x4683d0).
 */
#ifndef PS5_AD_BRIDGENET_H
#define PS5_AD_BRIDGENET_H

#include "ps5_abi.h"

struct lkl_kimports;

/* Raw 10.60 entries (raw image offsets).  The proof of each is in docs/ps5_ad/bridgenet.md. */
#define PS5_BRIDGENET_RAW_FGET        0x749750ull   /* int (td, fd, struct file **out, int mode): mode 1 = FREAD test, 2 = FWRITE test (the fget_read / fget_write wrappers 0x7498b0 / 0x7498d0 tail-jump here) */
#define PS5_BRIDGENET_RAW_FDROP_LAST  0x746b00ull   /* int (fp, td): the destructor the inlined `lock xadd [fp+0x28],-1 == 1` drop of every syscall body calls (_fdrop) */
#define PS5_BRIDGENET_RAW_DOFILEREAD  0x513a10ull   /* int (td, fd, fp, uio, off_t offset, int flags): the read dispatcher sys_readv / kern_preadv call; result count -> td+0x408 */
#define PS5_BRIDGENET_RAW_DOFILEWRITE 0x514030ull   /* int (td, fd, fp, uio, off_t offset, int flags): the write dispatcher; SIGPIPE for non-socket files */
#define PS5_BRIDGENET_RAW_SOCREATE    0x52e500ull   /* int (domain, struct socket **out, type, protocol, cred, td) */
#define PS5_BRIDGENET_RAW_SOCLOSE     0x52f6f0ull   /* int (so) */
#define PS5_BRIDGENET_RAW_SOCONNECT2  0x52ffa0ull   /* int (so1, so2) */
#define PS5_BRIDGENET_RAW_FALLOC      0x7482b0ull   /* int (td, struct file **fpp, int *fdp, int flags, int tag, void *fcaps) */
#define PS5_BRIDGENET_RAW_FDCLOSE     0x749440ull   /* int (td, fp, fd): removes the descriptor and drops the table's reference, not the caller's */
#define PS5_BRIDGENET_RAW_FINIT       0x749730ull   /* void (fp, flags, type, data, ops) */
#define PS5_BRIDGENET_RAW_UNP_PEERCRED 0x98e3b0ull  /* void (td, client_unp, server_unp, listen_unp) */
#define PS5_BRIDGENET_RAW_KERN_IOCTL  0x514690ull   /* int (td, fd, com, kernel data): the survey's one_to_one kern_ioctl */
#define PS5_BRIDGENET_RAW_KERN_CLOSE  0x7476a0ull   /* int (td, fd): the survey's one_to_one kern_close */
#define PS5_BRIDGENET_RAW_M_GET2      0x4683d0ull   /* struct mbuf *(int size, int how, short type, int flags) */
#define PS5_BRIDGENET_SOCKETOPS       0x1a96688ull  /* the socket fileops table finit receives (data space, text-relative like every survey offset) */

struct ps5_bridgenet_raw {
    int (*fget)(void *td, int fd, void **out, int mode);
    int (*fdrop_last)(void *fp, void *td);
    int (*dofileread)(void *td, int fd, void *fp, void *uio, long long offset, int flags);
    int (*dofilewrite)(void *td, int fd, void *fp, void *uio, long long offset, int flags);
    int (*socreate)(int domain, void **out, int type, int protocol, void *cred, void *td);
    int (*soclose)(void *so);
    int (*soconnect2)(void *so1, void *so2);
    int (*falloc)(void *td, void **fpp, int *fdp, int flags, int tag, void *fcaps);
    int (*fdclose)(void *td, void *fp, int fd);
    void (*finit)(void *fp, int flags, int type, void *data, void *ops);
    void (*unp_peercred)(void *td, void *client_unp, void *server_unp, void *listen_unp);
    int (*kern_ioctl)(void *td, int fd, unsigned long com, void *data);
    int (*kern_close)(void *td, int fd);
    void *(*m_get2)(int size, int how, short type, int flags);
    ps5_u64 socketops;                  /* address of the socket fileops table */
};

/* Fills the raw table from text + raw offsets and installs it. */
void ps5_ad_bridgenet_bind(const struct ps5_bases *b);
/* Tests bind mocks here. */
void ps5_ad_bridgenet_bind_raw(const struct ps5_bridgenet_raw *raw);
/* The table currently bound (tests check ps5_ad_bridgenet_bind() against text + raw offsets). */
void ps5_ad_bridgenet_raw_get(struct ps5_bridgenet_raw *out);
/* Stores the adapters into the kimports table (kern_socketpair, kern_writev, kern_readv, m_get2: all four are OPTIONAL imports). */
void ps5_ad_bridgenet_install(struct lkl_kimports *imp);

/* kimports-shaped adapters (lkl_kimports.h signatures; lki_ptr = void *, the uio is `struct uio *`). */
int ps5_ki_kern_socketpair(void *td, int domain, int type, int protocol, int *rsv);
int ps5_ki_kern_writev(void *td, int fd, void *uio);
int ps5_ki_kern_readv(void *td, int fd, void *uio);
void *ps5_ki_m_get2(int size, int how, short type, int flags);

#define PS5_BRIDGENET_ENOSYS 78

/* Counters (diagnostics; read by the host test). */
struct ps5_bridgenet_stats {
    ps5_u32 refused;                    /* requests answered with PS5_BRIDGENET_ENOSYS / NULL and a ring line */
    ps5_u32 socketpairs;                /* successful pairs */
};
void ps5_ad_bridgenet_stats(struct ps5_bridgenet_stats *out);

#endif
