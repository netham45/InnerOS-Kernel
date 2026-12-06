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
