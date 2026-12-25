/*
 * core_net_nat_host.c - the guest's router (core/net/net_nat.c, core/dev/dev_net_nic.c) against a real Linux network stack.
 *
 * The "guest" is a network namespace whose eth0 is a tap device; this program is the card (dev_net_* of net_nat.h over the tap, with checksum and
 * segmentation offload), and FreeBSD's socket calls are made of Linux sockets of the namespace it runs in.  tests/core_net_nat_host.py sets both sides up
 * and does the talking.
 *
 *   core_net_nat_host TAP_FD [merge=1] [drop=N] [pump=1]
 *       drop: every Nth frame to the guest that carries TCP payload is lost
 *       pump: every completion interrupts the guest on a thread of its own, however the router asks for it (what its wakes are measured against)
 *
 * Commands on stdin: "open udp|tcp PORT", "close udp|tcp PORT" (what the guest's kernel reports), "stats", "reset", "quit".
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <linux/if_tun.h>
#include <linux/sockios.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include "lkl_host.h"
#include "dev_internal.h"
#include "lkl_net.h"
#include "net_nat.h"
#include "lkl_mw.h"

#define DIE(what) do { perror(what); _exit(2); } while (0)

struct lkl_kimports lkl_core_imports;
struct lkl_kabi lkl_core_kabi;
struct lkl_host_operations lkl_core_host_ops;

/* ---- the host layer ---- */

static unsigned long worker_wakes, pump_wakes;    /* sleeps that a wake ended */
enum { X86_64_FUTEX = 202 };     /* SYS_futex is the number of the guest's own system call table here: the kernel/arch/lkl headers come first */
static long futex(void *w, int op, unsigned v, const struct timespec *t) { return syscall(X86_64_FUTEX, w, op, v, t, NULL, 0); }
void lkl_host_wake(const void *w) { futex((void *)w, FUTEX_WAKE_PRIVATE, INT_MAX, NULL); }
int lkl_host_wait_ms_teardown(lkl_u32 *w, lkl_u32 v, lkl_u32 ms)
{
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000 };

    futex(w, FUTEX_WAIT_PRIVATE, v, &t);
    return __atomic_load_n(w, __ATOMIC_SEQ_CST) != v ? 0 : 2;
}
int lkl_mw_wait_ms(struct lkl_mw_w *m, lkl_u32 *w, lkl_u32 v, lkl_u32 ms)       /* the workers' sleep */
{
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000 };

    (void)m;
    if (futex(w, FUTEX_WAIT_PRIVATE, v, &t) == 0) __atomic_add_fetch(&worker_wakes, 1, __ATOMIC_RELAXED);
    return __atomic_load_n(w, __ATOMIC_SEQ_CST) != v ? 0 : 2;
}
unsigned lkl_mw_site(const char *n) { (void)n; return 0; }
int lkl_host_is_dead(void) { return 0; }
lkl_u32 lkl_host_irq_pump_count(void) { return 4; }
void *lkl_host_hlock_alloc(void) { pthread_mutex_t *m = malloc(sizeof(*m)); pthread_mutex_init(m, NULL); return m; }
void lkl_host_hlock_free(void *l) { free(l); }
static __thread int hlocks;
void lkl_host_hlock_lock(void *l) { pthread_mutex_lock(l); hlocks++; }
void lkl_host_hlock_unlock(void *l) { hlocks--; pthread_mutex_unlock(l); }
static void may_sleep(const char *what) { if (hlocks != 0) { fprintf(stderr, "%s with a lock held that forbids sleeping\n", what); abort(); } }
void *dev_blk_alloc(unsigned long n) { return calloc(1, n); }
void dev_blk_free(void *p) { free(p); }
static __thread struct { long retval[2]; } td;
void *lkl_host_curthread(void) { return &td; }
struct start { void (*fn)(void *); void *arg; };
static void *start(void *p) { struct start s = *(struct start *)p; free(p); s.fn(s.arg); return NULL; }
lkl_thread_t lkl_host_device_thread_create(void (*fn)(void *), void *arg)
{
    pthread_t t;
    struct start *s = malloc(sizeof(*s));

    *s = (struct start){ fn, arg };
    return pthread_create(&t, NULL, start, s) == 0 ? (lkl_thread_t)t : 0;
}
int lkl_host_thread_join_bounded(lkl_thread_t t, lkl_u32 ms) { (void)ms; return pthread_join((pthread_t)t, NULL); }
static unsigned long long host_time(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (unsigned long long)t.tv_sec * 1000000000ull + (unsigned long long)t.tv_nsec; }

/* ---- FreeBSD's sockets, made of Linux's ---- */

#define MAXFD 8192
struct so { int fd, listening, connected, type; int (*up[2])(void *, void *, int); void *arg[2]; pthread_mutex_t lock; int queued; };
struct file { void *data; };
struct uio_s { void *iov; int iovcnt; long long off; long resid; int seg, rw; void *td; };
struct mb { struct mb *next; unsigned char *data; unsigned len; unsigned char buf[2048]; };
static struct so *sos[MAXFD];
static struct file files[MAXFD];
static pthread_mutex_t sos_lock = PTHREAD_MUTEX_INITIALIZER;
static int ep;
static long mbufs;

static int fb_errno(int e)
{
    switch (e) {
    case EAGAIN: return 35;
    case EINPROGRESS: return 36;
    case EMSGSIZE: return 40;
    case EADDRINUSE: return 48;
    case ENETDOWN: return 50;
    case ENETUNREACH: return 51;
    case ECONNRESET: return 54;
    case ETIMEDOUT: return 60;
    case ECONNREFUSED: return 61;
    case EHOSTUNREACH: return 65;
    default: return e;
    }
}
static socklen_t to_linux(const unsigned char *sa, struct sockaddr_storage *o)
{
    memset(o, 0, sizeof(*o));
    memcpy(o, sa, sa[0]);
    o->ss_family = sa[1] == 28 ? AF_INET6 : AF_INET;
    return sa[1] == 28 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
}
static void *from_linux(const struct sockaddr_storage *s)
{
    unsigned char *o = calloc(1, 32);

    memcpy(o, s, s->ss_family == AF_INET6 ? 28 : 16);
    o[0] = s->ss_family == AF_INET6 ? 28 : 16;
    o[1] = s->ss_family == AF_INET6 ? 28 : 2;
    return o;
}
static struct so *so_new(int fd, int type)
{
    struct so *s = calloc(1, sizeof(*s));

    if (fd >= MAXFD) DIE("too many descriptors");
    s->fd = fd;
    s->type = type;
    pthread_mutex_init(&s->lock, NULL);
    pthread_mutex_lock(&sos_lock);               /* also orders this after whoever used and closed the number before */
    __atomic_store_n(&files[fd].data, s, __ATOMIC_RELEASE);
    __atomic_store_n(&sos[fd], s, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&sos_lock);
    return s;
}
static int f_socket(void *t, int dom, int type, int proto)
{
    int fd = socket(dom == 28 ? AF_INET6 : AF_INET, (type & 0xf) | SOCK_NONBLOCK, proto);

    (void)t;
    if (fd < 0) return fb_errno(errno);
    so_new(fd, type & 0xf);
    td.retval[0] = fd;
    return 0;
}
static int f_close(void *t, int fd)
{
    struct so *s = __atomic_load_n(&files[fd].data, __ATOMIC_ACQUIRE);

    (void)t;
    pthread_mutex_lock(&sos_lock);
    __atomic_store_n(&sos[fd], NULL, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&sos_lock);
    s->fd = -1;
    if (s->up[0] != NULL || s->up[1] != NULL) { fprintf(stderr, "closed with an upcall set\n"); abort(); }
    close(fd);
    return 0;                               /* the so stays: the event thread may still look at it */
}
static int f_bindat(void *t, int d, int fd, void *sa)
{
    struct sockaddr_storage a;
    socklen_t n = to_linux(sa, &a);

    (void)t; (void)d;
    return bind(fd, (void *)&a, n) ? fb_errno(errno) : 0;
}
static int f_connectat(void *t, int d, int fd, void *sa)
{
    struct sockaddr_storage a;
    socklen_t n = to_linux(sa, &a);

    (void)t; (void)d;
    return connect(fd, (void *)&a, n) ? fb_errno(errno) : 0;
}
static int f_listen(void *t, int fd, int n) { (void)t; __atomic_store_n(&((struct so *)__atomic_load_n(&files[fd].data, __ATOMIC_ACQUIRE))->listening, 1, __ATOMIC_RELEASE); return listen(fd, n) ? fb_errno(errno) : 0; }
static int f_accept(void *t, int l, void **name, unsigned *len, void **fp)
{
    int fd = accept4(l, NULL, NULL, SOCK_NONBLOCK);

    (void)t; (void)name; (void)len;
    if (fd < 0) return fb_errno(errno);
    so_new(fd, SOCK_STREAM);
    *fp = &files[fd];
    td.retval[0] = fd;
    return 0;
}
static int f_fget(void *t, int fd, const void *r, void **fp) { (void)t; (void)r; *fp = &files[fd]; return 0; }
static int f_fdrop(void *fp, void *t) { (void)fp; (void)t; return 0; }
static int f_ioctl(void *t, int fd, unsigned long com, void *data)
{
    int buf = 0, out = 0;
    socklen_t n = sizeof(buf);

    (void)t;
    if (com != 0x40046676UL) abort();
    getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, &n);
    ioctl(fd, SIOCOUTQ, &out);
    *(int *)data = buf / 2 - out;
    return 0;
}
static int opt_map(int *level, int *name, int type)
{
    if (*level == 0xffff) {
        *level = SOL_SOCKET;
        switch (*name) {
        case 0x4: *name = SO_REUSEADDR; return 1;
        case 0x8: *name = SO_KEEPALIVE; return 1;
        case 0x20: *name = SO_BROADCAST; return 1;
        case 0x80: *name = SO_LINGER; return 1;
        case 0x200: *name = SO_REUSEPORT; return 1;
        case 0x1001: *name = SO_SNDBUF; return 1;
        case 0x1002: *name = SO_RCVBUF; return 1;
        case 0x1007: *name = SO_ERROR; return 1;
        }
    } else if (*level == 0) {
        switch (*name) {
        case 3: *name = IP_TOS; return 1;
        case 4: *name = IP_TTL; return 1;
        case 7: *name = IP_PKTINFO; return 1;
        case 11: *name = IP_MULTICAST_LOOP; return 1;
        case 12: *name = IP_ADD_MEMBERSHIP; return 1;
        case 13: *name = IP_DROP_MEMBERSHIP; return 1;
        }
    } else if (*level == 41) {
        *level = IPPROTO_IPV6;
        if (*name == 27) { *name = IPV6_V6ONLY; return 1; }
        if (*name == 4) { *name = IPV6_UNICAST_HOPS; return 1; }
    } else if (*level == 6 && type == SOCK_STREAM) {
        switch (*name) {
        case 1: *name = TCP_NODELAY; return 1;
        case 256: *name = TCP_KEEPIDLE; return 1;
        case 512: *name = TCP_KEEPINTVL; return 1;
        case 1024: *name = TCP_KEEPCNT; return 1;
        }
    }
    fprintf(stderr, "unknown option %d/%d\n", *level, *name);
    abort();
}
static int f_setopt(void *so, int level, int name, const void *val, unsigned n, void *t)
{
    struct so *s = so;

    (void)t;
    opt_map(&level, &name, s->type);
    return setsockopt(s->fd, level, name, val, n) ? fb_errno(errno) : 0;
}
static int f_getopt(void *so, int level, int name, void *val, unsigned *n, void *t)
{
    struct so *s = so;

    (void)t;
    opt_map(&level, &name, s->type);
    if (getsockopt(s->fd, level, name, val, n)) return fb_errno(errno);
    if (level == SOL_SOCKET && name == SO_ERROR) *(int *)val = fb_errno(*(int *)val);
    return 0;
}
static int f_shutdown(void *so, int how, void *t) { (void)t; return shutdown(((struct so *)so)->fd, how) ? fb_errno(errno) : 0; }
static int f_sockaddr(void *so, int peer, void **sa)
{
    struct sockaddr_storage a;
    socklen_t n = sizeof(a);

    *sa = NULL;
    if (peer ? getpeername(((struct so *)so)->fd, (void *)&a, &n) : getsockname(((struct so *)so)->fd, (void *)&a, &n)) return fb_errno(errno);
    *sa = from_linux(&a);
    return 0;
}
static void f_free_soname(void *p) { free(p); }
static void f_m_freem(void *p)
{
    struct mb *m = p, *next;

    for (; m != NULL; m = next) { next = m->next; __atomic_sub_fetch(&mbufs, 1, __ATOMIC_RELAXED); free(m); }
}
static int f_sosend(void *so, void *to, void *uio, void *top, void *control, int flags, void *t)
{
    struct uio_s *u = uio;
    struct sockaddr_storage a;
    struct iovec *v = u->iov;
    struct msghdr mh = { .msg_iov = v, .msg_iovlen = (size_t)u->iovcnt };
    ssize_t n;

    (void)top; (void)control; (void)t;
    if (!(flags & 0x80)) abort();
    if (to != NULL) { mh.msg_namelen = to_linux(to, &a); mh.msg_name = &a; }
    n = sendmsg(((struct so *)so)->fd, &mh, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n < 0) return fb_errno(errno);
    u->resid -= n;
    while (n != 0) {                        /* uiomove uses the list up */
        size_t k = (size_t)n < v->iov_len ? (size_t)n : v->iov_len;

        v->iov_base = (char *)v->iov_base + k;
        v->iov_len -= k;
        n -= (ssize_t)k;
        if (v->iov_len == 0) v++;
    }
    return u->resid != 0 && ((struct so *)so)->type == SOCK_STREAM ? 35 : 0;
}
static int f_soreceive(void *so, void **psa, void *uio, void **mp0, void **controlp, int *flags)
{
    static __thread unsigned char b[70000];
    struct uio_s *u = uio;
    struct sockaddr_storage a;
    char c[256];
    struct iovec v = { b, (size_t)u->resid < sizeof(b) ? (size_t)u->resid : sizeof(b) };
    struct msghdr mh = { .msg_iov = &v, .msg_iovlen = 1, .msg_name = &a, .msg_namelen = sizeof(a), .msg_control = c, .msg_controllen = sizeof(c) };
    struct mb **tail = (struct mb **)mp0;
    ssize_t n;
    size_t at;

    (void)flags;
    *mp0 = NULL;
    n = recvmsg(((struct so *)so)->fd, &mh, MSG_DONTWAIT);
    if (n < 0) return fb_errno(errno);
    u->resid -= n;
    for (at = 0; at < (size_t)n; ) {
        struct mb *m = calloc(1, sizeof(*m));
        unsigned k = 1 + (unsigned)rand() % 1900;

        if (at % 7 == 3) k = 0;             /* the stack leaves empty mbufs too */
        if (k > (size_t)n - at) k = (unsigned)((size_t)n - at);
        m->data = m->buf + rand() % 100;
        m->len = k;
        memcpy(m->data, b + at, k);
        at += k;
        if (k == 0) { at++; m->len = 1; m->data[0] = b[at - 1]; }
        *tail = m;
        tail = &m->next;
        __atomic_add_fetch(&mbufs, 1, __ATOMIC_RELAXED);
    }
    if (psa != NULL) *psa = from_linux(&a);
    if (controlp != NULL) {
        struct cmsghdr *h;

        *controlp = NULL;
        for (h = CMSG_FIRSTHDR(&mh); h != NULL; h = CMSG_NXTHDR(&mh, h))
            if (h->cmsg_level == IPPROTO_IP && h->cmsg_type == IP_PKTINFO) {
                struct mb *m = calloc(1, sizeof(*m));

                m->data = m->buf;
                m->len = 24;
                *(unsigned *)m->data = 20;
                *(int *)(m->data + 8) = 7;
                memcpy(m->data + 16, &((struct in_pktinfo *)CMSG_DATA(h))->ipi_addr, 4);
                *controlp = m;
                __atomic_add_fetch(&mbufs, 1, __ATOMIC_RELAXED);
            }
    }
    return 0;
}
static void set_upcall(struct so *s, int which, int (*fn)(void *, void *, int), void *arg)
{
    struct epoll_event e = { .events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET, .data.fd = s->fd };

    pthread_mutex_lock(&s->lock);
    s->arg[which] = arg;
    s->up[which] = fn;
    pthread_mutex_unlock(&s->lock);
    if (fn != NULL && epoll_ctl(ep, EPOLL_CTL_ADD, s->fd, &e) != 0)
        epoll_ctl(ep, EPOLL_CTL_MOD, s->fd, &e);
}
static void f_soupcall_set(void *so, int which, int (*fn)(void *, void *, int), void *arg) { set_upcall(so, which, fn, arg); }
static void f_soupcall_clear(void *so, int which) { set_upcall(so, which, NULL, NULL); }
static void f_solisten(void *so, int (*fn)(void *, void *, int), void *arg) { set_upcall(so, 0, fn, arg); }

static void upcall(int fd, int which)
{
    struct so *s;

    pthread_mutex_lock(&sos_lock);
    s = sos[fd];
    pthread_mutex_unlock(&sos_lock);
    if (s == NULL) return;
    pthread_mutex_lock(&s->lock);
    if (s->up[which] != NULL) s->up[which](s, s->arg[which], 0);
    pthread_mutex_unlock(&s->lock);
}
static void *events(void *unused)
{
    struct epoll_event e[64];

    (void)unused;
    for (;;) {
        int i, n = epoll_wait(ep, e, 64, 1);

        for (i = 0; i < n; i++) {
            if (e[i].events & ~EPOLLOUT) upcall(e[i].data.fd, 0);
            if (e[i].events & ~EPOLLIN) upcall(e[i].data.fd, 1);
        }
        for (i = 0; i < MAXFD; i++) {       /* Linux reports room only after a refusal; FreeBSD at every acknowledgement */
            struct so *s = __atomic_load_n(&sos[i], __ATOMIC_ACQUIRE);
            int out = 0;

            if (s == NULL || s->type != SOCK_STREAM || __atomic_load_n(&s->listening, __ATOMIC_ACQUIRE) || ioctl(i, SIOCOUTQ, &out) != 0) continue;
            if (out < s->queued) upcall(i, 1);
            s->queued = out;
        }
    }
    return NULL;
}

/* ---- the card, over the tap ---- */

static int tap, drop_every, always_pump;
static unsigned posted = 256;
static pthread_mutex_t card = PTHREAD_MUTEX_INITIALIZER;
static const lkl_u8 mac[6] = { 0x02, 0x4c, 0x4b, 0x4c, 0x00, 0x01 };
static unsigned long tx_live, tcp_frames, dropped;

const lkl_u8 *dev_net_mac(void) { return mac; }
void dev_memcpy(void *d, const void *s, unsigned long n) { memcpy(d, s, n); }
int dev_net_rx_have(lkl_u32 bytes) { return __atomic_load_n(&posted, __ATOMIC_SEQ_CST) * 1536 >= bytes; }
int dev_net_rx_get(struct nat_rx *rx, lkl_u32 bytes)
{
    unsigned n = (bytes + 1535) / 1536, i;

    pthread_mutex_lock(&card);
    if (n > NAT_RX_BUFS || n > __atomic_load_n(&posted, __ATOMIC_SEQ_CST)) { pthread_mutex_unlock(&card); rx->n = 0; return 0; }
    __atomic_sub_fetch(&posted, n, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&card);
    for (i = 0; i < n; i++) {
        struct dev_vreq *r = calloc(1, sizeof(*r));

        r->buf_count = 2;                   /* two pieces a buffer */
        r->buf[0].iov_base = malloc(1536);
        r->buf[0].iov_len = 100;
        r->buf[1].iov_base = (char *)r->buf[0].iov_base + 100;
        r->buf[1].iov_len = 1436;
        r->buf_write[0] = r->buf_write[1] = 1;
        r->total_len = 1536;
        rx->req[i] = r;
    }
    rx->n = n;
    return 1;
}
static void *repost(void *n)                /* the guest takes a moment to post them again */
{
    __atomic_add_fetch(&posted, (unsigned)(unsigned long)n, __ATOMIC_SEQ_CST);
    lkl_nat_rx_ready();
    return NULL;
}

/* The guest's side of the interrupt: the frames completed since the last one go up its stack. */
struct done { struct done *next; struct iovec v[NAT_RX_BUFS]; unsigned n; int lose; };
static struct done *done_head, **done_tail = &done_head;
static pthread_mutex_t napi = PTHREAD_MUTEX_INITIALIZER;
static unsigned pump_word;
static void guest_irq(void)
{
    struct done *d, *next;
    unsigned i;

    pthread_mutex_lock(&napi);
    pthread_mutex_lock(&card);
    d = done_head;
    done_head = NULL;
    done_tail = &done_head;
    pthread_mutex_unlock(&card);
    for (; d != NULL; d = next) {
        next = d->next;
        if (!d->lose && writev(tap, d->v, (int)d->n) < 0 && errno != EIO)
            fprintf(stderr, "tap write: %s\n", strerror(errno));
        for (i = 0; i < d->n; i++) free(d->v[i].iov_base);
        repost((void *)(unsigned long)d->n);
        free(d);
    }
    pthread_mutex_unlock(&napi);
}
static void *pump(void *unused)
{
    unsigned seen = 0, now;

    (void)unused;
    for (;;) {
        while ((now = __atomic_load_n(&pump_word, __ATOMIC_SEQ_CST)) == seen)
            if (futex(&pump_word, FUTEX_WAIT_PRIVATE, seen, NULL) == 0) __atomic_add_fetch(&pump_wakes, 1, __ATOMIC_RELAXED);
        seen = now;
        guest_irq();
    }
    return NULL;
}
void dev_net_irq(int here)
{
    may_sleep("interrupt");
    if (here && !always_pump) { guest_irq(); return; }
    __atomic_add_fetch(&pump_word, 1, __ATOMIC_SEQ_CST);
    futex(&pump_word, FUTEX_WAKE_PRIVATE, 1, NULL);
}
static int owed(int irq)
{
    if (!always_pump) return irq;
    if (irq) dev_net_irq(0);
    return 0;
}
int dev_net_rx_put(struct nat_rx *rx, lkl_u32 bytes)
{
    struct done *d = calloc(1, sizeof(*d));
    struct iovec *v = d->v;
    lkl_u8 *h = rx->req[0]->buf[0].iov_base;
    unsigned i;
    int lose = 0, irq;

    may_sleep("frame");
    if (*(lkl_u16 *)(h + 10) != rx->n) { fprintf(stderr, "num_buffers %u of %u\n", *(lkl_u16 *)(h + 10), rx->n); abort(); }
    for (i = 0; i < rx->n; i++) {
        v[i].iov_base = rx->req[i]->buf[0].iov_base;
        v[i].iov_len = bytes < 1536 ? bytes : 1536;
        if (v[i].iov_len == 0) { fprintf(stderr, "an empty buffer\n"); abort(); }
        bytes -= (lkl_u32)v[i].iov_len;
    }
    if (bytes != 0) { fprintf(stderr, "frame longer than its buffers\n"); abort(); }
    if (h[12 + 12] == 8 && h[12 + 14 + 9] == 6 && rx->n + v[0].iov_len > 100) {
        lose = drop_every != 0 && __atomic_add_fetch(&tcp_frames, 1, __ATOMIC_RELAXED) % (unsigned)drop_every == 0;
        if (lose) __atomic_add_fetch(&dropped, 1, __ATOMIC_RELAXED);
    }
    for (i = 0; i < rx->n; i++) free(rx->req[i]);
    d->n = rx->n;
    d->lose = lose;
    pthread_mutex_lock(&card);
    irq = done_head == NULL;                /* the driver asks once until it has looked */
    *done_tail = d;
    done_tail = &d->next;
    pthread_mutex_unlock(&card);
    return owed(irq);
}
int dev_net_tx_done(struct dev_vreq *r)
{
    may_sleep("transmit completion");
    __atomic_sub_fetch(&tx_live, 1, __ATOMIC_SEQ_CST);
    free(r->buf[0].iov_base);
    free(r);
    return owed(1);                         /* virtio_net's napi_tx arms it for every frame of a quiet queue */
}
u32 dev_virtio_req_chain(struct dev_vreq *r, struct dev_iovec *iov, u8 *w, u32 max)
{
    u32 i;

    (void)w;
    for (i = 0; i < r->buf_count && i < max; i++) iov[i] = r->buf[i];
    return r->buf_count;
}
static void *reader(void *unused)
{
    (void)unused;
    for (;;) {
        unsigned char *b = malloc(70000);
        ssize_t n = read(tap, b, 70000);
        struct dev_vreq *r = calloc(1, sizeof(*r));
        size_t cut[3] = { 12, 80, 1500 }, at = 0;
        int i;

        if (n < 0) DIE("tap read");
        for (i = 0; i < 4 && at < (size_t)n; i++) {
            size_t end = i < 3 && cut[i] < (size_t)n ? cut[i] : (size_t)n;

            r->buf[i].iov_base = b + at;
            r->buf[i].iov_len = end - at;
            at = end;
            r->buf_count++;
        }
        r->total_len = (u32)n;
        __atomic_add_fetch(&tx_live, 1, __ATOMIC_SEQ_CST);
        lkl_nat_tx(r);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    char line[128], proto[8];
    unsigned port;
    pthread_t t;
    int i, merge = 0;

    if (argc < 2) return 2;
    tap = atoi(argv[1]);
    for (i = 2; i < argc; i++) {
        sscanf(argv[i], "merge=%d", &merge);
        sscanf(argv[i], "drop=%d", &drop_every);
        sscanf(argv[i], "pump=%d", &always_pump);
    }
    i = 12;
    if (ioctl(tap, TUNSETVNETHDRSZ, &i) || ioctl(tap, TUNSETOFFLOAD, TUN_F_CSUM | TUN_F_TSO4 | TUN_F_TSO6)) DIE("tap");
    ep = epoll_create1(0);
#define K(name, fn) lkl_core_imports.name = (void *)fn
    K(kern_socket, f_socket); K(kern_close, f_close); K(kern_bindat, f_bindat); K(kern_connectat, f_connectat); K(kern_listen, f_listen);
    K(kern_accept, f_accept); K(kern_ioctl, f_ioctl); K(fget, f_fget); K(fdrop, f_fdrop); K(sosend, f_sosend); K(soreceive, f_soreceive);
    K(m_freem, f_m_freem); K(soupcall_set, f_soupcall_set); K(soupcall_clear, f_soupcall_clear); K(solisten_upcall_set, f_solisten);
    K(so_setsockopt, f_setopt); K(so_getsockopt, f_getopt); K(so_shutdown, f_shutdown); K(so_sockaddr, f_sockaddr); K(free_soname, f_free_soname);
    memset(&lkl_core_kabi, 0xff, sizeof(lkl_core_kabi));                /* every field absent ... */
    lkl_core_kabi.sizeof_iovec = 16; lkl_core_kabi.sizeof_uio = sizeof(struct uio_s);
    lkl_core_kabi.thread_td_retval = 0; lkl_core_kabi.file_f_data = 0;
    lkl_core_kabi.k_SO_RCV = 0; lkl_core_kabi.k_SO_SND = 1;
    lkl_core_kabi.uio_uio_iov = offsetof(struct uio_s, iov); lkl_core_kabi.uio_uio_iovcnt = offsetof(struct uio_s, iovcnt);
    lkl_core_kabi.uio_uio_resid = offsetof(struct uio_s, resid); lkl_core_kabi.uio_uio_segflg = offsetof(struct uio_s, seg);
    lkl_core_kabi.uio_uio_rw = offsetof(struct uio_s, rw); lkl_core_kabi.uio_uio_td = offsetof(struct uio_s, td);
    lkl_core_kabi.mbuf_m_next = offsetof(struct mb, next); lkl_core_kabi.mbuf_m_data = offsetof(struct mb, data); lkl_core_kabi.mbuf_m_len = offsetof(struct mb, len);
    lkl_core_host_ops.mem_alloc = (void *)malloc; lkl_core_host_ops.mem_free = free; lkl_core_host_ops.time = host_time;
    pthread_create(&t, NULL, events, NULL);
    pthread_create(&t, NULL, pump, NULL);
    if (lkl_net_init(NULL, merge) != 0) DIE("lkl_net_init");
    pthread_create(&t, NULL, reader, NULL);
    printf("up\n");
    fflush(stdout);
    while (fgets(line, sizeof(line), stdin) != NULL) {
        if (sscanf(line, "open %7s %u", proto, &port) == 2) {
            lkl_net_port(!strcmp(proto, "udp"), port, 1);
        } else if (sscanf(line, "close %7s %u", proto, &port) == 2) {
            lkl_net_port(!strcmp(proto, "udp"), port, 0);
        } else if (!strncmp(line, "reset", 5)) {
            lkl_nat_reset();
        } else if (!strncmp(line, "stats", 5)) {
            struct lkl_net_stats st;

            lkl_net_stats(&st);
            printf("{\"live\": %u, \"upcalls\": %u, \"created\": %llu, \"mbufs\": %ld, \"tx_live\": %lu, \"posted\": %u, \"dropped\": %lu, \"worker_wakes\": %lu, \"pump_wakes\": %lu}\n",
                   st.sockets_live, st.upcalls_armed, st.created, __atomic_load_n(&mbufs, __ATOMIC_SEQ_CST), __atomic_load_n(&tx_live, __ATOMIC_SEQ_CST),
                   __atomic_load_n(&posted, __ATOMIC_SEQ_CST), __atomic_load_n(&dropped, __ATOMIC_SEQ_CST),
                   __atomic_load_n(&worker_wakes, __ATOMIC_SEQ_CST), __atomic_load_n(&pump_wakes, __ATOMIC_SEQ_CST));
            fflush(stdout);
            continue;
        } else if (!strncmp(line, "quit", 4)) {
            break;
        }
        printf("ok\n");
        fflush(stdout);
    }
    i = lkl_net_fini();
    printf("{\"fini\": %d, \"mbufs\": %ld}\n", i, __atomic_load_n(&mbufs, __ATOMIC_SEQ_CST));
    fflush(stdout);
    _exit(i != 0 || mbufs != 0);
}
