/*
 * core_bridge_host.c - user-space unit test of core/bridge (the FreeBSD-side socket bridge service) on the real core/host layer, with the
 * FreeBSD socket imports mapped onto REAL AF_UNIX sockets of the test process (so ordering, backpressure, EOF, SCM_RIGHTS and connect
 * failures are the kernel's own, not a model).  The test thread plays the Linux relay (it calls lkl_bridge_call like the guest threads do) and
 * the FreeBSD-side server.
 *
 * Covers: op table registration, ENODEV before the first endpoint, ADD/REMOVE validation, the endpoint table (EP_GET/EP_VERSION, config irq),
 * connect-per-OPEN with server absent / stale / restarted, byte exchange, backpressure (-EAGAIN) and the data irq chain, EOF, descriptors from the
 * server (the connection is aborted and every descriptor closed), pipe relays (RELAY_*: both shapes, both directions, limits, teardown with the parent
 * connection, refused shapes, missing imports), connection caps, endpoint removal with live connections, churn, concurrent users,
 * teardown with live native objects and under DEAD, resource accounting (descriptors, upcalls, M_LKL).
 * Build/run: python3 tests/core_bridge_host.py
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/sockios.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "lkl_host.h"
#include "net_xlate.h"
#include "lkl_bridge.h"
#include "window.h"
#include "fd_acct.h"

static int g_checks, g_fail;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fail++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static long long now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}
static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }
static int wait_for(int (*pred)(void), int timeout_ms)
{
    int i;

    for (i = 0; i < timeout_ms; i++) {
        if (pred())
            return 1;
        usleep(1000);
    }
    return pred();
}

#include "core_host_mock.h"

/* ---- FreeBSD socket imports over real AF_UNIX sockets ------------------------------------------- */

#define MAXFD 4096
struct fsock {
    int fd;
    int (*up[2])(void *, void *, int);
    int armed, last_in, last_out, last_outq;
    int filerefs;                                          /* mfile objects over it (m_fget) */
    int nosigpipe;                                         /* SO_NOSIGPIPE set (m_setsockopt) */
};
struct mfile { void *data; int refs; char dir[256]; int dupfd; };       /* f_data at offset 0 */
struct muio { void *iov; int iovcnt; long long offset; long resid; int segflg; int rw; void *td; };
struct mmbuf { struct mmbuf *next; void *nextpkt; unsigned char *data; int len; unsigned char buf[256]; };

static pthread_mutex_t fmu = PTHREAD_MUTEX_INITIALIZER;
static struct fsock *socks_by_fd[MAXFD];
static char kdirs[64][256];                                   /* "kproc table" directory descriptors: index + 1000 */
static long upcalls_set, mbufs_live, files_live, dirs_live;

/* The FreeBSD signal model of the relay imports: a write to a dead reader fails EPIPE AND queues SIGPIPE on the CALLING thread (td_siglist bit 12; a socket does so too unless it has
 * SO_NOSIGPIPE), and a thread with a queued signal gets EINTR from its next sleeping kern_* call at once (the PCATCH sleep returning ERESTART).  So the core has to set SO_NOSIGPIPE on its
 * sockets and drop the signal after every EPIPE of a pipe. */
#define MOCK_SIGPIPE_BIT (1u << 12)
static long mock_sigpipe_raised, mock_eintr_seen, mock_nosigpipe_set;
static int mock_nosigpipe_fail;                                /* errno SO_NOSIGPIPE fails with (FreeBSD numbering), 0 = work */
static struct mock_td *mock_sig_td;                            /* the td that last had SIGPIPE queued (the bridge thread's) */
static int poller_stop;
static pthread_t poller;

static struct mock_td *td_of(void *td) { return td; }

static int fb_errno(int e)
{
    switch (e) {
    case ECONNREFUSED: return 61;
    case ECONNRESET: return 54;
    case EAGAIN: return 35;
    case ENOTCONN: return 57;
    default: return e;
    }
}

static int mock_sig_interrupts(void *td)                       /* 1: the pending signal interrupts a sleeping call */
{
    if (!(__atomic_load_n(&td_of(td)->sigpend[0], __ATOMIC_ACQUIRE) & MOCK_SIGPIPE_BIT))
        return 0;
    __atomic_add_fetch(&mock_eintr_seen, 1, __ATOMIC_RELAXED);
    return 1;
}
static void mock_sigpipe(void *td, int fd)
{
    int quiet;

    pthread_mutex_lock(&fmu);
    quiet = socks_by_fd[fd] != NULL && socks_by_fd[fd]->nosigpipe;
    pthread_mutex_unlock(&fmu);
    if (quiet)
        return;
    __atomic_fetch_or(&td_of(td)->sigpend[0], MOCK_SIGPIPE_BIT, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&mock_sigpipe_raised, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&mock_sig_td, td_of(td), __ATOMIC_RELEASE);
}
static unsigned mock_sig_pending(void)                         /* the bridge thread's pending word 0 (call only while that thread lives) */
{
    struct mock_td *t = __atomic_load_n(&mock_sig_td, __ATOMIC_ACQUIRE);

    return t != NULL ? __atomic_load_n(&t->sigpend[0], __ATOMIC_ACQUIRE) : 0;
}

static int m_socket(void *td, int dom, int type, int proto)
{
    int fd;
    struct fsock *s;

    (void)proto;
    if (dom != 1 || (type & 0xff) != 1 || !(type & 0x20000000))
        abort();                                           /* AF_UNIX, SOCK_STREAM, nonblocking */
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return fb_errno(errno);
    s = calloc(1, sizeof(*s));
    s->fd = fd;
    pthread_mutex_lock(&fmu);
    socks_by_fd[fd] = s;
    pthread_mutex_unlock(&fmu);
    td_of(td)->retval[0] = fd;
    return 0;
}

static int m_close(void *td, int fd)
{
    (void)td;
    if (fd >= 1000 && fd < 1064) {
        pthread_mutex_lock(&fmu);
        kdirs[fd - 1000][0] = 0;
        dirs_live--;
        pthread_mutex_unlock(&fmu);
        return 0;
    }
    pthread_mutex_lock(&fmu);
    if (socks_by_fd[fd] != NULL) {
        struct fsock *s = socks_by_fd[fd];

        s->fd = -1;
        socks_by_fd[fd] = NULL;
        if (s->filerefs == 0)
            free(s);                                       /* no file reference holds it; otherwise the last fdrop frees it */
    }
    pthread_mutex_unlock(&fmu);
    return close(fd) == 0 ? 0 : fb_errno(errno);
}

static int mock_slow_ms;                 /* test_async_call: the bridge thread's connect / send / receive sleep this long, as for host memory */
static void mock_slow(void) { int ms = __atomic_load_n(&mock_slow_ms, __ATOMIC_ACQUIRE); if (ms) sleep_ms(ms); }
static int m_connectat(void *td, int dirfd, int fd, void *sav)
{
    const unsigned char *sa = sav;
    struct sockaddr_un un = { .sun_family = AF_UNIX };
    char name[104];
    int len = sa[0] - 2;

    mock_slow();
    (void)td;
    if (sa[1] != 1 || dirfd < 1000 || dirfd >= 1064 || kdirs[dirfd - 1000][0] == 0 || len < 2 || len > 104)
        return 22;
    memcpy(name, sa + 2, (size_t)len);
    name[len] = 0;
    snprintf(un.sun_path, sizeof(un.sun_path), "%s/%s", kdirs[dirfd - 1000], name);
    return connect(fd, (struct sockaddr *)&un, sizeof(un)) == 0 ? 0 : fb_errno(errno);
}

static void m_m_freem(void *mv);
struct fmsg { void *name; unsigned namelen, p0; struct { void *b; unsigned long l; } *iov; int iovlen, p1; void *ctl; unsigned ctll; int flags; };
static int m_sendit(void *td, int fd, void *mhv, int flags, void *ctl, int seg)
{
    struct fmsg *m = mhv;
    struct iovec iov = { m->iov->b, m->iov->l };
    struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1 };
    ssize_t n;

    char cbuf[256];

    mock_slow();

    if (seg != 1 || !(flags & 0x80) || !(flags & 0x20000))
        abort();                                           /* UIO_SYSSPACE, MSG_DONTWAIT|MSG_NOSIGNAL */
    if (mock_sig_interrupts(td)) {
        if (ctl != NULL)
            m_m_freem(ctl);                                /* kern_sendit consumes the control mbuf whatever happens */
        return 4;                                          /* EINTR */
    }
    if (ctl != NULL) {                                     /* a FreeBSD control mbuf: u32 len, int level, int type, ints at 16 */
        struct mmbuf *mb = ctl;
        unsigned clen;
        int level, type;
        struct cmsghdr *cm;

        memcpy(&clen, mb->data, 4);
        memcpy(&level, mb->data + 4, 4);
        memcpy(&type, mb->data + 8, 4);
        if (level != 0xffff || type != 1 || clen < 16 || mb->len < (int)clen)
            abort();
        memset(cbuf, 0, sizeof(cbuf));
        mh.msg_control = cbuf;
        mh.msg_controllen = CMSG_SPACE(clen - 16);
        cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(clen - 16);
        memcpy(CMSG_DATA(cm), mb->data + 16, clen - 16);
        m_m_freem(ctl);
    }
    n = sendmsg(fd, &mh, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n < 0)
        return fb_errno(errno);
    td_of(td)->retval[0] = n;
    return 0;
}

static int m_soreceive(void *sov, void **psa, void *uiov, void **mp0, void **ctl, int *flagsp)
{
    struct fsock *s = sov;
    struct muio *u = uiov;
    struct { void *b; unsigned long l; } *iov = u->iov;
    struct iovec v = { iov->b, (size_t)u->resid };
    char cbuf[256];
    struct msghdr mh = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
    ssize_t n;

    mock_slow();

    if (psa != NULL || mp0 != NULL || !(*flagsp & 0x80))
        abort();
    n = recvmsg(s->fd, &mh, MSG_DONTWAIT);
    if (n < 0)
        return fb_errno(errno);
    u->resid -= n;
    if (ctl != NULL && mh.msg_controllen > 0) {
        struct cmsghdr *cm;
        struct mmbuf *head = NULL, **tail = &head;

        for (cm = CMSG_FIRSTHDR(&mh); cm != NULL; cm = CMSG_NXTHDR(&mh, cm)) {
            /* FreeBSD layout: u32 len, int level, int type, data at 16 */
            struct mmbuf *m = calloc(1, sizeof(*m));
            unsigned dlen = (unsigned)(cm->cmsg_len - sizeof(*cm));
            unsigned clen = 16 + dlen;

            m->data = m->buf;
            memcpy(m->buf, &clen, 4);
            { int lv = cm->cmsg_level == SOL_SOCKET ? 0xffff : cm->cmsg_level; memcpy(m->buf + 4, &lv, 4); }
            memcpy(m->buf + 8, &cm->cmsg_type, 4);
            memcpy(m->buf + 16, CMSG_DATA(cm), dlen);
            m->len = (int)clen;
            *tail = m;
            tail = &m->next;
            __atomic_add_fetch(&mbufs_live, 1, __ATOMIC_RELAXED);
        }
        *ctl = head;
    }
    return 0;
}


/* kern_preadv: a positional read of a received descriptor (real host descriptors here); a pipe or a socket fails with ESPIPE (29), /dev/null returns end-of-file */
static int m_preadv(void *td, int fd, void *uiov, long long off)
{
    struct muio *u = uiov;
    struct { void *b; unsigned long l; } *iov = u->iov;
    ssize_t n;

    (void)td;
    n = pread(fd, iov->b, (size_t)u->resid, (off_t)off);
    if (n < 0)
        return errno == ESPIPE ? 29 : fb_errno(errno);
    u->resid -= n;
    return 0;
}

/* The relay imports (lkl_kimports.h v5), over real host descriptors.  kern_socketpair: AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol 0, both ends in the
 * table like m_socket's.  kern_writev / kern_pwritev: write(2) / pwrite(2) of the uio (a pipe read end fails EBADF, a pipe or socket ESPIPE on the positional one, EPIPE and
 * EAGAIN are the kernel's own); the relay probes with ZERO bytes, which are accepted as a write of nothing.  m_getsockopt answers ENOTSOCK (38) for what is not a socket,
 * m_ioctl is FIONBIO only. */
static int mock_sp_fail;                                    /* errno kern_socketpair fails with (FreeBSD numbering), 0 = work */
static int m_socketpair(void *td, int dom, int type, int proto, int *rsv)
{
    int sv[2], i, fail = __atomic_load_n(&mock_sp_fail, __ATOMIC_ACQUIRE);

    (void)td;
    if (dom != 1 || type != (1 | 0x20000000 | 0x10000000) || proto != 0 || rsv == NULL)
        abort();
    if (mock_sig_interrupts(td))
        return 4;                                          /* EINTR */
    if (fail != 0)
        return fail;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) != 0)
        return fb_errno(errno);
    pthread_mutex_lock(&fmu);
    for (i = 0; i < 2; i++) {
        struct fsock *s = calloc(1, sizeof(*s));

        s->fd = sv[i];
        socks_by_fd[sv[i]] = s;
        rsv[i] = sv[i];
    }
    pthread_mutex_unlock(&fmu);
    return 0;
}

static int m_writev(void *td, int fd, void *uiov)
{
    struct muio *u = uiov;
    struct { void *b; unsigned long l; } *iov = u->iov;
    ssize_t n;

    if (u->rw != 1 || u->segflg != 1 || u->iovcnt != 1)
        abort();                                           /* UIO_WRITE, UIO_SYSSPACE */
    if (mock_sig_interrupts(td))
        return 4;                                          /* EINTR */
    if (u->resid == 0) {                                   /* FreeBSD's pipe_write checks the dead reader first: a zero-byte write to such a pipe fails EPIPE too (Linux returns 0) */
        struct pollfd p = { fd, POLLOUT, 0 };

        if (poll(&p, 1, 0) == 1 && (p.revents & POLLERR)) {
            n = -1;
            errno = EPIPE;
        } else {
            n = write(fd, iov->b, 0);
        }
    } else {
        n = write(fd, iov->b, (size_t)u->resid);
    }
    if (n < 0) {
        int e = errno;

        if (e == EPIPE)
            mock_sigpipe(td, fd);
        return fb_errno(e);
    }
    u->resid -= n;
    return 0;
}

static int m_pwritev(void *td, int fd, void *uiov, long long off)
{
    struct muio *u = uiov;
    struct { void *b; unsigned long l; } *iov = u->iov;
    ssize_t n;

    (void)td;
    if (u->rw != 1 || u->segflg != 1 || u->iovcnt != 1)
        abort();
    n = pwrite(fd, iov->b, (size_t)u->resid, (off_t)off);
    if (n < 0)
        return fb_errno(errno);
    u->resid -= n;
    return 0;
}

static int m_getsockopt(void *td, int fd, int level, int name, void *val, int seg, unsigned *vlen)
{
    struct stat st;

    (void)td; (void)seg;
    if (level != 0xffff || name != 0x1008 || *vlen != sizeof(int))
        abort();                                           /* SOL_SOCKET, SO_TYPE */
    if (fstat(fd, &st) != 0)
        return 9;
    if (!S_ISSOCK(st.st_mode))
        return 38;                                         /* ENOTSOCK */
    *(int *)val = 1;
    return 0;
}

static int m_ioctl(void *td, int fd, unsigned long com, void *data)
{
    int fl = fcntl(fd, F_GETFL);

    (void)td;
    if (com != 0x8004667eUL || fl < 0)
        abort();                                           /* FIONBIO */
    return fcntl(fd, F_SETFL, *(int *)data ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK)) == 0 ? 0 : fb_errno(errno);
}

static void m_m_freem(void *mv)
{
    struct mmbuf *m = mv, *n;

    for (; m != NULL; m = n) {
        n = m->next;
        free(m);
        __atomic_sub_fetch(&mbufs_live, 1, __ATOMIC_RELAXED);
    }
}

static int m_fget(void *td, int fd, const void *rights, void **fpp)
{
    struct mfile *f;

    (void)td; (void)rights;
    pthread_mutex_lock(&fmu);
    if (fd >= 1000 && fd < 1064) {
        pthread_mutex_unlock(&fmu);
        return 9;
    }
    if (fd < 0 || fd >= MAXFD) {
        pthread_mutex_unlock(&fmu);
        return 9;
    }
    f = calloc(1, sizeof(*f));
    f->dupfd = -1;
    if (socks_by_fd[fd] != NULL) {
        f->data = socks_by_fd[fd];
        socks_by_fd[fd]->filerefs++;
    } else {                                              /* a descriptor received over the socket (SCM_RIGHTS): its own file object */
        f->dupfd = dup(fd);
        if (f->dupfd < 0) {
            free(f);
            pthread_mutex_unlock(&fmu);
            return 9;
        }
    }
    f->refs = 1;
    files_live++;
    pthread_mutex_unlock(&fmu);
    *fpp = f;
    return 0;
}

/* The "controller" descriptor of a server directory: a mfile with the path in dir (fd numbers >= 2000 name them). */
static char ctl_dirs[16][256];
static int ctl_dir_next;
static int m_fget_ctl(void *td, int fd, const void *rights, void **fpp)
{
    struct mfile *f;

    (void)td; (void)rights;
    if (fd < 2000 || fd >= 2016)
        return m_fget(td, fd, rights, fpp);
    f = calloc(1, sizeof(*f));
    f->dupfd = -1;
    strcpy(f->dir, ctl_dirs[fd - 2000]);
    f->refs = 1;
    pthread_mutex_lock(&fmu);
    files_live++;
    pthread_mutex_unlock(&fmu);
    *fpp = f;
    return 0;
}

static int m_fdrop(void *fp, void *td)
{
    struct mfile *f = fp;

    (void)td;
    pthread_mutex_lock(&fmu);
    if (--f->refs == 0) {
        struct fsock *s = f->data;

        if (s != NULL && --s->filerefs == 0 && s->fd == -1)
            free(s);                                       /* closed already and no file holds it */
        if (f->dupfd >= 0)
            close(f->dupfd);
        free(f);
        files_live--;
    }
    pthread_mutex_unlock(&fmu);
    return 0;
}

static int m_finstall(void *td, void *fp, int *fd, int flags, void *fcaps)
{
    struct mfile *f = fp;
    int i;

    (void)td; (void)flags; (void)fcaps;
    if (f->dupfd >= 0) {                                  /* export of a window slot's file into "our" table */
        *fd = dup(f->dupfd);
        return *fd >= 0 ? 0 : 24;
    }
    if (f->dir[0] == 0)
        return 22;
    pthread_mutex_lock(&fmu);
    for (i = 0; i < 64; i++)
        if (kdirs[i][0] == 0)
            break;
    if (i == 64) {
        pthread_mutex_unlock(&fmu);
        return 24;
    }
    strcpy(kdirs[i], f->dir);
    dirs_live++;
    pthread_mutex_unlock(&fmu);
    *fd = 1000 + i;
    return 0;
}

static int m_shutdown(void *td, int fd, int how)
{
    (void)td;
    return shutdown(fd, how == 1 ? SHUT_WR : how == 0 ? SHUT_RD : SHUT_RDWR) == 0 ? 0 : fb_errno(errno);
}

static int m_setsockopt(void *td, int fd, int level, int name, const void *val, int seg, unsigned sz)
{
    int v;

    (void)td; (void)seg; (void)sz;
    if (level != 0xffff || (name != 0x1001 && name != 0x1002 && name != 0x800))
        abort();
    if (name == 0x800) {                                   /* SO_NOSIGPIPE */
        int fail = __atomic_load_n(&mock_nosigpipe_fail, __ATOMIC_ACQUIRE);

        if (fail != 0)
            return fail;
        pthread_mutex_lock(&fmu);
        if (socks_by_fd[fd] != NULL)
            socks_by_fd[fd]->nosigpipe = 1;
        pthread_mutex_unlock(&fmu);
        __atomic_add_fetch(&mock_nosigpipe_set, 1, __ATOMIC_RELAXED);
        return 0;
    }
    memcpy(&v, val, sizeof(v));
    return setsockopt(fd, SOL_SOCKET, name == 0x1001 ? SO_SNDBUF : SO_RCVBUF, &v, sizeof(v)) == 0 ? 0 : fb_errno(errno);
}

static void m_soupcall_set(void *so, int which, int (*f)(void *, void *, int), void *arg)
{
    struct fsock *s = so;

    (void)arg;
    pthread_mutex_lock(&fmu);
    s->up[which] = f;
    upcalls_set++;
    pthread_mutex_unlock(&fmu);
}

static void m_soupcall_clear(void *so, int which)
{
    struct fsock *s = so;

    pthread_mutex_lock(&fmu);
    s->up[which] = NULL;
    upcalls_set--;
    pthread_mutex_unlock(&fmu);
}


/* ---- shared memory: DTYPE_SHM is "a memfd" in this test; shm_map is a MAP_SHARED mmap of it ------------------------------ */
static long shm_mappings;
static int m_shm_file_info(void *fp, unsigned long long *size, unsigned *flags)
{
    struct mfile *f = fp;
    struct stat st;

    if (f->dupfd < 0 || fcntl(f->dupfd, 1034 /* F_GET_SEALS */) < 0 || fstat(f->dupfd, &st) != 0)
        return 22;
    *size = (unsigned long long)st.st_size;
    *flags = (fcntl(f->dupfd, F_GETFL) & O_ACCMODE) == O_RDWR ? 1u : 0u;
    return 0;
}
static int m_shm_map(void *fp, unsigned long size, long long off, void **memp)
{
    struct mfile *f = fp;
    void *m;

    if (off != 0)
        abort();
    {   /* FreeBSD's shm_map() maps the object read-write into kernel_map whatever the file's own access mode: reopen it read-write */
        char path[64];
        int rw;

        snprintf(path, sizeof(path), "/proc/self/fd/%d", f->dupfd);
        rw = open(path, O_RDWR);
        if (rw < 0)
            return 13;
        m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, rw, 0);
        close(rw);
    }
    if (m == MAP_FAILED)
        return 12;
    *memp = m;
    __atomic_add_fetch(&shm_mappings, 1, __ATOMIC_SEQ_CST);
    return 0;
}
static int m_shm_unmap(void *fp, void *mem, unsigned long size)
{
    (void)fp;
    munmap(mem, size);
    __atomic_sub_fetch(&shm_mappings, 1, __ATOMIC_SEQ_CST);
    return 0;
}
static unsigned long long m_kextract(unsigned long long va) { return va; }
static void *m_p2vp(unsigned long long pa) { return (void *)(unsigned long)pa; }
static void *m_get2(int size, int how, short type, int flags)
{
    struct mmbuf *m;

    (void)how; (void)flags;
    if (type != 14 || size > (int)sizeof(m->buf))
        abort();
    m = calloc(1, sizeof(*m));
    m->data = m->buf;
    __atomic_add_fetch(&mbufs_live, 1, __ATOMIC_RELAXED);
    return m;
}

/* FreeBSD fires the receive upcall when data/EOF arrives and the send upcall when buffer space opens; model both from poll() edges. */
static void *poller_main(void *unused)
{
    (void)unused;
    while (!__atomic_load_n(&poller_stop, __ATOMIC_ACQUIRE)) {
        int fd;

        usleep(300);
        pthread_mutex_lock(&fmu);
        for (fd = 0; fd < MAXFD; fd++) {
            struct fsock *s = socks_by_fd[fd];
            struct pollfd p;
            int in, out;

            if (s == NULL || s->fd != fd || (s->up[0] == NULL && s->up[1] == NULL))
                continue;
            p.fd = fd;
            p.events = POLLIN | POLLOUT;
            p.revents = 0;
            if (poll(&p, 1, 0) < 0)
                continue;
            in = (p.revents & (POLLIN | POLLHUP | POLLERR)) != 0;
            out = (p.revents & POLLOUT) != 0;
            if (in && !s->last_in && s->up[0])
                s->up[0](s, NULL, 2);
            else if (in && s->last_in == 1 && s->up[0])
                s->last_in = 2;                            /* level seen again: one more kick below */
            {
                int q = 0;

                if (ioctl(fd, SIOCOUTQ, &q) != 0)
                    q = 0;
                if (((out && !s->last_out) || q < s->last_outq) && s->up[1])       /* send space opened */
                    s->up[1](s, NULL, 2);
                s->last_outq = q;
            }
            if (in && s->last_in == 2 && s->up[0]) {
                s->up[0](s, NULL, 2);
                s->last_in = 1;
            }
            s->last_in = in ? (s->last_in ? s->last_in : 1) : 0;
            s->last_out = out;
        }
        pthread_mutex_unlock(&fmu);
    }
    return NULL;
}

/* S2: the core's GPU blob export (core/dev/dev_gpu.c) is not part of this host: the test registers one resource id and the memfd that stands for its shared-memory object */
static unsigned gpu_res_id;
static int gpu_res_fd = -1;
int lkl_gpu_blob_export(lkl_u32 res_id, int *kfd)
{
    if (gpu_res_fd < 0 || res_id != gpu_res_id)
        return 2;                                      /* ENOENT */
    *kfd = dup(gpu_res_fd);
    return *kfd < 0 ? 12 : 0;
}

static int irq_calls[16];
static const struct lkl_bridge_ops *g_ops;
int lkl_trigger_irq(int irq)
{
    if (irq > 0 && irq < 16)
        __atomic_add_fetch(&irq_calls[irq], 1, __ATOMIC_SEQ_CST);
    return 0;
}
int lkl_bridge_register_ops(const struct lkl_bridge_ops *ops)
{
    g_ops = ops;
    return 0;
}

/* ---- FreeBSD-side server, played by the test ----------------------------------------------------- */

static char g_dir[64];
static int fd_count(void)
{
    DIR *d = opendir("/proc/self/fd");
    int n = 0;
    struct dirent *e;

    while ((e = readdir(d)) != NULL)
        if (e->d_name[0] != '.')
            n++;
    closedir(d);
    return n - 1;                                           /* the DIR's own descriptor */
}

static int srv_listen(const char *name)
{
    struct sockaddr_un un = { .sun_family = AF_UNIX };
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

    snprintf(un.sun_path, sizeof(un.sun_path), "%s/%s", g_dir, name);
    unlink(un.sun_path);
    if (bind(fd, (struct sockaddr *)&un, sizeof(un)) != 0 || listen(fd, 16) != 0)
        abort();
    return fd;
}
static void srv_unlink(const char *name)
{
    char p[256];

    snprintf(p, sizeof(p), "%s/%s", g_dir, name);
    unlink(p);
}
static int srv_accept(int lfd)
{
    struct pollfd p = { lfd, POLLIN, 0 };

    if (poll(&p, 1, 2000) <= 0)
        return -1;
    return accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
}

/* ---- relay-side helpers ---------------------------------------------------------------------------- */

static int call(int op, struct lkl_bridge_request *r) { return lkl_bridge_call(op, r); }
static unsigned long b_open(unsigned long ep, int *err)
{
    struct lkl_bridge_request r = { .handle = ep };

    *err = call(LKL_BRIDGE_OP_OPEN, &r);
    return *err == 0 ? r.result_handle : 0;
}
static int b_send(unsigned long h, const void *b, unsigned long n)
{
    struct lkl_bridge_request r = { .handle = h, .buffer = (void *)b, .length = n };

    return call(LKL_BRIDGE_OP_SEND, &r);
}
static int b_recv(unsigned long h, void *b, unsigned long n)
{
    struct lkl_bridge_request r = { .handle = h, .buffer = b, .length = n };

    return call(LKL_BRIDGE_OP_RECV, &r);
}
static int b_close(unsigned long h)
{
    struct lkl_bridge_request r = { .handle = h };

    return call(LKL_BRIDGE_OP_CLOSE, &r);
}
static int b_shutdown(unsigned long h, int how)
{
    struct lkl_bridge_request r = { .handle = h, .how = (unsigned)how };

    return call(LKL_BRIDGE_OP_SHUTDOWN, &r);
}
/* Receive exactly n bytes, retrying -EAGAIN (the data irq model: wait for the lkl_trigger_irq counter to move). */
static int b_recv_all(unsigned long h, void *b, unsigned long n)
{
    unsigned long got = 0;
    int spins = 0;

    while (got < n) {
        int r = b_recv(h, (char *)b + got, n - got);

        if (r > 0) {
            got += (unsigned long)r;
            spins = 0;
        } else if (r == -LX_EAGAIN) {
            if (++spins > 3000)
                return -999;
            usleep(1000);
        } else {
            return r;
        }
    }
    return (int)got;
}

/* Poll a LKL_BRIDGE_PENDING call to its result, as the guest does when the data irq wakes it. */
static int poll_call(struct lkl_bridge_request *r)
{
    int i, rc = LKL_BRIDGE_PENDING;

    for (i = 0; i < 3000 && (rc = call(LKL_BRIDGE_OP_CALL_POLL, r)) == LKL_BRIDGE_PENDING; i++)
        usleep(1000);
    return rc;
}

static unsigned add_flags;
static int add_ep(const char *guest, const char *name, int dirslot, unsigned max_conn, unsigned *id)
{
    struct lkl_ctl_bridge_args a;
    int e;

    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.action = LKL_BRIDGE_A_ADD;
    a.dirfd = 2000 + dirslot;
    a.kind = LKL_BRIDGE_KIND_STREAM_ABI;
    a.mode = 0660;
    a.gid = 0;
    a.max_conn = max_conn;
    a.flags = add_flags;
    snprintf(a.guest_path, sizeof(a.guest_path), "%s", guest);
    snprintf(a.host_name, sizeof(a.host_name), "%s", name);
    e = lkl_bridge_ctl(lkl_host_curthread(), &a);
    if (id != NULL)
        *id = a.id;
    return e;
}
static int remove_ep(unsigned id)
{
    struct lkl_ctl_bridge_args a;

    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.action = LKL_BRIDGE_A_REMOVE;
    a.id = id;
    return lkl_bridge_ctl(lkl_host_curthread(), &a);
}
static struct lkl_bridge_stats stats(void)
{
    struct lkl_bridge_stats s;

    char line[200] = "";
    int n = lkl_bridge_line(line, sizeof(line));

    CHECK(n == (int)strlen(line) && n <= 199 && (n == 0 || strncmp(line, "bridge conns=", 13) == 0));     /* BR1: self-contained, bounded */
    lkl_bridge_stats_get(&s);
    return s;
}

/* ---- tests ----------------------------------------------------------------------------------------- */

static void test_registration_and_down(void)
{
    struct lkl_bridge_request r;

    CHECK(lkl_bridge_register() == 0);
    CHECK(g_ops != NULL && g_ops->call == lkl_bridge_call);
    memset(&r, 0, sizeof(r));
    r.flags = LKL_BRIDGE_IRQ_DATA;
    r.irq = 5;
    CHECK(call(LKL_BRIDGE_OP_REGISTER_IRQ, &r) == 0);
    r.flags = LKL_BRIDGE_IRQ_CONFIG;
    r.irq = 6;
    CHECK(call(LKL_BRIDGE_OP_REGISTER_IRQ, &r) == 0);
    r.flags = LKL_BRIDGE_IRQ_CALL;
    r.irq = 7;
    CHECK(call(LKL_BRIDGE_OP_REGISTER_IRQ, &r) == 0);
    r.flags = 9;
    CHECK(call(LKL_BRIDGE_OP_REGISTER_IRQ, &r) == -LX_EINVAL);
    /* nothing configured: every data-path op says ENODEV, the table is empty, fini is a no-op, stats are zero */
    CHECK(call(LKL_BRIDGE_OP_EP_VERSION, &r) == 0);
    r.handle = 0;
    CHECK(call(LKL_BRIDGE_OP_EP_GET, &r) == -LX_ENOENT);
    r.handle = 1;
    CHECK(call(LKL_BRIDGE_OP_OPEN, &r) == -LX_ENODEV);
    CHECK(call(LKL_BRIDGE_OP_SEND, &r) == -LX_ENODEV);
    CHECK(call(LKL_BRIDGE_OP_RELAY_OPEN, &r) == -LX_ENODEV && call(LKL_BRIDGE_OP_RELAY_READ, &r) == -LX_ENODEV);
    CHECK(call(LKL_BRIDGE_OP_RELAY_WRITE, &r) == -LX_ENODEV && call(LKL_BRIDGE_OP_RELAY_CLOSE, &r) == -LX_ENODEV);
    CHECK(call(99, &r) == -LX_EINVAL);
    memset(&r, 0, sizeof(r));
    r.flags = LKL_BRIDGE_POOL_STAT_OPENED;
    r.length = 1;
    CHECK(call(LKL_BRIDGE_OP_POOL_STAT, &r) == -LX_ENODEV);                       /* the counters are the core's: nothing to count while it is down */
    CHECK(stats().pool_opened == 0);
    CHECK(stats().calls == 0);
    {
        struct lkl_ctl_bridge_args a;

        memset(&a, 0, sizeof(a));
        a.action = LKL_BRIDGE_A_REMOVE;
        CHECK(lkl_bridge_ctl(lkl_host_curthread(), &a) == LKL_ENOENT);
        a.action = LKL_BRIDGE_A_STATS;
        CHECK(lkl_bridge_ctl(lkl_host_curthread(), &a) == 0 && a.stats.calls == 0);
        a.action = 77;
        CHECK(lkl_bridge_ctl(lkl_host_curthread(), &a) == LKL_EINVAL);
    }
    CHECK(lkl_bridge_fini() == 0);
    CHECK(g_ops == NULL);                                   /* fini withdraws the op table */
    CHECK(lkl_bridge_register() == 0 && g_ops != NULL);
    r.flags = LKL_BRIDGE_IRQ_DATA;
    r.irq = 5;
    CHECK(call(LKL_BRIDGE_OP_REGISTER_IRQ, &r) == 0);
    r.flags = LKL_BRIDGE_IRQ_CONFIG;
    r.irq = 6;
    CHECK(call(LKL_BRIDGE_OP_REGISTER_IRQ, &r) == 0);
    r.flags = LKL_BRIDGE_IRQ_CALL;
    r.irq = 7;
    CHECK(call(LKL_BRIDGE_OP_REGISTER_IRQ, &r) == 0);
}

static void test_endpoints(unsigned *wl, unsigned *pa)
{
    struct lkl_bridge_request r;
    unsigned id2;
    int cfg0 = __atomic_load_n(&irq_calls[6], __ATOMIC_SEQ_CST);

    snprintf(ctl_dirs[0], sizeof(ctl_dirs[0]), "%s", g_dir);
    ctl_dir_next = 1;
    /* validation */
    CHECK(add_ep("relative/path", "wl", 0, 0, NULL) == LKL_EINVAL);
    CHECK(add_ep("/run/x", "", 0, 0, NULL) == LKL_EINVAL);
    CHECK(add_ep("/run/x", "/abs", 0, 0, NULL) == LKL_EINVAL);
    CHECK(add_ep("/run/x", "wl", 5, 0, NULL) == LKL_EBADF || add_ep("/run/x", "wl", 5, 0, NULL) != 0);
    CHECK(add_ep("/run/x", "wl", 0, 999, NULL) == LKL_EINVAL);
    CHECK(stats().eps_live == 0);
    /* a real one */
    CHECK(add_ep("/run/lkl-bridge/wayland-0", "wl0", 0, 3, wl) == 0);
    CHECK(stats().eps_live == 1);
    sleep_ms(30);
    CHECK(__atomic_load_n(&irq_calls[6], __ATOMIC_SEQ_CST) > cfg0);          /* the config irq reached Linux */
    CHECK(add_ep("/run/lkl-bridge/wayland-0", "other", 0, 3, NULL) == LKL_EEXIST);
    CHECK(add_ep("/run/lkl-bridge/pulse/native", "pulse/native", 0, 0, pa) == 0);
    CHECK(*pa != *wl && *wl != 0);
    CHECK(call(LKL_BRIDGE_OP_EP_VERSION, &r) >= 3);
    memset(&r, 0, sizeof(r));
    r.handle = 0;
    CHECK(call(LKL_BRIDGE_OP_EP_GET, &r) == 0);
    CHECK(r.result_handle == *wl && r.kind == 1 && r.mode == 0660 && r.max_conn == 3 && strcmp(r.path, "/run/lkl-bridge/wayland-0") == 0);
    memset(&r, 0, sizeof(r));
    r.handle = 1;
    CHECK(call(LKL_BRIDGE_OP_EP_GET, &r) == 0 && r.max_conn == 16 && strcmp(r.path, "/run/lkl-bridge/pulse/native") == 0);
    r.handle = 2;
    CHECK(call(LKL_BRIDGE_OP_EP_GET, &r) == -LX_ENOENT);
    r.handle = 50;
    CHECK(call(LKL_BRIDGE_OP_EP_GET, &r) == -LX_ENOENT);
    CHECK(remove_ep(*pa) == 0 && stats().eps_live == 1);
    CHECK(remove_ep(*pa) == LKL_ENOENT);
    r.handle = 1;
    CHECK(call(LKL_BRIDGE_OP_EP_GET, &r) == -LX_ENOENT);
    CHECK(add_ep("/run/lkl-bridge/pulse/native", "pulse/native", 0, 0, &id2) == 0 && id2 != *pa);     /* reuse of the slot is a NEW endpoint */
    *pa = id2;
}

static int data_irq_moved_pred_base;
static int data_irq_moved(void) { return __atomic_load_n(&irq_calls[5], __ATOMIC_SEQ_CST) > data_irq_moved_pred_base; }

static void test_exchange(unsigned wl)
{
    int e, lfd, sfd, fds0 = fd_count();
    unsigned long h;
    char buf[100000], big[65536];
    int r, total = 0, i;
    struct lkl_bridge_stats s0 = stats(), s1;

    /* server absent: the socket name does not exist */
    srv_unlink("wl0");
    h = b_open(wl, &e);
    CHECK(h == 0 && e == -LX_ENOENT);
    if (e != -LX_ENOENT) fprintf(stderr, "open errno %d\n", e);
    CHECK(stats().open_failed == s0.open_failed + 1 && fd_count() == fds0);      /* no descriptor leaked by a failed connect */
    /* stale socket file, nobody listening: refused */
    lfd = srv_listen("wl0");
    close(lfd);
    h = b_open(wl, &e);
    CHECK(h == 0 && e == -LX_ECONNREFUSED);
    CHECK(fd_count() == fds0);
    /* the server (re)starts: the very next OPEN works, nothing was cached */
    lfd = srv_listen("wl0");
    h = b_open(wl, &e);
    CHECK(h != 0 && e == 0);
    sfd = srv_accept(lfd);
    CHECK(sfd >= 0);
    CHECK(b_recv(h, buf, sizeof(buf)) == -LX_EAGAIN);                             /* nothing yet: nonblocking */
    data_irq_moved_pred_base = __atomic_load_n(&irq_calls[5], __ATOMIC_SEQ_CST);
    CHECK(write(sfd, "hello", 5) == 5);
    CHECK(wait_for(data_irq_moved, 1000));                                        /* readiness upcall -> lkl-irq -> data irq */
    CHECK(b_recv_all(h, buf, 5) == 5 && memcmp(buf, "hello", 5) == 0);
    CHECK(b_send(h, "world!", 6) == 6);
    CHECK(read(sfd, buf, sizeof(buf)) == 6 && memcmp(buf, "world!", 6) == 0);
    /* bulk both ways, bit exact */
    for (i = 0; i < (int)sizeof(big); i++)
        big[i] = (char)(i * 7 + 3);
    {
        int sent = 0, spins = 0;

        while (sent < (int)sizeof(big) && spins < 5000) {
            r = b_send(h, big + sent, sizeof(big) - (unsigned long)sent);
            if (r > 0)
                sent += r;
            else if (r == -LX_EAGAIN) {
                int got = (int)read(sfd, buf + total, sizeof(buf) - (size_t)total);

                if (got > 0)
                    total += got;
                spins++;
                usleep(200);
            } else
                break;
        }
        CHECK(sent == (int)sizeof(big));
        while (total < (int)sizeof(big) && spins++ < 10000) {
            int got = (int)read(sfd, buf + total, sizeof(buf) - (size_t)total);

            if (got > 0)
                total += got;
            else
                usleep(200);
        }
        CHECK(total == (int)sizeof(big) && memcmp(buf, big, sizeof(big)) == 0);
    }
    /* backpressure: the server does not read; a large offer fills the socket and answers -EAGAIN, the sender-ready irq fires when it drains */
    {
        long sent = 0;
        int spins = 0;

        for (;;) {
            r = b_send(h, big, sizeof(big));
            if (r > 0) {
                sent += r;
                if (sent > (64l << 20))
                    break;
            } else {
                CHECK(r == -LX_EAGAIN);
                break;
            }
        }
        CHECK(r == -LX_EAGAIN && sent > 0 && sent < (64l << 20));
        sleep_ms(5);                                                              /* the poller observes the full state before it drains */
        CHECK(stats().send_again > s0.send_again);
        data_irq_moved_pred_base = __atomic_load_n(&irq_calls[5], __ATOMIC_SEQ_CST);
        {
            long drained = 0;

            while (drained < sent && spins++ < 100000) {
                ssize_t g = read(sfd, buf, sizeof(buf));

                if (g > 0) {
                    drained += g;
                    usleep(200);
                } else
                    usleep(100);
            }
            CHECK(drained == sent);
        }
        CHECK(wait_for(data_irq_moved, 1000));                                    /* writable again: the send upcall raised the irq */
    }
    /* half close from the Linux side, then the server answers and closes: data first, then EOF */
    CHECK(b_shutdown(h, 1) == 0);
    CHECK(read(sfd, buf, 8) == 0);                                                /* the server sees EOF */
    CHECK(write(sfd, "tail", 4) == 4);
    close(sfd);
    CHECK(b_recv_all(h, buf, 4) == 4 && memcmp(buf, "tail", 4) == 0);
    for (i = 0; i < 1000 && (r = b_recv(h, buf, sizeof(buf))) == -LX_EAGAIN; i++)
        usleep(1000);
    CHECK(r == 0);                                                                /* orderly EOF after the data */
    CHECK(b_recv(h, buf, sizeof(buf)) == 0);                                      /* and it stays EOF */
    CHECK(b_send(h, "x", 1) == -LX_EPIPE || b_send(h, "x", 1) == -LX_ECONNRESET); /* the peer is gone */
    CHECK(b_close(h) == 0);
    CHECK(b_close(h) == -LX_EBADF);                                               /* stale handle: gen mismatch */
    CHECK(b_recv(h, buf, 1) == -LX_EBADF);
    s1 = stats();
    CHECK(s1.conns_live == s0.conns_live && s1.opened == s1.closed + s0.opened - s0.closed);
    close(lfd);
    srv_unlink("wl0");
    CHECK(fd_count() == fds0);
}

static void test_rights_from_server(unsigned wl)
{
    int e, lfd, sfd, fds0 = fd_count(), pf[2], i, r;
    unsigned long h;
    char buf[64], cb[CMSG_SPACE(sizeof(int) * 2)];
    struct lkl_bridge_stats s0 = stats();

    lfd = srv_listen("wl0");
    h = b_open(wl, &e);
    CHECK(h != 0);
    sfd = srv_accept(lfd);
    CHECK(pipe(pf) == 0);
    {
        struct iovec v = { (void *)"fd!", 3 };
        struct msghdr mh = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof(cb) };
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        int fds[2] = { pf[0], pf[1] };

        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(fds));
        memcpy(CMSG_DATA(cm), fds, sizeof(fds));
        mh.msg_controllen = CMSG_SPACE(sizeof(fds));
        CHECK(sendmsg(sfd, &mh, 0) == 3);
    }
    close(pf[0]);
    close(pf[1]);
    for (i = 0; i < 1000 && (r = b_recv(h, buf, sizeof(buf))) == -LX_EAGAIN; i++)
        usleep(1000);
    if (r != -LX_ECONNRESET) fprintf(stderr, "rights recv %d\n", r);
    CHECK(r == -LX_ECONNRESET);                                                   /* the first descriptor is a pipe READ end: not bridged, the connection is reset */
    CHECK(b_recv(h, buf, sizeof(buf)) == -LX_ECONNRESET && b_send(h, "x", 1) == -LX_ECONNRESET);
    CHECK(stats().rights_rejected == s0.rights_rejected + 1);
    CHECK(mbufs_live == 0);                                                       /* every control mbuf was freed */
    CHECK(b_close(h) == 0);
    close(sfd);
    close(lfd);
    srv_unlink("wl0");
    CHECK(fd_count() == fds0);                                                    /* the received descriptors were closed in OUR table: no leak */
}

static void test_caps_and_remove(void)
{
    unsigned ep, ep2;
    int e, lfd, fds0 = fd_count(), sfd[4], i;
    unsigned long h[4];
    struct lkl_bridge_request r;

    CHECK(add_ep("/run/lkl-bridge/gpu-0", "gpu0", 0, 2, &ep) == 0);
    lfd = srv_listen("gpu0");
    h[0] = b_open(ep, &e);
    h[1] = b_open(ep, &e);
    CHECK(h[0] != 0 && h[1] != 0);
    h[2] = b_open(ep, &e);
    CHECK(h[2] == 0 && e == -LX_EMFILE);                                          /* endpoint connection cap */
    for (i = 0; i < 2; i++)
        sfd[i] = srv_accept(lfd);
    /* removing the endpoint with live connections: hidden from EP_GET, connections stay usable until Linux closes them */
    CHECK(remove_ep(ep) == 0);
    memset(&r, 0, sizeof(r));
    for (r.handle = 0; r.handle < 8; r.handle++) {
        r.result_handle = 0;
        if (call(LKL_BRIDGE_OP_EP_GET, &r) == 0)
            CHECK(r.result_handle != ep);
    }
    CHECK(b_open(ep, &e) == 0 && e == -LX_ENOENT);
    CHECK(b_send(h[0], "ab", 2) == 2);
    {
        char b[4];

        CHECK(read(sfd[0], b, 4) == 2);
    }
    /* a new endpoint can take the same guest path only after the old slot is gone: it is a different id either way */
    CHECK(add_ep("/run/lkl-bridge/gpu-0", "gpu0", 0, 2, &ep2) == 0 && ep2 != ep);
    CHECK(b_close(h[0]) == 0 && b_close(h[1]) == 0);
    CHECK(remove_ep(ep2) == 0);
    for (i = 0; i < 2; i++)
        close(sfd[i]);
    close(lfd);
    srv_unlink("gpu0");
    CHECK(stats().conns_live == 0 && fd_count() == fds0);
}

static void test_churn(unsigned wl)
{
    int lfd, fds0 = fd_count(), i, e;
    struct lkl_bridge_stats s0 = stats();

    lfd = srv_listen("wl0");
    for (i = 0; i < 400; i++) {
        unsigned long h = b_open(wl, &e);
        int sfd;
        char b[16];

        CHECK(h != 0);
        if (!h)
            break;
        sfd = srv_accept(lfd);
        CHECK(sfd >= 0);
        CHECK(b_send(h, "ping", 4) == 4);
        CHECK(read(sfd, b, 16) == 4);
        CHECK(write(sfd, "pong", 4) == 4);
        CHECK(b_recv_all(h, b, 4) == 4);
        if (i % 3 == 0)
            close(sfd);                                                            /* the server dies first */
        CHECK(b_close(h) == 0);
        if (i % 3 != 0)
            close(sfd);
    }
    CHECK(stats().opened - s0.opened == 400 && stats().closed - s0.closed == 400 && stats().conns_live == 0);
    close(lfd);
    srv_unlink("wl0");
    CHECK(fd_count() == fds0);
}


static int b_send_rights(unsigned long h, const void *b, unsigned long n, struct lkl_bridge_right *rt, unsigned nr)
{
    struct lkl_bridge_request r = { .handle = h, .buffer = (void *)b, .length = n, .rights = rt, .nrights = nr };

    return call(LKL_BRIDGE_OP_SEND, &r);
}
static int b_recv_rights(unsigned long h, void *b, unsigned long n, struct lkl_bridge_right *rt, unsigned *nr)
{
    struct lkl_bridge_request r = { .handle = h, .buffer = b, .length = n, .rights = rt };
    int e = call(LKL_BRIDGE_OP_RECV, &r);

    *nr = r.nrights;
    return e;
}
static int srv_send_fds(int sfd, const void *data, size_t n, const int *fds, int nfd);
static int srv_recv_fd(int sfd, char *buf, size_t n, int *fdp);
/* A caller that can wait in Linux (request->async) does not wait in the host for a bridge thread that sleeps: the call answers LKL_BRIDGE_PENDING at once, the call irq announces the
 * completion, CALL_POLL hands out the result once, with the rights a RECV delivered.  A fast call answers directly.  No completion raises the data irq: a receiver that found nothing
 * would take its own answer for new data and ask again for ever. */
static void test_async_call(unsigned wl)
{
    struct lkl_bridge_request o = { .handle = wl, .async = 1 }, stale;
    struct lkl_bridge_right rt[LKL_BRIDGE_MAX_RIGHTS];
    char buf[64] = { 0 };
    int lfd = srv_listen("wl0"), sfd, mfd, irqs, i, rc;
    unsigned long h;
    long long t0;

    __atomic_store_n(&mock_slow_ms, 200, __ATOMIC_RELEASE);
    irqs = __atomic_load_n(&irq_calls[7], __ATOMIC_SEQ_CST);
    t0 = now_ns();
    CHECK(call(LKL_BRIDGE_OP_OPEN, &o) == LKL_BRIDGE_PENDING && o.pending != 0);
    CHECK(now_ns() - t0 < 150000000ll);                                        /* did not sit out the connect */
    CHECK(poll_call(&o) == 0 && o.result_handle != 0);
    h = o.result_handle;
    for (i = 0; i < 1000 && __atomic_load_n(&irq_calls[7], __ATOMIC_SEQ_CST) == irqs; i++)
        usleep(1000);
    CHECK(__atomic_load_n(&irq_calls[7], __ATOMIC_SEQ_CST) > irqs);
    stale = o;
    CHECK(call(LKL_BRIDGE_OP_CALL_POLL, &stale) == -LX_EINVAL);                /* the record is gone */
    sfd = srv_accept(lfd);
    {   /* nothing to receive, slowly or at once: the answer must not look like socket readiness */
        struct lkl_bridge_request rr = { .handle = h, .buffer = buf, .length = sizeof(buf), .rights = rt, .async = 1 };
        int data;

        sleep_ms(50);
        data = __atomic_load_n(&irq_calls[5], __ATOMIC_SEQ_CST);
        CHECK(call(LKL_BRIDGE_OP_RECV, &rr) == LKL_BRIDGE_PENDING && poll_call(&rr) == -LX_EAGAIN);
        __atomic_store_n(&mock_slow_ms, 0, __ATOMIC_RELEASE);
        irqs = __atomic_load_n(&irq_calls[7], __ATOMIC_SEQ_CST);
        CHECK(call(LKL_BRIDGE_OP_RECV, &rr) == -LX_EAGAIN);
        sleep_ms(50);
        CHECK(__atomic_load_n(&irq_calls[5], __ATOMIC_SEQ_CST) == data);
        CHECK(__atomic_load_n(&irq_calls[7], __ATOMIC_SEQ_CST) == irqs);        /* a caller that never left needs no wake */
        __atomic_store_n(&mock_slow_ms, 200, __ATOMIC_RELEASE);
    }
    mfd = memfd_create("async", MFD_ALLOW_SEALING);
    CHECK(sfd >= 0 && mfd >= 0 && ftruncate(mfd, 4096) == 0 && pwrite(mfd, "ASYNC", 5, 0) == 5);
    CHECK(srv_send_fds(sfd, "FD", 2, &mfd, 1) == 0);
    close(mfd);
    for (i = 0, rc = -LX_EAGAIN; i < 100 && rc == -LX_EAGAIN; i++) {           /* the rights of a RECV come back through the poll */
        struct lkl_bridge_request rr = { .handle = h, .buffer = buf, .length = sizeof(buf), .rights = rt, .async = 1 };

        memset(rt, 0, sizeof(rt));
        rc = call(LKL_BRIDGE_OP_RECV, &rr);
        if (rc == LKL_BRIDGE_PENDING)
            rc = poll_call(&rr);
        if (rc == 2) {
            CHECK(rr.nrights == 1 && rt[0].kind == LKL_BRIDGE_RIGHT_SHM && rt[0].length == 4096);
            CHECK(rt[0].address != 0 && memcmp((void *)(unsigned long)rt[0].address, "ASYNC", 5) == 0);
        }
    }
    CHECK(rc == 2 && memcmp(buf, "FD", 2) == 0);
    {   /* SEND: the rights are read by the bridge thread after the caller left the call */
        struct lkl_bridge_right out = { .kind = LKL_BRIDGE_RIGHT_SHM, .handle = rt[0].handle };
        struct lkl_bridge_request sr = { .handle = h, .buffer = (void *)"BK", .length = 2, .rights = &out, .nrights = 1, .async = 1 };
        char got[8];
        int rfd = -1;

        CHECK(call(LKL_BRIDGE_OP_SEND, &sr) == LKL_BRIDGE_PENDING && poll_call(&sr) == 2);
        CHECK(srv_recv_fd(sfd, got, sizeof(got), &rfd) == 2 && rfd >= 0 && pread(rfd, got, 5, 0) == 5 && memcmp(got, "ASYNC", 5) == 0);
        if (rfd >= 0)
            close(rfd);
    }
    __atomic_store_n(&mock_slow_ms, 0, __ATOMIC_RELEASE);
    {
        struct lkl_bridge_request wr = { .handle = rt[0].handle };

        CHECK(call(LKL_BRIDGE_OP_WIN_RELEASE, &wr) == 0);
    }
    CHECK(b_close(h) == 0);
    close(sfd);
    {   /* nothing slow: the same call answers without a poll */
        struct lkl_bridge_request f = { .handle = wl, .async = 1 };

        CHECK(call(LKL_BRIDGE_OP_OPEN, &f) == 0 && f.result_handle != 0);
        sfd = srv_accept(lfd);
        CHECK(b_close(f.result_handle) == 0);
        close(sfd);
    }
    close(lfd);
    srv_unlink("wl0");
}

static int srv_send_fds(int sfd, const void *data, size_t n, const int *fds, int nfd)
{
    struct iovec v = { (void *)data, n };
    char cb[CMSG_SPACE(sizeof(int) * 32)];
    struct msghdr mh = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)nfd) };
    struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);

    memset(cb, 0, sizeof(cb));
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)nfd);
    memcpy(CMSG_DATA(cm), fds, sizeof(int) * (size_t)nfd);
    return sendmsg(sfd, &mh, MSG_NOSIGNAL) == (ssize_t)n ? 0 : -1;
}
static int recv_rights_blocking(unsigned long h, char *buf, struct lkl_bridge_right *rt, unsigned *nr)
{
    int i, r = -LX_EAGAIN;

    for (i = 0; i < 3000 && (r = b_recv_rights(h, buf, 64, rt, nr)) == -LX_EAGAIN; i++)
        usleep(1000);
    return r;
}

/* S2: a SEND right of kind GPU (a Linux dma-buf of a host-3D blob, resource id) reaches the server as the object behind the blob; unknown ids reset the connection */
static void test_gpu_right(unsigned wl)
{
    int e, lfd, sfd, fds0 = fd_count(), i;
    unsigned long h;
    struct lkl_bridge_stats s0 = stats();
    unsigned char *m1, *m2;

    gpu_res_fd = memfd_create("gpu-blob", 0);
    gpu_res_id = 0x55;
    CHECK(gpu_res_fd >= 0 && ftruncate(gpu_res_fd, 16384) == 0);
    m1 = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, gpu_res_fd, 0);
    CHECK(m1 != MAP_FAILED);
    for (i = 0; i < 16384; i++)
        m1[i] = (unsigned char)(i * 3 + 7);
    lfd = srv_listen("wl0");
    h = b_open(wl, &e);
    CHECK(h != 0);
    sfd = srv_accept(lfd);
    {
        struct lkl_bridge_right gpu = { .kind = LKL_BRIDGE_RIGHT_GPU, .handle = 0x55 };
        char in[32], cb[CMSG_SPACE(sizeof(int) * 4)];
        struct iovec v = { in, sizeof(in) };
        struct msghdr mh = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof(cb) };
        struct cmsghdr *cm;
        int rfd = -1, polls = 0;
        ssize_t got = -1;

        CHECK(b_send_rights(h, "DMAB", 4, &gpu, 1) == 4);
        while (polls++ < 2000 && (got = recvmsg(sfd, &mh, MSG_DONTWAIT)) < 0)
            usleep(500);
        CHECK(got == 4 && memcmp(in, "DMAB", 4) == 0);
        for (cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm))
            if (cm->cmsg_type == SCM_RIGHTS)
                memcpy(&rfd, CMSG_DATA(cm), sizeof(int));
        CHECK(rfd >= 0);
        m2 = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, rfd, 0);
        CHECK(m2 != MAP_FAILED && m2[0] == 7 && m2[16383] == (unsigned char)(16383 * 3 + 7));   /* the object behind the blob, not a copy */
        m1[100] = 0xee;
        CHECK(m2[100] == 0xee);
        munmap(m2, 16384);
        close(rfd);
    }
    CHECK(stats().rights_out == s0.rights_out + 1 && stats().dmabuf_rights_out == s0.dmabuf_rights_out + 1 && stats().rights_rejected == s0.rights_rejected);
    /* a blob the core does not have, and a handle that is no resource id: the connection is reset, counted, nothing sent */
    CHECK(b_send_rights(h, "X", 1, &(struct lkl_bridge_right){ .kind = LKL_BRIDGE_RIGHT_GPU, .handle = 0x56 }, 1) == -LX_ECONNRESET);
    CHECK(stats().rights_rejected == s0.rights_rejected + 1 && stats().dmabuf_rights_out == s0.dmabuf_rights_out + 1);
    CHECK(b_close(h) == 0);
    close(sfd);
    h = b_open(wl, &e);
    CHECK(h != 0);
    sfd = srv_accept(lfd);
    CHECK(b_send_rights(h, "Y", 1, &(struct lkl_bridge_right){ .kind = LKL_BRIDGE_RIGHT_GPU, .handle = 0 }, 1) == -LX_ECONNRESET);
    CHECK(b_close(h) == 0);
    close(sfd);
    h = b_open(wl, &e);
    CHECK(h != 0);
    sfd = srv_accept(lfd);
    CHECK(b_send_rights(h, "Z", 1, &(struct lkl_bridge_right){ .kind = LKL_BRIDGE_RIGHT_GPU, .handle = 0x100000055ul }, 1) == -LX_ECONNRESET);
    CHECK(b_close(h) == 0);
    close(sfd);
    munmap(m1, 16384);
    close(gpu_res_fd);
    gpu_res_fd = -1;
    close(lfd);
    srv_unlink("wl0");
    CHECK(stats().conns_live == 0 && fd_count() == fds0);
}

static void test_shared_memory(unsigned wl)
{
    int e, lfd, sfd, fds0 = fd_count(), i, mfd, mfd_ro;
    unsigned long h;
    char buf[64];
    struct lkl_bridge_right rt[LKL_BRIDGE_MAX_RIGHTS + 4];
    unsigned nr = 0;
    unsigned char *srv, *win;
    struct lkl_bridge_stats s0 = stats();
    struct lkl_win_stats ws;

    lfd = srv_listen("wl0");
    h = b_open(wl, &e);
    CHECK(h != 0);
    sfd = srv_accept(lfd);
    /* server -> guest: an object of 8300 bytes (rounded to 12288) */
    mfd = memfd_create("shm", MFD_ALLOW_SEALING);
    CHECK(mfd >= 0 && ftruncate(mfd, 8300) == 0);
    srv = mmap(NULL, 8300, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    CHECK(srv != MAP_FAILED);
    for (i = 0; i < 8300; i++)
        srv[i] = (unsigned char)(i * 5 + 1);
    CHECK(srv_send_fds(sfd, "KEYMAP", 6, &mfd, 1) == 0);
    close(mfd);
    CHECK(recv_rights_blocking(h, buf, rt, &nr) == 6 && memcmp(buf, "KEYMAP", 6) == 0);
    CHECK(nr == 1 && rt[0].kind == LKL_BRIDGE_RIGHT_SHM && rt[0].length == 12288 && rt[0].address != 0 && !(rt[0].flags & 1));
    win = (unsigned char *)(unsigned long)rt[0].address;
    CHECK(win[0] == 1 && win[8299] == (unsigned char)(8299 * 5 + 1));                 /* the window IS the server's object */
    srv[100] = 0x5a;
    CHECK(win[100] == 0x5a);                                                           /* server -> window, no copy */
    win[200] = 0xa5;
    CHECK(srv[200] == 0xa5);                                                           /* window -> server */
    lkl_win_stats_get(&ws);
    CHECK(ws.slots_live == 1 && ws.bytes_live == 12288 && stats().window_slots == 1 && stats().rights_in == s0.rights_in + 1);
    {   void *pg = NULL;

        CHECK(lkl_win_page(rt[0].address + 4096, 3, &pg) == 0 && pg == (void *)(unsigned long)(rt[0].address + 4096));
        CHECK(lkl_win_page(rt[0].address + 3 * 4096, 1, &pg) != 0);                    /* past the object */
    }
    {   /* LKL_BRIDGE_OP_WIN_KADDR: the guest's own copy through a window page (a syscall buffer in a blob mapping): the kernel address of the Linux-visible page */
        struct lkl_bridge_request kr;

        CHECK(LKL_BRIDGE_OP_WIN_KADDR == 20);
        memset(&kr, 0, sizeof(kr));
        kr.offset = rt[0].address + 4096;
        kr.flags = 1;
        CHECK(call(LKL_BRIDGE_OP_WIN_KADDR, &kr) == 0 && kr.address == rt[0].address + 4096);
        kr.address = 0;
        kr.flags = 3;
        CHECK(call(LKL_BRIDGE_OP_WIN_KADDR, &kr) == 0 && kr.address == rt[0].address + 4096);
        kr.flags = 2;
        CHECK(call(LKL_BRIDGE_OP_WIN_KADDR, &kr) == 0);
        kr.flags = 0;
        CHECK(call(LKL_BRIDGE_OP_WIN_KADDR, &kr) == -LX_EINVAL);                       /* no access asked */
        kr.flags = 4;
        CHECK(call(LKL_BRIDGE_OP_WIN_KADDR, &kr) == -LX_EINVAL);                       /* never execute */
        kr.flags = 1 | 8;
        CHECK(call(LKL_BRIDGE_OP_WIN_KADDR, &kr) == -LX_EINVAL);
        kr.flags = 1;
        kr.offset = rt[0].address + 3 * 4096;
        CHECK(call(LKL_BRIDGE_OP_WIN_KADDR, &kr) == -19);                              /* past the object: -ENODEV */
        kr.offset = rt[0].address + 4096 + 8;
        CHECK(call(LKL_BRIDGE_OP_WIN_KADDR, &kr) == -19);                              /* unaligned */
        kr.offset = 0x700000000000ull;
        CHECK(call(LKL_BRIDGE_OP_WIN_KADDR, &kr) == -19);                              /* not a slot */
    }
    /* guest -> server: the same slot goes back as the ORIGINAL object (zero copy) */
    {
        struct lkl_bridge_right back = { .kind = LKL_BRIDGE_RIGHT_SHM, .handle = rt[0].handle };
        char in[32], cb[CMSG_SPACE(sizeof(int) * 4)];
        struct iovec v = { in, sizeof(in) };
        struct msghdr mh = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof(cb) };
        struct cmsghdr *cm;
        int rfd = -1, polls = 0;
        unsigned char *m2;
        ssize_t got = -1;

        CHECK(b_send_rights(h, "BACK", 4, &back, 1) == 4);
        while (polls++ < 2000 && (got = recvmsg(sfd, &mh, MSG_DONTWAIT)) < 0)
            usleep(500);
        CHECK(got == 4 && memcmp(in, "BACK", 4) == 0);
        for (cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm))
            if (cm->cmsg_type == SCM_RIGHTS)
                memcpy(&rfd, CMSG_DATA(cm), sizeof(int));
        CHECK(rfd >= 0);
        m2 = mmap(NULL, 8300, PROT_READ | PROT_WRITE, MAP_SHARED, rfd, 0);
        CHECK(m2 != MAP_FAILED && m2[100] == 0x5a && m2[200] == 0xa5);                 /* the very same object came back */
        m2[300] = 0x77;
        CHECK(win[300] == 0x77);
        munmap(m2, 8300);
        close(rfd);
    }
    CHECK(stats().rights_out == s0.rights_out + 1);
    /* data only after rights: the rights belong to the first chunk, the next read has none */
    CHECK(write(sfd, "TAIL", 4) == 4);
    CHECK(recv_rights_blocking(h, buf, rt + 1, &nr) == 4 && nr == 0);
    /* release: the mapping goes, nothing is left */
    {
        struct lkl_bridge_request wr = { .handle = rt[0].handle };

        CHECK(call(LKL_BRIDGE_OP_WIN_REVOKE, &wr) == 0);
        CHECK(b_send_rights(h, "X", 1, &(struct lkl_bridge_right){ .kind = LKL_BRIDGE_RIGHT_SHM, .handle = rt[0].handle }, 1) == -LX_ECONNRESET);   /* revoked: no export */
        CHECK(call(LKL_BRIDGE_OP_WIN_RELEASE, &wr) == 0);
        CHECK(call(LKL_BRIDGE_OP_WIN_RELEASE, &wr) == -LX_ENOENT);
    }
    /* memfd objects: without shm_create/kern_ftruncate every op fails cleanly (ENOSYS / ENOENT); the endpoint flags round-trip */
    {
        struct lkl_bridge_request o = { 0 };
        unsigned fid = 0;

        CHECK(call(LKL_BRIDGE_OP_OBJ_CREATE, &o) == -LX_ENOSYS);
        o.handle = LKL_WIN_OBJ_ID | 0x10001ul;
        CHECK(call(LKL_BRIDGE_OP_OBJ_RESIZE, &o) == -LX_ENOSYS || call(LKL_BRIDGE_OP_OBJ_RESIZE, &o) == -LX_ENOENT);
        o.length = 65536;
        CHECK(call(LKL_BRIDGE_OP_OBJ_MAP, &o) == -LX_ENOENT);
        CHECK(call(LKL_BRIDGE_OP_OBJ_RELEASE, &o) == -LX_ENOENT);
        CHECK(LKL_BRIDGE_F_NO_MEMFD == LKL_BRIDGE_EP_F_NO_MEMFD);
        add_flags = LKL_BRIDGE_F_NO_MEMFD;
        CHECK(add_ep("/run/lkl-bridge/flagged", "flagged", 0, 0, &fid) == 0);
        {
            struct lkl_bridge_request g;
            unsigned k;
            int found = 0;

            for (k = 0; k < LKL_BRIDGE_MAX_EP; k++) {
                memset(&g, 0, sizeof(g));
                g.handle = k;
                if (call(LKL_BRIDGE_OP_EP_GET, &g) == 0 && g.result_handle == fid) {
                    CHECK(g.flags == LKL_BRIDGE_EP_F_NO_MEMFD);
                    found = 1;
                }
            }
            CHECK(found);
        }
        CHECK(remove_ep(fid) == 0);
        add_flags = 2;
        CHECK(add_ep("/run/lkl-bridge/flagged", "flagged", 0, 0, NULL) == LKL_EINVAL);
        add_flags = 0;
    }
    lkl_win_stats_get(&ws);
    CHECK(ws.slots_live == 0 && shm_mappings == 0);
    CHECK(b_close(h) == 0);
    close(sfd);
    munmap(srv, 8300);

    /* a read-only object */
    h = b_open(wl, &e);
    sfd = srv_accept(lfd);
    mfd = memfd_create("shmro", 0);
    CHECK(ftruncate(mfd, 4096) == 0);
    {
        char path[64];

        snprintf(path, sizeof(path), "/proc/self/fd/%d", mfd);
        mfd_ro = open(path, O_RDONLY);
    }
    CHECK(mfd_ro >= 0 && srv_send_fds(sfd, "RO", 2, &mfd_ro, 1) == 0);
    close(mfd_ro);
    close(mfd);
    CHECK(recv_rights_blocking(h, buf, rt, &nr) == 2 && nr == 1 && (rt[0].flags & 1));
    {
        void *pg = NULL;

        CHECK(lkl_win_page(rt[0].address, 1, &pg) == 0 && lkl_win_page(rt[0].address, 3, &pg) == -13);
        {
            struct lkl_bridge_request kr = { .offset = rt[0].address, .flags = 1 };

            CHECK(call(LKL_BRIDGE_OP_WIN_KADDR, &kr) == 0 && kr.address == rt[0].address);
            kr.flags = 2;
            CHECK(call(LKL_BRIDGE_OP_WIN_KADDR, &kr) == -13);                          /* write to a read-only object */
        }
    }
    CHECK(b_close(h) == 0);                                                            /* the slot outlives the connection until Linux releases it */
    lkl_win_stats_get(&ws);
    CHECK(ws.slots_live == 1);
    CHECK(lkl_win_release(rt[0].handle) == 0);
    close(sfd);

    /* a descriptor the bridge cannot carry: a pipe READ end (a pipe write end becomes a relay, see test_relays).  The connection is reset, our table keeps nothing. */
    {
        int pf[2], before;

        h = b_open(wl, &e);
        sfd = srv_accept(lfd);
        CHECK(pipe(pf) == 0);
        before = fd_count();
        CHECK(srv_send_fds(sfd, "PIPE", 4, &pf[0], 1) == 0);
        CHECK(recv_rights_blocking(h, buf, rt, &nr) == -LX_ECONNRESET && nr == 0);
        CHECK(b_recv(h, buf, 8) == -LX_ECONNRESET && b_send(h, "x", 1) == -LX_ECONNRESET);
        CHECK(fd_count() == before);                                                   /* the received descriptor was closed in OUR table */
        CHECK(b_close(h) == 0);
        close(pf[0]);
        close(pf[1]);
        close(sfd);
    }
    /* a descriptor with nothing to share (wlroots: /dev/null in wl_keyboard.keymap NO_KEYMAP): an inert right, the connection lives; a file WITH content is still refused */
    {
        int nul = open("/dev/null", O_RDONLY), full, before;
        char tmp[] = "/tmp/lklbr-fullXXXXXX";
        struct lkl_bridge_stats s1 = stats();

        CHECK(nul >= 0);
        h = b_open(wl, &e);
        sfd = srv_accept(lfd);
        before = fd_count();
        CHECK(srv_send_fds(sfd, "NOKEY", 5, &nul, 1) == 0);
        CHECK(recv_rights_blocking(h, buf, rt, &nr) == 5 && nr == 1 && rt[0].kind == LKL_BRIDGE_RIGHT_INERT && rt[0].handle == 0);
        CHECK(fd_count() == before);                                                   /* the received descriptor was closed in OUR table */
        CHECK(stats().rights_inert == s1.rights_inert + 1 && stats().rights_rejected == s1.rights_rejected);
        CHECK(write(sfd, "AGAIN", 5) == 5);                                            /* nothing was reset */
        CHECK(recv_rights_blocking(h, buf, rt, &nr) == 5 && nr == 0 && memcmp(buf, "AGAIN", 5) == 0);
        CHECK(b_send(h, "back", 4) == 4);
        CHECK(b_close(h) == 0);
        close(sfd);
        h = b_open(wl, &e);
        sfd = srv_accept(lfd);
        full = mkstemp(tmp);
        CHECK(full >= 0 && write(full, "content", 7) == 7);
        unlink(tmp);
        before = fd_count();
        CHECK(srv_send_fds(sfd, "FULL", 4, &full, 1) == 0);
        CHECK(recv_rights_blocking(h, buf, rt, &nr) == -LX_ECONNRESET && nr == 0);
        CHECK(fd_count() == before);
        CHECK(stats().rights_inert == s1.rights_inert + 1 && stats().rights_rejected == s1.rights_rejected + 1);
        CHECK(b_close(h) == 0);
        close(full);
        close(nul);
        close(sfd);
    }
    /* too many descriptors in one message */
    {
        int many[LKL_BRIDGE_MAX_RIGHTS + 2];

        h = b_open(wl, &e);
        sfd = srv_accept(lfd);
        for (i = 0; i < LKL_BRIDGE_MAX_RIGHTS + 2; i++) {
            many[i] = memfd_create("m", 0);
            CHECK(ftruncate(many[i], 4096) == 0);
        }
        CHECK(srv_send_fds(sfd, "MANY", 4, many, LKL_BRIDGE_MAX_RIGHTS + 2) == 0 || 1);
        for (i = 0; i < LKL_BRIDGE_MAX_RIGHTS + 2; i++)
            close(many[i]);
        e = recv_rights_blocking(h, buf, rt, &nr);
        CHECK(e == -LX_ECONNRESET && nr == 0);
        lkl_win_stats_get(&ws);
        CHECK(ws.slots_live == 0);
        CHECK(b_close(h) == 0);
        close(sfd);
    }
    /* a slot that does not exist cannot be sent */
    {
        h = b_open(wl, &e);
        sfd = srv_accept(lfd);
        CHECK(b_send_rights(h, "Z", 1, &(struct lkl_bridge_right){ .kind = LKL_BRIDGE_RIGHT_SHM, .handle = 0x12345 }, 1) == -LX_ECONNRESET);
        CHECK(b_close(h) == 0);
        close(sfd);
    }
    close(lfd);
    srv_unlink("wl0");
    CHECK(mbufs_live == 0 && shm_mappings == 0);
    CHECK(fd_count() == fds0);
    CHECK(stats().conns_live == 0 && stats().window_slots == 0);
}

/* ---- pipe relays (RELAY_*): the clipboard between a nested compositor and the outer one ------------------------------------------------ */

#define RLEN (100 * 1024)
#define TO_GUEST LKL_BRIDGE_RELAY_DIR_TO_GUEST
#define TO_SERVER LKL_BRIDGE_RELAY_DIR_TO_SERVER

static int b_relay_open(unsigned long conn, unsigned dir, unsigned long *rh)
{
    struct lkl_bridge_request r = { .handle = conn, .flags = dir };
    int e = call(LKL_BRIDGE_OP_RELAY_OPEN, &r);

    *rh = e == 0 ? r.result_handle : 0;
    return e;
}
static int b_relay_read(unsigned long rh, void *b, unsigned long n)
{
    struct lkl_bridge_request r = { .handle = rh, .buffer = b, .length = n };

    return call(LKL_BRIDGE_OP_RELAY_READ, &r);
}
static int b_relay_write(unsigned long rh, const void *b, unsigned long n)
{
    struct lkl_bridge_request r = { .handle = rh, .buffer = (void *)b, .length = n };

    return call(LKL_BRIDGE_OP_RELAY_WRITE, &r);
}
static int b_relay_close(unsigned long rh)
{
    struct lkl_bridge_request r = { .handle = rh };

    return call(LKL_BRIDGE_OP_RELAY_CLOSE, &r);
}
/* SEND n bytes carrying the relay `rh` (direction `dir`) as a RELAY right. */
static int b_send_relay(unsigned long h, const void *b, unsigned long n, unsigned long rh, unsigned dir)
{
    struct lkl_bridge_right rt = { .kind = LKL_BRIDGE_RIGHT_RELAY, .flags = dir, .handle = rh };

    return b_send_rights(h, b, n, &rt, 1);
}
/* The server's side of a SEND with one descriptor: the data (returns its length) and the received descriptor. */
static int srv_recv_fd(int sfd, char *buf, size_t n, int *fdp)
{
    struct iovec v = { buf, n };
    char cb[CMSG_SPACE(sizeof(int) * 4)];
    struct msghdr mh = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof(cb) };
    struct pollfd p = { sfd, POLLIN, 0 };
    struct cmsghdr *cm;
    ssize_t got;

    *fdp = -1;
    if (poll(&p, 1, 2000) <= 0)
        return -1;
    got = recvmsg(sfd, &mh, 0);
    for (cm = CMSG_FIRSTHDR(&mh); cm != NULL; cm = CMSG_NXTHDR(&mh, cm))
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS)
            memcpy(fdp, CMSG_DATA(cm), sizeof(int));
    return (int)got;
}
/* RELAY_READ until EOF or an error; returns the bytes read, *last = 0 on EOF.  No CHECK: worker threads use it. */
static long relay_slurp(unsigned long rh, unsigned char *out, size_t cap, int *last, int *maxchunk)
{
    static __thread unsigned char tmp[65536];
    size_t got = 0;
    int spins = 0, r;

    *maxchunk = 0;
    for (;;) {
        r = b_relay_read(rh, tmp, sizeof(tmp));
        if (r > 0) {
            if (r > *maxchunk)
                *maxchunk = r;
            if (got + (size_t)r <= cap)
                memcpy(out + got, tmp, (size_t)r);
            got += (size_t)r;
            spins = 0;
        } else if (r == -LX_EAGAIN) {
            if (++spins > 5000) {
                *last = -999;
                return (long)got;
            }
            usleep(1000);
        } else {
            *last = r;
            return (long)got;
        }
    }
}
/* RELAY_WRITE all of data (a full pipe answers -EAGAIN: the guest thread's retry); returns the bytes taken, *last = 0 or the error. */
static long relay_push(unsigned long rh, const unsigned char *data, size_t len, int *last)
{
    size_t off = 0;
    int spins = 0, r;

    *last = 0;
    while (off < len) {
        r = b_relay_write(rh, data + off, len - off);
        if (r > 0) {
            off += (size_t)r;
            spins = 0;
        } else if (r == -LX_EAGAIN) {
            if (++spins > 5000) {
                *last = -999;
                break;
            }
            usleep(1000);
        } else {
            *last = r;
            break;
        }
    }
    return (long)off;
}

struct feed { int fd; const unsigned char *data; size_t len; };
static void *feed_main(void *p)                              /* the server writes its end, then closes it */
{
    struct feed *f = p;
    size_t off = 0;

    while (off < f->len) {
        ssize_t n = write(f->fd, f->data + off, f->len - off);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        off += (size_t)n;
    }
    close(f->fd);
    return NULL;
}
struct drain { int fd; unsigned char *buf; size_t cap, got; };
static void *drain_main(void *p)                             /* a reader of the server's end: until EOF */
{
    struct drain *d = p;

    for (;;) {
        ssize_t n = read(d->fd, d->buf + d->got, d->cap - d->got);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        d->got += (size_t)n;
    }
    return NULL;
}

static unsigned long rconn(unsigned ep, int lfd, int *sfd)
{
    int e;
    unsigned long h = b_open(ep, &e);

    CHECK(h != 0);
    *sfd = h ? srv_accept(lfd) : -1;
    CHECK(*sfd >= 0);
    return h;
}

/* The guest sends a Linux pipe WRITE end (KWin in wl_data_offer.receive): the server writes its end, the core reads the other and hands the bytes to the guest. */
static void test_relay_to_guest(unsigned ep, int lfd)
{
    int sfd, bfd = -1, fds0 = fd_count(), last = 0, maxchunk = 0, i;
    unsigned long h, rh;
    char buf[16];
    unsigned char *src = malloc(RLEN), *dst = malloc(RLEN);
    struct feed f;
    pthread_t th;
    struct lkl_bridge_stats s0 = stats();
    long got;

    for (i = 0; i < RLEN; i++)
        src[i] = (unsigned char)(i * 13 + 5);
    h = rconn(ep, lfd, &sfd);
    CHECK(b_relay_open(h, 0, &rh) == -LX_EINVAL && b_relay_open(h, 3, &rh) == -LX_EINVAL);
    CHECK(b_relay_open(h, TO_GUEST, &rh) == 0 && rh != 0);
    CHECK(stats().relays_opened == s0.relays_opened + 1 && stats().upcalls_armed == s0.upcalls_armed + 3);   /* the connection's two and the relay's receive upcall */
    CHECK(b_relay_read(rh, buf, sizeof(buf)) == -LX_EAGAIN);                       /* the server has not got its end yet */
    CHECK(b_relay_write(rh, "x", 1) == -LX_EINVAL);                                /* only the other direction writes */
    CHECK(b_send_relay(h, "OFFER", 5, rh, TO_GUEST) == 5);
    CHECK(srv_recv_fd(sfd, buf, sizeof(buf), &bfd) == 5 && memcmp(buf, "OFFER", 5) == 0 && bfd >= 0);
    CHECK(stats().rights_out == s0.rights_out + 1);
    f.fd = bfd;
    f.data = src;
    f.len = RLEN;
    data_irq_moved_pred_base = __atomic_load_n(&irq_calls[5], __ATOMIC_SEQ_CST);
    CHECK(pthread_create(&th, NULL, feed_main, &f) == 0);
    got = relay_slurp(rh, dst, RLEN, &last, &maxchunk);
    pthread_join(th, NULL);
    CHECK(got == RLEN && last == 0 && memcmp(src, dst, RLEN) == 0);                 /* the bytes, then EOF */
    CHECK(maxchunk <= 16384 && maxchunk > 0);
    CHECK(wait_for(data_irq_moved, 1000));                                        /* the receive upcall of the relay's socket raised the data irq */
    CHECK(b_relay_read(rh, buf, sizeof(buf)) == 0);                               /* and it stays EOF */
    CHECK(stats().relay_bytes_to_guest == s0.relay_bytes_to_guest + RLEN);
    CHECK(b_relay_close(rh) == 0);
    CHECK(b_relay_close(rh) == -LX_EBADF && b_relay_read(rh, buf, 1) == -LX_EBADF && b_relay_write(rh, "x", 1) == -LX_EBADF);
    CHECK(stats().relays_closed == s0.relays_closed + 1 && stats().upcalls_armed == s0.upcalls_armed + 2);
    CHECK(stats().relays_rejected == s0.relays_rejected && stats().rights_rejected == s0.rights_rejected);
    CHECK(b_close(h) == 0);
    close(sfd);
    CHECK(stats().conns_live == s0.conns_live && fd_count() == fds0);
    free(src);
    free(dst);
}

/* The guest sends a Linux pipe READ end: the guest thread feeds the core with RELAY_WRITE, the server reads its end. */
static void test_relay_to_server(unsigned ep, int lfd)
{
    int sfd, bfd = -1, fds0 = fd_count(), last = 0, i;
    unsigned long h, rh;
    char buf[16];
    unsigned char *src = malloc(RLEN), *dst = malloc(RLEN);
    struct drain d;
    pthread_t th;
    struct lkl_bridge_stats s0 = stats();

    for (i = 0; i < RLEN; i++)
        src[i] = (unsigned char)(i * 7 + 11);
    h = rconn(ep, lfd, &sfd);
    CHECK(b_relay_open(h, TO_SERVER, &rh) == 0 && rh != 0);
    CHECK(stats().upcalls_armed == s0.upcalls_armed + 2);                          /* no upcall for a relay the core only writes */
    CHECK(b_send_relay(h, "SINK", 4, rh, TO_SERVER) == 4);
    CHECK(srv_recv_fd(sfd, buf, sizeof(buf), &bfd) == 4 && memcmp(buf, "SINK", 4) == 0 && bfd >= 0);
    CHECK(b_relay_read(rh, buf, sizeof(buf)) == -LX_EINVAL);                       /* a write-only relay */
    CHECK(b_relay_write(rh, NULL, 4) == -LX_EINVAL && b_relay_write(rh, buf, 0) == -LX_EINVAL);
    d.fd = bfd;
    d.buf = dst;
    d.cap = RLEN;
    d.got = 0;
    CHECK(pthread_create(&th, NULL, drain_main, &d) == 0);
    CHECK(relay_push(rh, src, RLEN, &last) == RLEN && last == 0);
    CHECK(b_relay_close(rh) == 0);                                                /* the server's reader sees EOF */
    pthread_join(th, NULL);
    CHECK(d.got == RLEN && memcmp(src, dst, RLEN) == 0);
    CHECK(stats().relay_bytes_to_server == s0.relay_bytes_to_server + RLEN);
    CHECK(stats().relays_opened == s0.relays_opened + 1 && stats().relays_closed == s0.relays_closed + 1);
    close(bfd);
    CHECK(b_close(h) == 0);
    close(sfd);
    CHECK(stats().conns_live == s0.conns_live && fd_count() == fds0);
    free(src);
    free(dst);
}

/* The server sends a pipe write end (wl_data_source.send): a relay the guest feeds; refused shapes reset, with the relays of the connection. */
static void relay_reject_case(unsigned ep, int lfd, int kind)
{
    int sfd, pf[2], other[2] = { -1, -1 }, bad = -1, fdn = fd_count();
    unsigned long h, rh, rh2;
    char buf[64], tmp[] = "/tmp/lklbr-woXXXXXX";
    struct lkl_bridge_right rt[LKL_BRIDGE_MAX_RIGHTS];
    unsigned nr = 0;
    struct lkl_bridge_stats s0 = stats();

    h = rconn(ep, lfd, &sfd);
    CHECK(pipe(pf) == 0);                                                          /* message one: an acceptable pipe write end */
    CHECK(srv_send_fds(sfd, "ONE", 3, &pf[1], 1) == 0);
    close(pf[1]);
    CHECK(recv_rights_blocking(h, buf, rt, &nr) == 3 && nr == 1 && rt[0].kind == LKL_BRIDGE_RIGHT_RELAY);
    rh = rt[0].handle;
    if (kind == 0) {                                                               /* a pipe READ end */
        CHECK(pipe(other) == 0);
        bad = other[0];
    } else if (kind == 1) {                                                        /* a socket */
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, other) == 0);
        bad = other[0];
    } else {                                                                       /* a write-only regular file with content: not a pipe (a positional write works) */
        char path[64];
        int t = mkstemp(tmp);

        CHECK(t >= 0 && write(t, "content", 7) == 7);
        snprintf(path, sizeof(path), "/proc/self/fd/%d", t);
        bad = open(path, O_WRONLY);
        CHECK(bad >= 0);
        unlink(tmp);
        close(t);
    }
    CHECK(srv_send_fds(sfd, "TWO", 3, &bad, 1) == 0);
    CHECK(recv_rights_blocking(h, buf, rt, &nr) == -LX_ECONNRESET && nr == 0);
    CHECK(stats().rights_rejected == s0.rights_rejected + 1 && stats().relays_rejected == s0.relays_rejected);   /* a shape violation, not the limit */
    CHECK(b_relay_write(rh, "x", 1) == -LX_ECONNRESET);                            /* the relay of message one went with the connection */
    CHECK(b_relay_open(h, TO_GUEST, &rh2) == -LX_ECONNRESET && b_send(h, "x", 1) == -LX_ECONNRESET);
    CHECK(stats().relays_opened == s0.relays_opened + 1 && stats().relays_closed == s0.relays_closed + 1);
    CHECK(mbufs_live == 0);
    CHECK(b_relay_close(rh) == 0);                                                 /* a dead record is retired by the guest's close */
    CHECK(b_close(h) == 0);
    close(pf[0]);
    if (other[0] >= 0)
        close(other[0]);
    if (other[1] >= 0)
        close(other[1]);
    if (kind == 2)
        close(bad);
    close(sfd);
    CHECK(fd_count() == fdn);                                                      /* every received descriptor was closed in OUR table, or by its relay */
}

static void test_relay_from_server(unsigned ep, int lfd)
{
    int sfd, pf[2], fds0 = fd_count(), last = 0, i;
    unsigned long h, rh, gone;
    char buf[64];
    struct lkl_bridge_right rt[LKL_BRIDGE_MAX_RIGHTS];
    unsigned nr = 0;
    unsigned char *src = malloc(RLEN), *dst = malloc(RLEN);
    struct drain d;
    pthread_t th;
    struct lkl_bridge_stats s0 = stats();

    for (i = 0; i < RLEN; i++)
        src[i] = (unsigned char)(i * 3 + 1);
    h = rconn(ep, lfd, &sfd);
    CHECK(pipe(pf) == 0);
    CHECK(srv_send_fds(sfd, "DATA", 4, &pf[1], 1) == 0);
    close(pf[1]);                                                                  /* the core's descriptor is the only writer from here */
    CHECK(recv_rights_blocking(h, buf, rt, &nr) == 4 && memcmp(buf, "DATA", 4) == 0);
    CHECK(nr == 1 && rt[0].kind == LKL_BRIDGE_RIGHT_RELAY && rt[0].flags == LKL_BRIDGE_RELAY_DIR_TO_SERVER && rt[0].handle != 0 && rt[0].address == 0 && rt[0].length == 0);
    rh = rt[0].handle;
    CHECK(stats().relays_opened == s0.relays_opened + 1 && stats().rights_in == s0.rights_in + 1 && stats().rights_rejected == s0.rights_rejected);
    CHECK(stats().upcalls_armed == s0.upcalls_armed + 2);                          /* nothing arms an upcall for a pipe end */
    CHECK(b_relay_read(rh, buf, sizeof(buf)) == -LX_EINVAL);                       /* the server's end is only written */
    d.fd = pf[0];
    d.buf = dst;
    d.cap = RLEN;
    d.got = 0;
    CHECK(pthread_create(&th, NULL, drain_main, &d) == 0);
    CHECK(relay_push(rh, src, RLEN, &last) == RLEN && last == 0);                 /* the host reader drains the pipe while the guest side writes */
    CHECK(b_relay_close(rh) == 0);                                                /* EOF for the outer reader */
    pthread_join(th, NULL);
    CHECK(d.got == RLEN && memcmp(src, dst, RLEN) == 0);
    CHECK(stats().relay_bytes_to_server == s0.relay_bytes_to_server + RLEN && stats().relays_closed == s0.relays_closed + 1);
    close(pf[0]);
    /* the outer reader is already gone: WRITE says EPIPE, again and again, and the connection is untouched */
    CHECK(pipe(pf) == 0);
    close(pf[0]);
    CHECK(srv_send_fds(sfd, "GONE", 4, &pf[1], 1) == 0);
    close(pf[1]);
    CHECK(recv_rights_blocking(h, buf, rt, &nr) == 4 && nr == 1 && rt[0].kind == LKL_BRIDGE_RIGHT_RELAY);
    gone = rt[0].handle;
    CHECK(b_relay_write(gone, "x", 1) == -LX_EPIPE && b_relay_write(gone, "x", 1) == -LX_EPIPE);
    CHECK(b_send(h, "alive", 5) == 5 && write(sfd, "ok", 2) == 2);
    CHECK(recv_rights_blocking(h, buf, rt, &nr) == 2 && nr == 0);
    CHECK(b_relay_close(gone) == 0);
    CHECK(b_close(h) == 0);
    close(sfd);
    CHECK(stats().relays_opened == stats().relays_closed + s0.relays_opened - s0.relays_closed && fd_count() == fds0);
    free(src);
    free(dst);
    relay_reject_case(ep, lfd, 0);
    relay_reject_case(ep, lfd, 1);
    relay_reject_case(ep, lfd, 2);
}

/* The parent connection goes while three relays are in flight: every op answers ECONNRESET, every native end is closed, the counters balance. */
static void test_relay_parent_close(unsigned ep, int lfd)
{
    int sfd, b1 = -1, b2 = -1, pf[2], fds0 = fd_count();
    unsigned long h, r1, r2, r3;
    char buf[64];
    struct lkl_bridge_right rt[LKL_BRIDGE_MAX_RIGHTS];
    unsigned nr = 0;
    struct lkl_bridge_stats s0 = stats();
    long up0 = upcalls_set, fl0 = files_live;

    h = rconn(ep, lfd, &sfd);
    CHECK(b_relay_open(h, TO_GUEST, &r1) == 0 && b_send_relay(h, "1", 1, r1, TO_GUEST) == 1 && srv_recv_fd(sfd, buf, sizeof(buf), &b1) == 1);
    CHECK(b_relay_open(h, TO_SERVER, &r2) == 0 && b_send_relay(h, "2", 1, r2, TO_SERVER) == 1 && srv_recv_fd(sfd, buf, sizeof(buf), &b2) == 1);
    CHECK(pipe(pf) == 0 && srv_send_fds(sfd, "3", 1, &pf[1], 1) == 0);
    close(pf[1]);
    CHECK(recv_rights_blocking(h, buf, rt, &nr) == 1 && nr == 1 && rt[0].kind == LKL_BRIDGE_RIGHT_RELAY);
    r3 = rt[0].handle;
    CHECK(stats().relays_opened == s0.relays_opened + 3 && stats().upcalls_armed == s0.upcalls_armed + 3);
    CHECK(b_close(h) == 0);                                                        /* the parent, with the three in flight */
    CHECK(b_relay_read(r1, buf, sizeof(buf)) == -LX_ECONNRESET);
    CHECK(b_relay_write(r2, "x", 1) == -LX_ECONNRESET);
    CHECK(b_relay_write(r3, "x", 1) == -LX_ECONNRESET);
    CHECK(stats().relays_closed == s0.relays_closed + 3 && stats().upcalls_armed == s0.upcalls_armed && stats().conns_live == s0.conns_live);
    CHECK(upcalls_set == up0 && files_live == fl0);
    CHECK(read(b1, buf, sizeof(buf)) == 0 && read(b2, buf, sizeof(buf)) == 0 && read(pf[0], buf, sizeof(buf)) == 0);   /* the ends the core held are closed: EOF everywhere */
    CHECK(b_relay_close(r1) == 0 && b_relay_close(r2) == 0 && b_relay_close(r3) == 0);            /* the guest retires what it finds */
    CHECK(b_relay_close(r1) == -LX_EBADF && b_relay_read(r1, buf, 1) == -LX_EBADF);
    CHECK(stats().relays_closed == s0.relays_closed + 3);                          /* closed exactly once */
    close(b1);
    close(b2);
    close(pf[0]);
    close(sfd);
    CHECK(fd_count() == fds0);
}

static void test_relay_limits(unsigned ep, int lfd)
{
    int sfd[5], fds0 = fd_count(), c, k, ebadf = 0, reset = 0, e, i, pf[9][2], wfd[9];
    unsigned long h[5], rh[4][8], extra, hh;
    char buf[64];
    struct lkl_bridge_right rt[LKL_BRIDGE_MAX_RIGHTS];
    unsigned nr = 0;
    struct lkl_bridge_stats s0 = stats(), s1;

    for (c = 0; c < 4; c++) {
        h[c] = rconn(ep, lfd, &sfd[c]);
        for (k = 0; k < 8; k++)
            CHECK(b_relay_open(h[c], (k & 1) ? TO_SERVER : TO_GUEST, &rh[c][k]) == 0);
    }
    CHECK(stats().relays_opened == s0.relays_opened + 32 && stats().relays_rejected == s0.relays_rejected);
    CHECK(b_relay_open(h[0], TO_GUEST, &extra) == -LX_EMFILE);                     /* the 9th of one connection */
    CHECK(stats().relays_rejected == s0.relays_rejected + 1 && stats().relays_opened == s0.relays_opened + 32);
    h[4] = rconn(ep, lfd, &sfd[4]);
    CHECK(b_relay_open(h[4], TO_GUEST, &extra) == -LX_EMFILE);                     /* the 33rd in total */
    CHECK(stats().relays_rejected == s0.relays_rejected + 2);
    CHECK(b_close(h[1]) == 0);                                                     /* its eight go at once... */
    CHECK(b_relay_open(h[4], TO_GUEST, &extra) == 0);                              /* ...and the quota is free again (a dead record is reused) */
    for (k = 0; k < 8; k++) {
        e = b_relay_read(rh[1][k], buf, 1);
        ebadf += e == -LX_EBADF;
        reset += e == -LX_ECONNRESET;
    }
    CHECK(ebadf == 1 && reset == 7);                                               /* exactly one dead record was reused: its old handle is stale now */
    s1 = stats();
    CHECK(s1.relays_opened - s1.relays_closed == s0.relays_opened - s0.relays_closed + 25);
    for (c = 0; c < 5; c++) {
        if (c != 1)
            CHECK(b_close(h[c]) == 0);
        close(sfd[c]);
    }
    for (c = 0; c < 4; c++)
        for (k = 0; k < 8; k++)
            CHECK(b_relay_close(rh[c][k]) == 0 || b_relay_close(rh[c][k]) == -LX_EBADF);
    CHECK(b_relay_close(extra) == 0);                                              /* h[4]'s relay died with its connection: a dead record, retired by this close */
    s1 = stats();
    CHECK(s1.relays_opened - s1.relays_closed == s0.relays_opened - s0.relays_closed && s1.conns_live == s0.conns_live && s1.upcalls_armed == s0.upcalls_armed);
    CHECK(fd_count() == fds0);
    /* nine pipe write ends in one message: the ninth is over the connection's limit, so the whole message is refused and the eight adopted go with the connection */
    s0 = stats();
    hh = rconn(ep, lfd, &sfd[0]);
    for (i = 0; i < 9; i++) {
        CHECK(pipe(pf[i]) == 0);
        wfd[i] = pf[i][1];
    }
    CHECK(srv_send_fds(sfd[0], "NINE", 4, wfd, 9) == 0);
    for (i = 0; i < 9; i++) {
        close(pf[i][0]);
        close(pf[i][1]);
    }
    CHECK(recv_rights_blocking(hh, buf, rt, &nr) == -LX_ECONNRESET && nr == 0);
    s1 = stats();
    CHECK(s1.relays_rejected == s0.relays_rejected + 1 && s1.rights_rejected == s0.rights_rejected + 1);
    CHECK(s1.relays_opened == s0.relays_opened + 8 && s1.relays_closed == s0.relays_closed + 8);
    CHECK(mbufs_live == 0);
    CHECK(b_close(hh) == 0);
    close(sfd[0]);
    CHECK(fd_count() == fds0);
}

/* A relay right that does not name a live relay of THIS connection, in the right direction, once, is a violation: reset. */
static void test_relay_bad_rights(unsigned ep, int lfd)
{
    int c, fds0 = fd_count(), sfd, sfd2 = -1;
    char buf[8];
    struct lkl_bridge_stats s0 = stats();

    for (c = 0; c < 5; c++) {
        unsigned long h = rconn(ep, lfd, &sfd), r1, r2 = 0, h2 = 0;
        struct lkl_bridge_right two[2];
        int r;

        CHECK(b_relay_open(h, TO_GUEST, &r1) == 0);
        switch (c) {
        case 0: r = b_send_relay(h, "x", 1, 0x12345, TO_GUEST); break;            /* no such handle */
        case 1: r = b_send_relay(h, "x", 1, r1, TO_SERVER); break;                /* the other direction */
        case 2:                                                                    /* another connection's relay */
            h2 = rconn(ep, lfd, &sfd2);
            CHECK(b_relay_open(h2, TO_GUEST, &r2) == 0);
            r = b_send_relay(h, "x", 1, r2, TO_GUEST);
            break;
        case 3:                                                                    /* the same relay twice in one message */
            two[0] = (struct lkl_bridge_right){ .kind = LKL_BRIDGE_RIGHT_RELAY, .flags = TO_GUEST, .handle = r1 };
            two[1] = two[0];
            r = b_send_rights(h, "x", 1, two, 2);
            break;
        default:                                                                   /* a relay that was closed */
            CHECK(b_relay_close(r1) == 0);
            r = b_send_relay(h, "x", 1, r1, TO_GUEST);
            break;
        }
        CHECK(r == -LX_ECONNRESET);
        CHECK(stats().relays_rejected == s0.relays_rejected + (unsigned)c + 1 && stats().rights_rejected == s0.rights_rejected + (unsigned)c + 1);
        CHECK(b_send(h, "y", 1) == -LX_ECONNRESET);
        if (c < 4)
            CHECK(b_relay_read(r1, buf, sizeof(buf)) == -LX_ECONNRESET);           /* dead with its connection */
        if (c == 2) {
            CHECK(b_relay_read(r2, buf, sizeof(buf)) == -LX_EAGAIN);               /* the other connection's relay was not touched */
            CHECK(b_relay_close(r2) == 0 && b_close(h2) == 0);
            close(sfd2);
        }
        if (c < 4)
            CHECK(b_relay_close(r1) == 0);
        CHECK(b_close(h) == 0);
        close(sfd);
    }
    CHECK(stats().relays_opened - stats().relays_closed == s0.relays_opened - s0.relays_closed && stats().conns_live == s0.conns_live);
    CHECK(fd_count() == fds0);
}

/* A full connection socket answers EAGAIN to a SEND that carries a relay: the peer end stays ours for the retry; a SEND that fails for good drops the relay. */
static void test_relay_send_failures(unsigned ep, int lfd)
{
    int sfd, bfd = -1, fds0 = fd_count(), r, i;
    unsigned long h, rh;
    char buf[65536], one[8];
    long sent = 0, drained = 0;
    struct lkl_bridge_stats s0 = stats();

    h = rconn(ep, lfd, &sfd);
    CHECK(b_relay_open(h, TO_GUEST, &rh) == 0);
    memset(buf, 0x5a, sizeof(buf));
    for (;;) {
        r = b_send(h, buf, sizeof(buf));
        if (r > 0)
            sent += r;
        if (r <= 0 || sent > (64l << 20))
            break;
    }
    CHECK(r == -LX_EAGAIN && sent > 0);
    CHECK(b_send_relay(h, "R", 1, rh, TO_GUEST) == -LX_EAGAIN);                    /* full */
    CHECK(b_relay_read(rh, one, sizeof(one)) == -LX_EAGAIN);                       /* the relay is still live: nothing to read, not EBADF */
    for (i = 0; i < 100000 && drained < sent; i++) {
        ssize_t g = read(sfd, buf, sizeof(buf));

        if (g > 0)
            drained += g;
        else
            usleep(100);
    }
    CHECK(drained == sent);
    for (i = 0; i < 3000 && (r = b_send_relay(h, "R", 1, rh, TO_GUEST)) == -LX_EAGAIN; i++)
        usleep(1000);
    CHECK(r == 1);                                                                 /* the retry carries the same right: the server gets its end */
    CHECK(srv_recv_fd(sfd, one, sizeof(one), &bfd) == 1 && one[0] == 'R' && bfd >= 0);
    close(bfd);
    CHECK(b_relay_close(rh) == 0);
    /* the server is gone: the SEND fails for good and takes the relay with it */
    CHECK(b_relay_open(h, TO_SERVER, &rh) == 0);
    close(sfd);
    r = b_send_relay(h, "R", 1, rh, TO_SERVER);
    CHECK(r == -LX_EPIPE || r == -LX_ECONNRESET);
    CHECK(b_relay_write(rh, "x", 1) == -LX_EBADF && b_relay_close(rh) == -LX_EBADF);
    CHECK(stats().relays_opened == s0.relays_opened + 2 && stats().relays_closed == s0.relays_closed + 2);
    CHECK(b_close(h) == 0);
    CHECK(stats().conns_live == s0.conns_live && stats().upcalls_armed == s0.upcalls_armed && fd_count() == fds0);
}

/* No relay imports (or a failing socketpair): a relay is refused cleanly and a pipe from the server resets the connection as before the relay existed. */
static void test_relay_unavailable(unsigned ep, int lfd)
{
    int sfd, pf[2], fds0 = fd_count();
    unsigned long h, rh;
    char buf[64];
    struct lkl_bridge_right rt[LKL_BRIDGE_MAX_RIGHTS];
    unsigned nr = 0;
    void *sp = (void *)lkl_core_imports.kern_socketpair, *wv = (void *)lkl_core_imports.kern_writev;
    struct lkl_bridge_stats s0 = stats();

    h = rconn(ep, lfd, &sfd);
    __atomic_store_n(&mock_sp_fail, 24, __ATOMIC_RELEASE);                         /* EMFILE */
    CHECK(b_relay_open(h, TO_GUEST, &rh) == -LX_EMFILE);
    __atomic_store_n(&mock_sp_fail, 0, __ATOMIC_RELEASE);
    CHECK(stats().relays_opened == s0.relays_opened && stats().relays_rejected == s0.relays_rejected && fd_count() == fds0 + 2);   /* the server's connection pair: no relay descriptor */
    lkl_core_imports.kern_socketpair = NULL;
    CHECK(b_relay_open(h, TO_SERVER, &rh) == -LX_ENOSYS);
    CHECK(b_send(h, "alive", 5) == 5);                                             /* nothing was reset */
    lkl_core_imports.kern_socketpair = (void *)sp;
    CHECK(b_relay_open(h, TO_SERVER, &rh) == 0);
    lkl_core_imports.kern_writev = NULL;
    CHECK(b_relay_write(rh, "x", 1) == -LX_ENOSYS);                                /* a live relay whose import is gone: refused, nothing crashes (kern_readv is NULL in this whole test) */
    CHECK(pipe(pf) == 0);
    CHECK(srv_send_fds(sfd, "PIPE", 4, &pf[1], 1) == 0);
    close(pf[1]);
    CHECK(recv_rights_blocking(h, buf, rt, &nr) == -LX_ECONNRESET && nr == 0);
    lkl_core_imports.kern_writev = (void *)wv;
    CHECK(stats().rights_rejected == s0.rights_rejected + 1 && stats().relays_opened == s0.relays_opened + 1);
    CHECK(mbufs_live == 0);
    CHECK(b_relay_close(rh) == 0);                                                 /* the abort took the relay: a dead record */
    CHECK(b_close(h) == 0);
    close(pf[0]);
    close(sfd);
    CHECK(fd_count() == fds0);
}

/* Several guest threads move data through their own relays at once (the queue, the table and TSAN). */
struct rworker { unsigned long h; int sfd, iters, ok; };
static void *relay_worker(void *p)
{
    struct rworker *w = p;
    static __thread unsigned char out[50000], in[50000];
    int i;

    for (i = 0; i < w->iters; i++) {
        unsigned long rh;
        char b[8];
        int bfd = -1, last = 0, maxchunk = 0, k;
        long got;

        for (k = 0; k < (int)sizeof(out); k++)
            out[k] = (unsigned char)(i + k * 3);
        if (b_relay_open(w->h, TO_GUEST, &rh) != 0)
            return NULL;
        if (b_send_relay(w->h, "R", 1, rh, TO_GUEST) != 1 || srv_recv_fd(w->sfd, b, sizeof(b), &bfd) != 1 || bfd < 0)
            return NULL;
        if (write(bfd, out, sizeof(out)) != (ssize_t)sizeof(out)) {
            close(bfd);
            return NULL;
        }
        close(bfd);
        got = relay_slurp(rh, in, sizeof(in), &last, &maxchunk);
        if (got != (long)sizeof(in) || last != 0 || memcmp(in, out, sizeof(in)) != 0 || b_relay_close(rh) != 0)
            return NULL;
    }
    w->ok = 1;
    return NULL;
}

static void test_relay_concurrent(unsigned ep, int lfd)
{
    enum { N = 4 };
    struct rworker w[N];
    pthread_t th[N];
    int i, fds0 = fd_count();
    struct lkl_bridge_stats s0 = stats();

    for (i = 0; i < N; i++) {
        w[i].h = rconn(ep, lfd, &w[i].sfd);
        w[i].iters = 15;
        w[i].ok = 0;
    }
    for (i = 0; i < N; i++)
        CHECK(pthread_create(&th[i], NULL, relay_worker, &w[i]) == 0);
    for (i = 0; i < N; i++) {
        pthread_join(th[i], NULL);
        CHECK(w[i].ok == 1);
    }
    for (i = 0; i < N; i++) {
        CHECK(b_close(w[i].h) == 0);
        close(w[i].sfd);
    }
    CHECK(stats().relays_opened - s0.relays_opened == N * 15u && stats().relays_closed - s0.relays_closed == N * 15u);
    CHECK(stats().relay_bytes_to_guest - s0.relay_bytes_to_guest == N * 15u * 50000u);
    CHECK(stats().conns_live == s0.conns_live && stats().upcalls_armed == s0.upcalls_armed && fd_count() == fds0);
}

/* SIGPIPE.  The relay's socketpair ends have SO_NOSIGPIPE (a dead peer queues nothing).  A server pipe whose reader is gone queues SIGPIPE on the bridge thread at the adoption probe and at every
 * WRITE: the core drops it each time, so the thread's next sleeping call is never interrupted (no EINTR for the guest) and EPIPE just ends the relay. */
static void test_relay_signals(unsigned ep, int lfd)
{
    int sfd, bfd = -1, pf[2], fds0 = fd_count(), i;
    unsigned long h, rh, gone;
    char buf[64];
    struct lkl_bridge_right rt[LKL_BRIDGE_MAX_RIGHTS];
    unsigned nr = 0;
    long set0 = __atomic_load_n(&mock_nosigpipe_set, __ATOMIC_SEQ_CST), raised0 = __atomic_load_n(&mock_sigpipe_raised, __ATOMIC_SEQ_CST);
    long eintr0 = __atomic_load_n(&mock_eintr_seen, __ATOMIC_SEQ_CST);
    struct lkl_bridge_stats s0 = stats();

    h = rconn(ep, lfd, &sfd);
    /* a socketpair relay: SO_NOSIGPIPE on both ends; the server's end goes away: WRITE answers EPIPE, nothing is queued */
    CHECK(b_relay_open(h, TO_SERVER, &rh) == 0);
    CHECK(__atomic_load_n(&mock_nosigpipe_set, __ATOMIC_SEQ_CST) == set0 + 2);
    CHECK(b_send_relay(h, "S", 1, rh, TO_SERVER) == 1 && srv_recv_fd(sfd, buf, sizeof(buf), &bfd) == 1 && bfd >= 0);
    close(bfd);
    for (i = 0; i < 3; i++)
        CHECK(b_relay_write(rh, "x", 1) == -LX_EPIPE);
    CHECK(__atomic_load_n(&mock_sigpipe_raised, __ATOMIC_SEQ_CST) == raised0 && mock_sig_pending() == 0);
    CHECK(b_relay_close(rh) == 0);
    /* SO_NOSIGPIPE refused: no relay, nothing leaked, never a relay without the protection */
    __atomic_store_n(&mock_nosigpipe_fail, 22, __ATOMIC_RELEASE);
    CHECK(b_relay_open(h, TO_GUEST, &rh) == -LX_EINVAL);
    __atomic_store_n(&mock_nosigpipe_fail, 0, __ATOMIC_RELEASE);
    CHECK(stats().relays_opened == s0.relays_opened + 1 && fd_count() == fds0 + 2);
    /* a server pipe whose reader is gone: the probe's zero-byte write fails EPIPE and queues SIGPIPE, the core drops it */
    CHECK(pipe(pf) == 0);
    close(pf[0]);
    CHECK(srv_send_fds(sfd, "GONE", 4, &pf[1], 1) == 0);
    close(pf[1]);
    CHECK(recv_rights_blocking(h, buf, rt, &nr) == 4 && nr == 1 && rt[0].kind == LKL_BRIDGE_RIGHT_RELAY);
    gone = rt[0].handle;
    CHECK(__atomic_load_n(&mock_sigpipe_raised, __ATOMIC_SEQ_CST) == raised0 + 1);
    CHECK(mock_sig_pending() == 0);
    for (i = 0; i < 3; i++) {
        CHECK(b_relay_write(gone, "x", 1) == -LX_EPIPE);
        CHECK(__atomic_load_n(&mock_sigpipe_raised, __ATOMIC_SEQ_CST) == raised0 + 2 + i);
        CHECK(mock_sig_pending() == 0);
    }
    /* what a queued signal would have broken: the thread's next sleeping calls */
    CHECK(b_send(h, "alive", 5) == 5);
    CHECK(b_relay_open(h, TO_SERVER, &rh) == 0 && b_relay_close(rh) == 0);
    CHECK(__atomic_load_n(&mock_eintr_seen, __ATOMIC_SEQ_CST) == eintr0);
    CHECK(b_relay_close(gone) == 0);
    CHECK(b_close(h) == 0);
    close(sfd);
    CHECK(stats().relays_opened - stats().relays_closed == s0.relays_opened - s0.relays_closed && fd_count() == fds0);
}

/* LKL_BRIDGE_OP_POOL_STAT: the guest's regular-file pool counters are plain batched adds; a refusal is also a rejected descriptor; unknown kinds change nothing. */
static void test_pool_stat(void)
{
    static const struct { unsigned kind; unsigned long add; } adds[] = {
        { LKL_BRIDGE_POOL_STAT_OPENED, 3 }, { LKL_BRIDGE_POOL_STAT_RELEASED, 2 }, { LKL_BRIDGE_POOL_STAT_REFUSED, 4 },
        { LKL_BRIDGE_POOL_STAT_BYTES, 1ul << 33 }, { LKL_BRIDGE_POOL_STAT_SYNCS, 64 }, { LKL_BRIDGE_POOL_STAT_SKIPPED, 5 },
    };
    struct lkl_bridge_stats s0 = stats(), s1;
    struct lkl_bridge_request r;
    unsigned i;

    CHECK(LKL_BRIDGE_OP_POOL_STAT == 19);
    for (i = 0; i < sizeof(adds) / sizeof(adds[0]); i++) {
        memset(&r, 0, sizeof(r));
        r.flags = adds[i].kind;
        r.length = adds[i].add;
        CHECK(call(LKL_BRIDGE_OP_POOL_STAT, &r) == 0);
    }
    memset(&r, 0, sizeof(r));
    r.flags = LKL_BRIDGE_POOL_STAT_BYTES;
    r.length = 7;
    CHECK(call(LKL_BRIDGE_OP_POOL_STAT, &r) == 0);
    s1 = stats();
    CHECK(s1.pool_opened == s0.pool_opened + 3 && s1.pool_released == s0.pool_released + 2 && s1.pool_refused == s0.pool_refused + 4);
    CHECK(s1.pool_bytes_copied == s0.pool_bytes_copied + (1ull << 33) + 7 && s1.pool_syncs == s0.pool_syncs + 64 && s1.pool_syncs_skipped == s0.pool_syncs_skipped + 5);
    CHECK(s1.rights_rejected == s0.rights_rejected + 4 && s1.rights_in == s0.rights_in && s1.rights_out == s0.rights_out);
    CHECK(s1.errors == s0.errors && s1.calls == s0.calls);
    memset(&r, 0, sizeof(r));
    r.length = 1;
    CHECK(call(LKL_BRIDGE_OP_POOL_STAT, &r) == -LX_EINVAL);                       /* kind 0 */
    r.flags = LKL_BRIDGE_POOL_STAT_SKIPPED + 1;
    CHECK(call(LKL_BRIDGE_OP_POOL_STAT, &r) == -LX_EINVAL);
    r.flags = ~0u;
    CHECK(call(LKL_BRIDGE_OP_POOL_STAT, &r) == -LX_EINVAL);
    s0 = stats();
    CHECK(s0.pool_opened == s1.pool_opened && s0.pool_released == s1.pool_released && s0.pool_refused == s1.pool_refused && s0.rights_rejected == s1.rights_rejected);
}

static void test_relays(void)
{
    unsigned ep;
    int lfd;

    CHECK(add_ep("/run/lkl-bridge/relay-test", "rl0", 0, 6, &ep) == 0);
    lfd = srv_listen("rl0");
    test_relay_to_guest(ep, lfd);
    test_relay_to_server(ep, lfd);
    test_relay_from_server(ep, lfd);
    test_relay_parent_close(ep, lfd);
    test_relay_limits(ep, lfd);
    test_relay_bad_rights(ep, lfd);
    test_relay_send_failures(ep, lfd);
    test_relay_unavailable(ep, lfd);
    test_relay_concurrent(ep, lfd);
    test_relay_signals(ep, lfd);
    close(lfd);
    srv_unlink("rl0");
    CHECK(remove_ep(ep) == 0);
    CHECK(stats().conns_live == 0 && stats().upcalls_armed == 0 && upcalls_set == 0 && files_live == 0 && mbufs_live == 0);
}

struct worker { unsigned ep; int lfd, iters, ok; };
static void *echo_server(void *p)
{
    struct worker *w = p;
    int i;

    for (i = 0; i < w->iters; i++) {
        int c = srv_accept(w->lfd);
        char b[256];
        ssize_t n;

        if (c < 0)
            return NULL;
        while ((n = read(c, b, sizeof(b))) > 0)
            if (write(c, b, (size_t)n) != n)
                break;
        close(c);
    }
    return NULL;
}
static void *echo_client(void *p)
{
    struct worker *w = p;
    int i, e;

    for (i = 0; i < w->iters; i++) {
        unsigned long h = b_open(w->ep, &e);
        char out[200], in[200];
        int k;

        if (!h)
            return NULL;
        for (k = 0; k < 200; k++)
            out[k] = (char)(i + k);
        if (b_send(h, out, 200) != 200 || b_recv_all(h, in, 200) != 200 || memcmp(in, out, 200) != 0) {
            b_close(h);
            return NULL;
        }
        b_shutdown(h, 1);
        for (k = 0; k < 3000 && b_recv(h, in, 1) == -LX_EAGAIN; k++)
            usleep(500);
        b_close(h);
    }
    w->ok = 1;
    return NULL;
}

static void test_concurrent(void)
{
    enum { N = 6 };
    unsigned ep;
    pthread_t sv[N], cl[N];
    struct worker w[N];
    int i, fds0 = fd_count(), lfd;
    char name[16];

    CHECK(add_ep("/run/lkl-bridge/many", "m0", 0, 0, &ep) == 0);
    /* one listener, N echo acceptors would race on accept: give each client its own endpoint name instead */
    CHECK(remove_ep(ep) == 0);
    for (i = 0; i < N; i++) {
        snprintf(name, sizeof(name), "m%d", i);
        w[i].lfd = lfd = srv_listen(name);
        w[i].iters = 40;
        w[i].ok = 0;
        {
            char gp[64];

            snprintf(gp, sizeof(gp), "/run/lkl-bridge/m%d", i);
            CHECK(add_ep(gp, name, 0, 0, &w[i].ep) == 0);
        }
        pthread_create(&sv[i], NULL, echo_server, &w[i]);
        pthread_create(&cl[i], NULL, echo_client, &w[i]);
    }
    for (i = 0; i < N; i++) {
        pthread_join(cl[i], NULL);
        pthread_join(sv[i], NULL);
        CHECK(w[i].ok == 1);
        close(w[i].lfd);
        snprintf(name, sizeof(name), "m%d", i);
        srv_unlink(name);
        CHECK(remove_ep(w[i].ep) == 0);
    }
    CHECK(stats().conns_live == 0 && fd_count() == fds0);
}

static void *exit_probe(void *unused) { (void)unused; pthread_exit(NULL); }

int main(void)
{
    struct lkl_host_cfg cfg = { 0, 0, 0, 0 };
    unsigned wl, pa;
    long live_before;
    int fds0, e;
    char tmpl[] = "/tmp/lklbrXXXXXX";

    setup_mock();
    if (mkdtemp(tmpl) == NULL)
        return 2;
    snprintf(g_dir, sizeof(g_dir), "%s", tmpl);
    ki.kern_socket = (void *)m_socket; ki.kern_close = (void *)m_close; ki.kern_connectat = (void *)m_connectat;
    ki.kern_sendit = (void *)m_sendit; ki.soreceive = (void *)m_soreceive; ki.m_freem = (void *)m_m_freem;
    ki.soupcall_set = (void *)m_soupcall_set; ki.soupcall_clear = (void *)m_soupcall_clear;
    ki.fget = (void *)m_fget_ctl; ki.fdrop = (void *)m_fdrop; ki.finstall = (void *)m_finstall;
    ki.kern_setsockopt = (void *)m_setsockopt; ki.kern_shutdown = (void *)m_shutdown; ki.kern_preadv = (void *)m_preadv;
    ki.shm_map = (void *)m_shm_map; ki.shm_unmap = (void *)m_shm_unmap; ki.pmap_kextract = (void *)m_kextract;
    ki.shm_file_info = (void *)m_shm_file_info; ki.PHYS_TO_VM_PAGE = (void *)m_p2vp; ki.m_get2 = (void *)m_get2;
    ki.kern_socketpair = (void *)m_socketpair; ki.kern_writev = (void *)m_writev; ki.kern_pwritev = (void *)m_pwritev;
    ki.kern_getsockopt = (void *)m_getsockopt; ki.kern_ioctl = (void *)m_ioctl;
    kabi.k_SO_RCV = 0; kabi.k_SO_SND = 1;
    kabi.thread_td_retval = offsetof(struct mock_td, retval);
    kabi.thread_td_ucred = offsetof(struct mock_td, ucred);
    kabi.thread_td_siglist = offsetof(struct mock_td, sigpend);
    kabi.file_f_data = 0;
    kabi.uio_uio_iov = offsetof(struct muio, iov); kabi.uio_uio_iovcnt = offsetof(struct muio, iovcnt);
    kabi.uio_uio_offset = offsetof(struct muio, offset); kabi.uio_uio_resid = offsetof(struct muio, resid);
    kabi.uio_uio_segflg = offsetof(struct muio, segflg); kabi.uio_uio_rw = offsetof(struct muio, rw);
    kabi.uio_uio_td = offsetof(struct muio, td);
    kabi.mbuf_m_next = offsetof(struct mmbuf, next); kabi.mbuf_m_data = offsetof(struct mmbuf, data); kabi.mbuf_m_len = offsetof(struct mmbuf, len);
    kabi.sizeof_uio = sizeof(struct muio); kabi.sizeof_msghdr = 48; kabi.sizeof_iovec = 16;
    lkl_core_imports = ki;
    lkl_core_kabi = kabi;
    signal(SIGPIPE, SIG_IGN);
    {   /* glibc's pthread_exit dlopens libgcc_s on first use: a transient descriptor in whichever thread exits first, not a bridge leak */
        pthread_t t;

        pthread_create(&t, NULL, exit_probe, NULL);
        pthread_join(t, NULL);
    }
    pthread_create(&poller, NULL, poller_main, NULL);

    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    live_before = MOCK_LIVE();
    fds0 = fd_count();

    test_registration_and_down();
    test_endpoints(&wl, &pa);
    test_exchange(wl);
    test_async_call(wl);
    test_rights_from_server(wl);
    test_caps_and_remove();
    test_shared_memory(wl);
    test_gpu_right(wl);
    test_pool_stat();
    test_relays();
    test_churn(wl);
    test_concurrent();
    CHECK(stats().conns_live == 0 && stats().upcalls_armed == 0 && upcalls_set == 0 && files_live == 0);

    /* teardown with live native objects: the bridge thread closes them (they live in ITS table), clears upcalls, fini succeeds */
    {
        int lfd = srv_listen("wl0"), sfd;
        unsigned long h = b_open(wl, &e);

        CHECK(h != 0);
        sfd = srv_accept(lfd);
        CHECK(sfd >= 0 && stats().conns_live == 1 && upcalls_set == 2);
        {   /* two relays: one sent to the server (receive upcall armed), one never sent (its peer end is still ours): the bridge thread closes every end */
            unsigned long r1, r2;
            char b[8];
            int bfd = -1;

            CHECK(b_relay_open(h, TO_GUEST, &r1) == 0 && b_send_relay(h, "R", 1, r1, TO_GUEST) == 1);
            CHECK(srv_recv_fd(sfd, b, sizeof(b), &bfd) == 1 && bfd >= 0);
            CHECK(b_relay_open(h, TO_SERVER, &r2) == 0);
            CHECK(upcalls_set == 3 && stats().relays_opened - stats().relays_closed == 2);
            close(bfd);
        }
        CHECK(lkl_bridge_fini() == 0);
        CHECK(upcalls_set == 0 && files_live == 0 && dirs_live == 0);
        CHECK(b_send(h, "x", 1) == -LX_ENODEV);                                   /* withdrawn */
        close(sfd);
        close(lfd);
        srv_unlink("wl0");
    }
    CHECK(fd_count() == fds0);
    /* same again under DEAD (HALT flags DEAD before fini): the thread still closes everything and exits */
    CHECK(lkl_bridge_register() == 0);
    {
        struct lkl_bridge_request r = { .flags = LKL_BRIDGE_IRQ_DATA, .irq = 5 };
        int lfd = srv_listen("wl0"), sfd;
        unsigned long h;

        CHECK(call(LKL_BRIDGE_OP_REGISTER_IRQ, &r) == 0);
        CHECK(add_ep("/run/lkl-bridge/wayland-0", "wl0", 0, 0, &wl) == 0);
        h = b_open(wl, &e);
        CHECK(h != 0);
        sfd = srv_accept(lfd);
        {
            unsigned long rh;

            CHECK(b_relay_open(h, TO_GUEST, &rh) == 0 && upcalls_set == 3);       /* a relay with its upcall armed when the core dies */
        }
        usleep(150000);
        lkl_host_dead_nounwind(LKL_HOST_DEAD_HALT);
        usleep(200000);
        CHECK(lkl_bridge_fini() == 0);
        CHECK(upcalls_set == 0 && files_live == 0 && dirs_live == 0);
        lkl_host_dead_clear();
        close(sfd);
        close(lfd);
        srv_unlink("wl0");
    }
    CHECK(fd_count() == fds0);
    /* KF1: every descriptor the bridge installed was counted at its close (the fd_count checks above prove none leaked), so the ledger nets to zero */
    CHECK(lkl_fd_acct[LKL_FA_BRIDGE][0] > 0 && lkl_fd_acct[LKL_FA_BRIDGE][0] == lkl_fd_acct[LKL_FA_BRIDGE][1]);
    CHECK(lkl_fd_acct[LKL_FA_RELAY][0] == lkl_fd_acct[LKL_FA_RELAY][1]);
    CHECK(lkl_fd_acct[LKL_FA_WIN][0] == lkl_fd_acct[LKL_FA_WIN][1] && lkl_fd_acct[LKL_FA_GPU][0] == lkl_fd_acct[LKL_FA_GPU][1]);
    __atomic_store_n(&poller_stop, 1, __ATOMIC_RELEASE);
    pthread_join(poller, NULL);
    CHECK(lkl_host_fini() == 0);
    CHECK(MOCK_LIVE() == 0 || MOCK_LIVE() == live_before - live_before);
    rmdir(g_dir);
    printf("{\"test\":\"core_bridge_host\",\"checks\":%d,\"failures\":%d}\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
