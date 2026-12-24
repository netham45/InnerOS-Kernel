/*
 * core_net_host.c - user-space unit test of core/net (K5 host sockets) with a
 * MOCKED FreeBSD socket layer (fake descriptors, loopback stream/datagram sockets,
 * soupcall/sopoll/soreceive/kern_sendit semantics) on top of the real core/host.
 *
 * Covers: errno/sockaddr/flag/option translation tables, create/bind(+forward
 * table)/listen/connect/accept/send/recv/shutdown/close, datagram source
 * rewriting and MSG_TRUNC, getsockname/getpeername/ioctl/sockopt, readiness
 * upcalls (only raise lkl-irq; lkl_trigger_irq runs on the lkl-irq thread),
 * request serialization from several threads, resource accounting.
 * Build/run: python3 tests/core_net_host.py
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "lkl_host.h"
#include "lkl_net.h"
#include "net_xlate.h"
#include "lkl_net_selftest.h"
#include "lkl_target.h"
extern int net_test_skip_close_all;
extern void net_test_abandon(void);
extern void (*net_test_admission_hook)(void);
extern lkl_u32 net_test_inflight(void);
extern lkl_u32 net_test_queued_calls(void);
extern int net_test_dead_all_workers_seen(void);
extern lkl_u32 net_test_direct_count(int op);
extern lkl_u32 net_test_idle_wake_count(void);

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
#include "fd_acct.h"
static struct lkl_sem *(*real_sem_alloc)(int);
static unsigned sem_alloc_calls;

static struct lkl_sem *count_sem_alloc(int value)
{
    __atomic_add_fetch(&sem_alloc_calls, 1, __ATOMIC_RELAXED);
    return real_sem_alloc(value);
}


/* ---- fake FreeBSD sockets ----------------------------------------------------- */

#define QCAP 65536
#define MAXFD (LKL_HOST_SOCKET_SLOTS + 16)
enum { S_NEW, S_BOUND, S_LISTEN, S_CONN, S_CLOSED };
struct m_sockbuf {
    unsigned short state, flags;
    unsigned int acc, ccc, mbcnt, hiwat, lowat, mbmax;
};
struct fsock {
    int type, fam, state, nonblock, so_error;
    unsigned long so_oobmark;            /* 0 until an out-of-band byte arrives */
    struct fsock *connect_to;                /* slow_connect: the listener this socket is still connecting to */
    unsigned char addr[128];
    unsigned alen;
    struct fsock *peer;                  /* connected stream peer */
    int peer_gone, shut_rd, shut_wr;
    unsigned char *q;                    /* stream bytes or datagram records [u32 len][sockaddr 28][data] */
    unsigned qlen;
    struct fsock *backlog[16];
    int nback;
    int (*up_rcv)(void *, void *, int), (*up_snd)(void *, void *, int);
    void *up_rcv_arg, *up_snd_arg;
    int refs_open;                       /* the fd's own reference */
    int v6only;                          /* AF_INET6: IPV6_V6ONLY; FreeBSD's default is 1 (net.inet6.ip6.v6only) */
    int urgent;                          /* TCP urgent byte waiting (a send with FB_MSG_OOB): soreceive(MSG_OOB) returns it, MSG_PEEK leaves it */
    int dgconn;                          /* datagram socket connected: a send with an explicit destination is EISCONN (FreeBSD) */
    unsigned short so_state;             /* SS_* bits the core reads from the socket: ISCONNECTED 0x2, ISCONNECTING 0x4 (mock_sync) */
    int sndbuf_req, rcvbuf_req;          /* the last accepted SO_SNDBUF / SO_RCVBUF */
    struct { int level, name, val; } sopts[16];      /* options the core forwarded (last value per level/name) */
    int nsopts;
    struct m_sockbuf rcv, snd;
};
struct ffile { struct fsock *so; int refs; };          /* f_data at offset 0 */
struct muio { void *iov; int iovcnt; long long offset; long resid; int segflg; int rw; void *td; };

static struct fsock *last_socket_so;          /* native socket of the most recent socket() */
static int g_sbuf_max;                   /* test: the host refuses a larger SO_SNDBUF / SO_RCVBUF with ENOBUFS (its maxsockbuf) */
static int g_mbcnt_scale = 1;            /* test: each queued byte charges this many bytes of mbufs */
static int g_accept_err;                 /* test: accept() fails with this errno (24 = EMFILE), the connection stays queued */
static int g_sosend_nombuf;              /* test: the PS5 adapter's sosend finds no mbufs without sleeping */
static int g_shutdown_err;               /* test: soshutdown answers this errno (54 = ECONNRESET) */
static int g_tcp_pending;              /* the native TCP send queue that ACKs drain */
static pthread_mutex_t fmu = PTHREAD_MUTEX_INITIALIZER;
static struct ffile *fdt[MAXFD];
static long fsocks_live, fds_live, upcalls_set;
static int next_port = 40000, g_privileged_bind_err;

static struct mock_td *td_of(void *td) { return td; }
static int ret_fd(void *td, int fd) { td_of(td)->retval[0] = fd; return 0; }

static struct fsock *fs_new(int fam, int type)
{
    struct fsock *s = calloc(1, sizeof(*s));

    s->fam = fam; s->type = type; s->q = malloc(QCAP); s->refs_open = 1;
    s->rcv.lowat = s->snd.lowat = 1;
    s->snd.hiwat = s->snd.mbmax = QCAP;
    __atomic_add_fetch(&fsocks_live, 1, __ATOMIC_RELAXED);
    return s;
}
static void fs_free(struct fsock *s)
{
    free(s->q);
    free(s);
    __atomic_sub_fetch(&fsocks_live, 1, __ATOMIC_RELAXED);
}
static int fd_install(struct fsock *s, struct ffile **fpp)
{
    int fd;
    struct ffile *f = calloc(1, sizeof(*f));

    f->so = s; f->refs = 1;
    for (fd = 3; fd < MAXFD && fdt[fd]; fd++)
        ;
    if (fd == MAXFD) abort();
    fdt[fd] = f;
    __atomic_add_fetch(&fds_live, 1, __ATOMIC_RELAXED);
    if (fpp) { f->refs++; *fpp = f; }
    return fd;
}
/* fmu held: refresh the fields the core reads straight from the socket (sockbuf, so_state, so_oobmark), as the native stack keeps them current. */
static void mock_sync(struct fsock *s)
{
    unsigned acc = s->qlen, off = 0;

    if (s->type == 2) {                    /* datagram queue: records of [u32 len][sockaddr 28][data]; acc counts payload bytes, mbcnt the records' storage */
        acc = 0;
        while (off + 32 <= s->qlen) {
            unsigned l;

            memcpy(&l, s->q + off, 4);
            acc += l;
            off += 32 + l;
        }
    }
    /* The core reads these without any lock (like the native stack's readiness reads): relaxed atomic stores on this side. */
    __atomic_store_n(&s->rcv.acc, acc, __ATOMIC_RELAXED);
    __atomic_store_n(&s->rcv.mbcnt, (s->type == 2 || g_mbcnt_scale > 1 ? s->qlen : 0) * (unsigned)g_mbcnt_scale, __ATOMIC_RELAXED);
    __atomic_store_n(&s->rcv.state, (unsigned short)(s->peer_gone || s->shut_rd || (s->peer && s->peer->shut_wr) ? 0x20 : 0), __ATOMIC_RELAXED);
    __atomic_store_n(&s->so_oobmark, s->urgent ? 1ul : 0ul, __ATOMIC_RELAXED);
    __atomic_store_n(&s->snd.state, (unsigned short)(s->shut_wr ? 0x10 : 0), __ATOMIC_RELAXED);
    __atomic_store_n(&s->snd.ccc, g_tcp_pending ? (unsigned)g_tcp_pending : s->peer ? s->peer->qlen : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s->snd.mbcnt, s->peer ? s->peer->qlen : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s->so_state, (unsigned short)((s->state == S_CONN ? 2 : 0) | (s->connect_to ? 4 : 0) | (s->type == 2 && s->dgconn ? 2 : 0)), __ATOMIC_RELAXED);
}
static void set_pending(int bytes)
{
    pthread_mutex_lock(&fmu);
    g_tcp_pending = bytes;
    for (int fd = 3; fd < MAXFD; fd++)
        if (fdt[fd] && fdt[fd]->so->type == 1)
            mock_sync(fdt[fd]->so);
    pthread_mutex_unlock(&fmu);
}
static void upcall(struct fsock *s)
{
    int (*r)(void *, void *, int), (*w)(void *, void *, int);
    void *ra, *wa;

    pthread_mutex_lock(&fmu);
    mock_sync(s);
    r = __atomic_load_n(&s->up_rcv, __ATOMIC_ACQUIRE);
    w = __atomic_load_n(&s->up_snd, __ATOMIC_ACQUIRE);
    ra = __atomic_load_n(&s->up_rcv_arg, __ATOMIC_ACQUIRE);
    wa = __atomic_load_n(&s->up_snd_arg, __ATOMIC_ACQUIRE);
    if (r) r(s, ra, 2);
    if (w) w(s, wa, 2);
    pthread_mutex_unlock(&fmu);
}

/* The proxy's raw ICMP socket (core/net/net_icmp.inc): SOCK_RAW/IPPROTO_ICMP creation can be made to fail (g_raw_err = FreeBSD errno, e.g. 1 EPERM), the packets sent through it are captured (the
 * destination sockaddr and the ICMP bytes), g_raw_block holds a send inside kern_sendit, g_raw_send_err fails it. */
static int g_raw_err, g_raw_calls, g_raw_block, g_raw_send_err;
static int g_user_send_block, g_user_send_entered;
static int g_user_recv_block, g_user_recv_entered;
static int g_bulk_block_port, g_bulk_block, g_bulk_entered;
static struct { unsigned char sa[16]; unsigned len; unsigned char data[1600]; } g_raw_sent[256];
static int g_raw_nsent;
static int g_socket_err;
static int m_socket(void *td, int dom, int type, int proto)
{
    struct fsock *s;
    if ((type & 0xff) == 3) {                             /* the ICMP proxy: nonblocking, AF_INET, IPPROTO_ICMP, nothing else is ever raw */
        if (dom != 2 || proto != 1) abort();
        __atomic_add_fetch(&g_raw_calls, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&g_raw_err, __ATOMIC_SEQ_CST)) return __atomic_load_n(&g_raw_err, __ATOMIC_SEQ_CST);
    }
    if (!(type & 0x20000000))
        abort();                                          /* core/net must create nonblocking sockets */
    if (g_socket_err)
        return g_socket_err;
    pthread_mutex_lock(&fmu);
    s = fs_new(dom, type & 0xff);
    last_socket_so = s;
    s->nonblock = 1;
    s->v6only = 1;                                        /* the FreeBSD default */
    ret_fd(td, fd_install(s, NULL));
    pthread_mutex_unlock(&fmu);
    return 0;
}
static int m_close(void *td, int fd)
{
    struct ffile *f;
    struct fsock *s, *peer = NULL;
    (void)td;
    pthread_mutex_lock(&fmu);
    f = fdt[fd];
    if (!f) { pthread_mutex_unlock(&fmu); return 9; }
    fdt[fd] = NULL;
    __atomic_sub_fetch(&fds_live, 1, __ATOMIC_RELAXED);
    s = f->so;
    if (s->state == S_LISTEN)                                           /* unaccepted connections are aborted */
        while (s->nback) {
            struct fsock *b = s->backlog[--s->nback];

            if (b->peer) { b->peer->peer_gone = 1; b->peer->peer = NULL; }
            fs_free(b);
        }
    if (s->peer) { peer = s->peer; peer->peer_gone = 1; peer->peer = NULL; }
    s->state = S_CLOSED;
    if (--f->refs == 0) { fs_free(s); free(f); }
    pthread_mutex_unlock(&fmu);
    if (peer) upcall(peer);
    return 0;
}
static int port_of(const unsigned char *sa) { return (sa[2] << 8) | sa[3]; }
static int m_bindat(void *td, int dirfd, int fd, void *sav)
{
    unsigned char *sa = sav;
    struct fsock *s = fdt[fd]->so, *o;
    int i, port = port_of(sa);
    (void)td;
    if (dirfd != -100) abort();
    pthread_mutex_lock(&fmu);
    if (port != 0 && port < 1024 && g_privileged_bind_err) {
        pthread_mutex_unlock(&fmu);
        return g_privileged_bind_err;
    }
    for (i = 3; i < MAXFD; i++) {
        o = fdt[i] ? fdt[i]->so : NULL;
        if (o && o != s && o->state >= S_BOUND && o->state < S_CLOSED && o->type == s->type && o->alen &&
            port != 0 && port_of(o->addr) == port) {
            pthread_mutex_unlock(&fmu);
            return 48;                                                                 /* EADDRINUSE */
        }
    }
    memcpy(s->addr, sa, sa[0]);
    s->alen = sa[0];
    if (port == 0) { port = next_port++; s->addr[2] = (unsigned char)(port >> 8); s->addr[3] = (unsigned char)port; }
    s->state = S_BOUND;
    mock_sync(s);
    pthread_mutex_unlock(&fmu);
    return 0;
}
static int m_listen(void *td, int fd, int backlog)
{
    (void)td; (void)backlog;
    pthread_mutex_lock(&fmu);
    fdt[fd]->so->state = S_LISTEN;
    mock_sync(fdt[fd]->so);
    pthread_mutex_unlock(&fmu);
    return 0;
}
static int slow_connect, async_refuse;
static void finish_connect_locked(struct fsock *c, struct fsock *l)
{
    struct fsock *srv = fs_new(l->fam, l->type);

    srv->nonblock = 1;
    srv->state = S_CONN;
    memcpy(srv->addr, l->addr, l->alen); srv->alen = l->alen;
    if (c->state == S_NEW) {                                                            /* implicit ephemeral bind */
        memset(c->addr, 0, 28); c->addr[0] = 16; c->addr[1] = 2; c->addr[4] = 127; c->addr[7] = 1;
        c->addr[2] = (unsigned char)(next_port >> 8); c->addr[3] = (unsigned char)next_port; next_port++; c->alen = 16;
    }
    c->peer = srv; srv->peer = c; c->state = S_CONN;
    mock_sync(c); mock_sync(srv);
    l->backlog[l->nback++] = srv;
}
static int g_connect_err;                                   /* test: the host's routing answers connect() at once with this errno (51 = ENETUNREACH) */
static int g_connect_err_port;                              /* test: ... only for this destination port (0: every one) */
static int m_connectat(void *td, int dirfd, int fd, void *sav)
{
    unsigned char *sa = sav;
    struct fsock *c = fdt[fd]->so, *l = NULL;
    int i, e = 0;
    (void)td; (void)dirfd;
    if (g_connect_err && (!g_connect_err_port || port_of(sa) == g_connect_err_port)) {
        if (c->type == 2) { c->dgconn = 0; memset(c->addr + 64, 0, 28); mock_sync(c); }   /* FreeBSD disconnects before the failing connect */
        return g_connect_err;
    }
    if (c->fam == 28 && sa[1] == 28 && !memcmp(sa + 8, "\0\0\0\0\0\0\0\0\0\0\xff\xff", 12) && c->v6only)
        return 22;                                                                      /* FreeBSD: v4-mapped destination on a V6ONLY socket = EINVAL */
    pthread_mutex_lock(&fmu);
    if (c->state == S_CONN) { pthread_mutex_unlock(&fmu); return 56; }                 /* EISCONN */
    if (c->type == 2 && sa[1] == 0) {                                                   /* AF_UNSPEC: dissolves the association, EAFNOSUPPORT "harmlessly" (connect(2)) */
        c->dgconn = 0;
        pthread_mutex_unlock(&fmu);
        return 47;
    }
    if (c->type == 2) {                                                                 /* datagram: just record the peer (reconnecting replaces it) */
        c->dgconn = 1;
        mock_sync(c);
        memcpy(c->addr + 64, sa, sa[0]);
        pthread_mutex_unlock(&fmu);
        return 0;
    }
    for (i = 3; i < MAXFD; i++)
        if (fdt[i] && fdt[i]->so->state == S_LISTEN && port_of(fdt[i]->so->addr) == port_of(sa)) l = fdt[i]->so;
    if (!l || l->nback >= 16) {
        if (async_refuse && !l) { c->so_error = 61; pthread_mutex_unlock(&fmu); upcall(c); return 36; }   /* refusal arrives later */
        pthread_mutex_unlock(&fmu);
        return 61;                                                                      /* ECONNREFUSED */
    }
    if (slow_connect) { c->connect_to = l; mock_sync(c); pthread_mutex_unlock(&fmu); return 36; }     /* handshake still in flight */
    finish_connect_locked(c, l);
    e = 36;                                                                             /* EINPROGRESS, completed already */
    pthread_mutex_unlock(&fmu);
    upcall(l);
    upcall(c);
    return e;
}
/* slow_connect: complete the handshake of a socket whose connect() returned EINPROGRESS */
static void mock_finish_connect(int fd)
{
    struct fsock *c = fdt[fd]->so, *l;

    pthread_mutex_lock(&fmu);
    l = c->connect_to;
    c->connect_to = NULL;
    if (l) finish_connect_locked(c, l);
    pthread_mutex_unlock(&fmu);
    if (l) { upcall(l); upcall(c); }
}
static struct fsock *last_accept_so;                    /* native socket of the most recent accept (test hook) */
static int m_accept(void *td, int fd, void **name, unsigned *namelen, void **fp)
{
    struct fsock *l = fdt[fd]->so, *n;
    struct ffile *f;
    int nfd;
    (void)name; (void)namelen;
    pthread_mutex_lock(&fmu);
    if (!l->nback) { pthread_mutex_unlock(&fmu); return 35; }
    if (g_accept_err) { pthread_mutex_unlock(&fmu); return g_accept_err; }
    n = l->backlog[0];
    memmove(l->backlog, l->backlog + 1, sizeof(l->backlog[0]) * (size_t)--l->nback);
    nfd = fd_install(n, &f);
    last_accept_so = n;
    ret_fd(td, nfd);
    *fp = f;
    pthread_mutex_unlock(&fmu);
    return 0;
}
static unsigned char g_force_src[4];
/* Control data (m_freem + mbuf offsets provided): when g_ctl_on, a datagram receive returns a control mbuf chain holding
 * IP_RECVDSTADDR = g_ctl_dst (always, even 0.0.0.0) and, when g_ctl_ttl >= 0, IP_RECVTTL; every mbuf must be m_freem'd once. */
struct mmbuf { struct mmbuf *next; void *nextpkt; unsigned char *data; int len; unsigned char buf[48]; };
static int g_ctl_on, g_ctl_ttl = -1, g_ctl_tos = -1, g_ctl_tclass = -1, g_mbufs_live, g_mbufs_freed;
static unsigned char g_ctl_dst[4];
static unsigned char g_ctl_dst6[16];
static int g_ctl_dst6_on;                                                                                  /* IPV6_PKTINFO control message (in6_pktinfo: address + ifindex) */
static struct mmbuf *mk_cmsg(int level, int type, const void *val, unsigned vlen)
{
    struct mmbuf *m = calloc(1, sizeof(*m));
    unsigned clen = 16 + vlen;                                           /* CMSG_LEN: header 12, data at 16 */
    int lv = level, ty = type;

    memcpy(m->buf, &clen, 4); memcpy(m->buf + 4, &lv, 4); memcpy(m->buf + 8, &ty, 4); memcpy(m->buf + 16, val, vlen);
    m->data = m->buf; m->len = (int)((clen + 7u) & ~7u);
    g_mbufs_live++;
    return m;
}
static void m_m_freem(void *mv)
{
    struct mmbuf *m = mv, *n;

    for (; m; m = n) { n = m->next; free(m); g_mbufs_live--; g_mbufs_freed++; }
}                                     /* nonzero: datagrams appear to come from this (external) address */
static struct fsock *find_dgram(const unsigned char *sa)
{
    int i;

    for (i = 3; i < MAXFD; i++)
        if (fdt[i] && fdt[i]->so->type == 2 && fdt[i]->so->alen && port_of(fdt[i]->so->addr) == port_of(sa))
            return fdt[i]->so;
    return NULL;
}
struct fmsg { void *name; unsigned namelen, p0; struct { void *b; unsigned long l; } *iov; int iovlen, p1; void *ctl; unsigned ctll; int flags; };
struct mock_iov { void *b; unsigned long l; };
static unsigned long mock_iov_length(const struct mock_iov *iov, int count)
{
    unsigned long n = 0;
    for (int i = 0; i < count; i++) n += iov[i].l;
    return n;
}
static void mock_iov_pull(void *dst, const struct mock_iov *iov, int count, unsigned long n)
{
    for (int i = 0; i < count && n; i++) {
        unsigned long len = iov[i].l < n ? iov[i].l : n;
        memcpy(dst, iov[i].b, len);
        dst = (char *)dst + len;
        n -= len;
    }
    if (n) abort();
}
static void mock_iov_push(const struct mock_iov *iov, int count, const void *src, unsigned long n)
{
    for (int i = 0; i < count && n; i++) {
        unsigned long len = iov[i].l < n ? iov[i].l : n;
        memcpy(iov[i].b, src, len);
        src = (const char *)src + len;
        n -= len;
    }
    if (n) abort();
}
static int mock_iov_in_region(const struct lkl_host_iovec *iov, unsigned count,
                              const void *region, size_t region_size)
{
    for (unsigned i = 0; i < count; i++) {
        uintptr_t begin = (uintptr_t)iov[i].base, start = (uintptr_t)region;
        if (begin < start || begin - start > region_size ||
            iov[i].len > region_size - (begin - start))
            return 0;
    }
    return 1;
}
static int m_sendit_core(void *td, struct fsock *s, void *mhv, int flags, void *ctl, int seg)
{
    struct fmsg *m = mhv;
    struct fsock *dst = NULL;
    unsigned long len = mock_iov_length((const struct mock_iov *)m->iov, m->iovlen);
    struct fsock *notify = NULL;
    (void)ctl;
    if (seg != 1 || !(flags & 0x80) || !(flags & 0x20000)) abort();       /* SYSSPACE, DONTWAIT, NOSIGNAL always set */
    if (s->type == 2 && __atomic_load_n(&g_bulk_block, __ATOMIC_ACQUIRE) &&
        port_of(s->addr) == g_bulk_block_port) {
        __atomic_store_n(&g_bulk_entered, 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&g_bulk_block, __ATOMIC_ACQUIRE))
            usleep(500);
    }
    if (s->type == 2 && __atomic_load_n(&g_user_send_block, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_user_send_entered, 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&g_user_send_block, __ATOMIC_ACQUIRE))
            usleep(500);
    }
    pthread_mutex_lock(&fmu);
    if (s->type == 1) {
        if (s->state != S_CONN || s->shut_wr) { pthread_mutex_unlock(&fmu); return 32; }
        if ((flags & 1) && s->peer) {                                        /* FB_MSG_OOB: the byte is out of band */
            s->peer->urgent = 1;
            td_of(td)->retval[0] = (long)len;
            pthread_mutex_unlock(&fmu);
            upcall(s->peer);
            return 0;
        }
        dst = s->peer;
        if (!dst) { pthread_mutex_unlock(&fmu); return 32; }                /* EPIPE */
        if (dst->qlen + len > QCAP) { len = QCAP - dst->qlen; if (!len) { pthread_mutex_unlock(&fmu); return 35; } }
        mock_iov_pull(dst->q + dst->qlen, (const struct mock_iov *)m->iov, m->iovlen, len);
        dst->qlen += (unsigned)len;
        notify = dst;
    } else if (s->type == 3) {                                                 /* raw ICMP: capture, optionally hold or fail */
        int k;

        pthread_mutex_unlock(&fmu);
        while (__atomic_load_n(&g_raw_block, __ATOMIC_SEQ_CST)) usleep(500);
        if (__atomic_load_n(&g_raw_send_err, __ATOMIC_SEQ_CST)) return __atomic_load_n(&g_raw_send_err, __ATOMIC_SEQ_CST);
        if (!m->name || m->namelen != 16 || ((unsigned char *)m->name)[0] != 16 || ((unsigned char *)m->name)[1] != 2) abort();
        k = __atomic_load_n(&g_raw_nsent, __ATOMIC_SEQ_CST) % 256;           /* one sender (the lkl-net thread): fill the slot, then publish it */
        memcpy(g_raw_sent[k].sa, m->name, 16);
        g_raw_sent[k].len = (unsigned)len;
        mock_iov_pull(g_raw_sent[k].data, (const struct mock_iov *)m->iov, m->iovlen,
                      len < sizeof(g_raw_sent[k].data) ? len : sizeof(g_raw_sent[k].data));
        __atomic_add_fetch(&g_raw_nsent, 1, __ATOMIC_SEQ_CST);
        td_of(td)->retval[0] = (long)len;
        return 0;
    } else {
        const unsigned char *to = m->name ? m->name : s->addr + 64;
        if (m->name && s->dgconn) { pthread_mutex_unlock(&fmu); return 56; }          /* EISCONN */
        dst = find_dgram(to);
        if (!dst) { td_of(td)->retval[0] = (long)len; pthread_mutex_unlock(&fmu); return 0; }   /* dropped like UDP */
        if (dst->qlen + 4 + 28 + len > QCAP) { pthread_mutex_unlock(&fmu); return 35; }
        if (!s->alen) { memset(s->addr, 0, 16); s->addr[0] = 16; s->addr[1] = 2; s->addr[4] = 127; s->addr[7] = 1;
                        s->addr[2] = (unsigned char)(next_port >> 8); s->addr[3] = (unsigned char)next_port; next_port++; s->alen = 16; }
        { unsigned l32 = (unsigned)len; memcpy(dst->q + dst->qlen, &l32, 4); }
        memset(dst->q + dst->qlen + 4, 0, 28);
        memcpy(dst->q + dst->qlen + 4, s->addr, s->alen);
        if (g_force_src[0]) memcpy(dst->q + dst->qlen + 4 + 4, g_force_src, 4);
        mock_iov_pull(dst->q + dst->qlen + 32, (const struct mock_iov *)m->iov, m->iovlen, len);
        dst->qlen += 32 + (unsigned)len;
        notify = dst;
    }
    mock_sync(s);
    td_of(td)->retval[0] = (long)len;
    pthread_mutex_unlock(&fmu);
    if (notify) upcall(notify);
    return 0;
}
static int m_sendit(void *td, int fd, void *mhv, int flags, void *ctl, int seg)
{
    return m_sendit_core(td, fdt[fd]->so, mhv, flags, ctl, seg);
}
static __thread int *direct_call_seen;
static int m_sosend(void *sov, void *to, void *uiov, void *top, void *ctl, int flags, void *td)
{
    struct muio *u = uiov;
    struct fmsg msg = { .name = to, .namelen = to ? *(unsigned char *)to : 0,
                        .iov = u->iov, .iovlen = u->iovcnt };
    int e;

    (void)top;
    if (u->segflg != 1 || u->rw != 1 || u->td != td)
        abort();
    if (direct_call_seen != NULL)
        ++*direct_call_seen;
    if (g_sosend_nombuf)
        return LKL_SOSEND_NOMBUF;
    e = m_sendit_core(td, sov, &msg, flags, ctl, u->segflg);
    if (e == 0)
        u->resid -= td_of(td)->retval[0];
    return e;
}

static __thread int *direct_recv_seen;
static int m_soreceive(void *sov, void **psa, void *uiov, void **mp0, void **ctl, int *flagsp)
{
    struct fsock *s = sov;
    struct muio *u = uiov;
    struct mock_iov *iov = u->iov;
    unsigned long want = u->resid, n;
    if (direct_recv_seen != NULL)
        ++*direct_recv_seen;
    (void)mp0;
    if (ctl) *ctl = NULL;
    if (u->segflg != 1 || u->rw != 0 || !(*flagsp & 0x80)) abort();
    if (*flagsp & FB_MSG_WAITALL) abort(); /* worker must never enter FreeBSD's blocking WAITALL inner loop */
    if (__atomic_load_n(&g_user_recv_block, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_user_recv_entered, 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&g_user_recv_block, __ATOMIC_ACQUIRE))
            usleep(500);
    }
    pthread_mutex_lock(&fmu);
    if (*flagsp & 1) {                                                        /* FB_MSG_OOB */
        if (!s->urgent) { pthread_mutex_unlock(&fmu); return 35; }          /* EWOULDBLOCK */
        if (!(*flagsp & 2)) s->urgent = 0;                                 /* MSG_PEEK leaves it */
        mock_iov_push(iov, u->iovcnt, "U", 1);
        u->resid -= 1;
        mock_sync(s);
        pthread_mutex_unlock(&fmu);
        return 0;
    }
    if (s->type == 1) {
        if (!s->qlen && s->so_error) {                               /* soreceive reports (and clears) so_error */
            int er = s->so_error;

            s->so_error = 0;
            pthread_mutex_unlock(&fmu);
            return er;
        }
        if (!s->qlen && (s->state == S_NEW || s->state == S_BOUND) && !s->connect_to && !s->peer_gone && !s->peer) {   /* FreeBSD soreceive: a stream socket that never started connecting */
            pthread_mutex_unlock(&fmu);
            return 57;                                                                                               /* ENOTCONN (not EWOULDBLOCK) */
        }
        if (!s->qlen) {
            int eof = s->peer_gone || s->shut_rd || (s->peer && s->peer->shut_wr);
            pthread_mutex_unlock(&fmu);
            *flagsp = 0;
            return eof ? 0 : 35;
        }
        n = want < s->qlen ? want : s->qlen;
        mock_iov_push(iov, u->iovcnt, s->q, n);
        if (!(*flagsp & 2)) {                                        /* MSG_PEEK leaves the data queued */
            memmove(s->q, s->q + n, s->qlen - n);
            s->qlen -= (unsigned)n;
        }
        u->resid = (long)(want - n);
        *psa = NULL;
        *flagsp = 0;
        mock_sync(s);
        pthread_mutex_unlock(&fmu);
        if (s->peer) upcall(s->peer);
        return 0;
    }
    if (!s->qlen) { pthread_mutex_unlock(&fmu); return 35; }
    {
        unsigned len, rec;
        unsigned char *sa = malloc(28);

        memcpy(&len, s->q, 4);
        memcpy(sa, s->q + 4, 28);
        n = len < want ? len : want;
        mock_iov_push(iov, u->iovcnt, s->q + 32, n);
        rec = 32 + len;
        if (!(*flagsp & 2)) {                                            /* MSG_PEEK leaves the datagram queued */
            memmove(s->q, s->q + rec, s->qlen - rec);
            s->qlen -= rec;
        }
        u->resid = (long)(want - n);
        *psa = sa;
        *flagsp = len > want ? 0x10 : 0;                                 /* MSG_TRUNC */
        if (ctl && g_ctl_on) {                                           /* control data: destination (+ TTL), one mbuf per message */
            struct mmbuf *first = mk_cmsg(0, 7, g_ctl_dst, 4);

            struct mmbuf *last = first;

            if (g_ctl_ttl >= 0) { unsigned char ttl = (unsigned char)g_ctl_ttl; last->next = mk_cmsg(0, 65, &ttl, 1); last = last->next; }       /* IP_RECVTTL: a u_char */
            if (g_ctl_tos >= 0) { unsigned char t = (unsigned char)g_ctl_tos; last->next = mk_cmsg(0, 68, &t, 1); last = last->next; }   /* IP_RECVTOS: one byte */
            if (g_ctl_tclass >= 0) { last->next = mk_cmsg(41, 61, &g_ctl_tclass, 4); last = last->next; }                              /* IPV6_TCLASS: an int */
            if (g_ctl_dst6_on) { unsigned char pi[20]; memcpy(pi, g_ctl_dst6, 16); memset(pi + 16, 0, 4); pi[16] = 3; last->next = mk_cmsg(41, 46, pi, 20); last = last->next; }
            *ctl = first;
        }
    }
    mock_sync(s);
    pthread_mutex_unlock(&fmu);
    return 0;
}
static int m_sopoll(void *sov, int events, void *cred, void *td)
{
    (void)sov; (void)events; (void)cred; (void)td;
    fprintf(stderr, "sopoll() must never be called: its not-ready path runs selrecord() on a thread without td_sel\n");
    abort();
}
static void m_soupcall_set(void *so, int which, int (*f)(void *, void *, int), void *arg)
{
    struct fsock *s = so;
    if (which != 0 && which != 1) abort();                   /* 14.4 enum sb_which: SO_RCV 0, SO_SND 1 */
    if (s->state == S_LISTEN) abort();                      /* 14.4: sockbuf upcalls on a listener corrupt sol_lock */
    pthread_mutex_lock(&fmu);
    if (which == 0) {
        __atomic_store_n(&s->up_rcv_arg, arg, __ATOMIC_RELEASE);
        __atomic_store_n(&s->up_rcv, f, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&s->up_snd_arg, arg, __ATOMIC_RELEASE);
        __atomic_store_n(&s->up_snd, f, __ATOMIC_RELEASE);
    }
    __atomic_add_fetch(&upcalls_set, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&fmu);
}
static void m_soupcall_clear(void *so, int which)
{
    struct fsock *s = so;
    if (s->state == S_LISTEN) abort();
    pthread_mutex_lock(&fmu);
    if (which == 0)
        __atomic_store_n(&s->up_rcv, NULL, __ATOMIC_RELEASE);
    else
        __atomic_store_n(&s->up_snd, NULL, __ATOMIC_RELEASE);
    __atomic_sub_fetch(&upcalls_set, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&fmu);
}
static void m_solisten_upcall_set(void *so, int (*f)(void *, void *, int), void *arg)
{
    struct fsock *s = so;
    if (s->state != S_LISTEN) abort();
    pthread_mutex_lock(&fmu);
    __atomic_store_n(&s->up_rcv_arg, arg, __ATOMIC_RELEASE);
    __atomic_store_n(&s->up_rcv, f, __ATOMIC_RELEASE);
    __atomic_store_n(&s->up_snd, NULL, __ATOMIC_RELEASE);
    if (f) __atomic_add_fetch(&upcalls_set, 1, __ATOMIC_RELAXED); else __atomic_sub_fetch(&upcalls_set, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&fmu);
}
static int m_fget(void *td, int fd, const void *rights, void **fpp)
{
    (void)td; (void)rights;
    pthread_mutex_lock(&fmu);
    if (!fdt[fd]) { pthread_mutex_unlock(&fmu); return 9; }
    fdt[fd]->refs++;
    *fpp = fdt[fd];
    pthread_mutex_unlock(&fmu);
    return 0;
}
static int m_fdrop(void *fp, void *td)
{
    struct ffile *f = fp;
    (void)td;
    pthread_mutex_lock(&fmu);
    if (--f->refs == 0) { fs_free(f->so); free(f); }
    pthread_mutex_unlock(&fmu);
    return 0;
}
static int g_host_ip_on_v6_einval;       /* FreeBSD: an IP-level option on a v6-only socket is EINVAL */
static long g_sopt_calls;
static int g_sopt_fail_name = -1, g_sopt_fail_errno;          /* fault injection: the host refuses this option with this errno */
static _Atomic int g_fwd_level = -1, g_fwd_name = -1, g_fwd_val = -1; /* last option handed to the fake host */
static int so_setopt_mock(struct fsock *s, int level, int name, const void *val, unsigned sz)
{
    if (level == 0xffff && (name == 0x1001 || name == 0x1002) && sz >= 4) {
        if (g_sbuf_max && *(const int *)val > g_sbuf_max) return 55;            /* ENOBUFS */
        if (name == 0x1001) s->sndbuf_req = *(const int *)val; else s->rcvbuf_req = *(const int *)val;
    }
    if (level == 0xffff && name == 0xdead) return 42;
    __atomic_add_fetch(&g_sopt_calls, 1, __ATOMIC_RELAXED);
    if (name == g_sopt_fail_name && g_sopt_fail_errno != 0) return g_sopt_fail_errno;
    g_fwd_level = level; g_fwd_name = name; g_fwd_val = sz >= 4 ? *(const int *)val : -1;
    if (level == 0 && s->fam == 28 && g_host_ip_on_v6_einval) return 22;
    if (sz >= 4 && level != 0xffff) {
        struct fsock *so = s;
        int i, v;

        memcpy(&v, val, 4);
        pthread_mutex_lock(&fmu);
        for (i = 0; i < so->nsopts && !(so->sopts[i].level == level && so->sopts[i].name == name); i++);
        if (i < 16) { so->sopts[i].level = level; so->sopts[i].name = name; so->sopts[i].val = v; if (i == so->nsopts) so->nsopts++; }
        pthread_mutex_unlock(&fmu);
    }
    if (level == 41 && name == 27) { pthread_mutex_lock(&fmu); s->v6only = *(const int *)val; pthread_mutex_unlock(&fmu); }
    return 0;
}
static int m_setsockopt(void *td, int fd, int level, int name, const void *val, int seg, unsigned sz)
{
    (void)td;
    if (seg != 1) abort();
    return so_setopt_mock(fdt[fd]->so, level, name, val, sz);
}
static int so_getopt_mock(struct fsock *s, int level, int name, void *val, unsigned *sz)
{
    int v = 0;
    if (level == 0 && s->fam == 28 && g_host_ip_on_v6_einval) return 22;
    if (level == 6 && name == 32 && *sz >= 1) {
        *(unsigned char *)val = s->state == S_CONN ? 4 : s->state == S_LISTEN ? 1 : 0;
        *sz = 1;
        return 0;
    }
    if (level != 0xffff) {
        int i;

        pthread_mutex_lock(&fmu);
        for (i = 0; i < s->nsopts; i++)
            if (s->sopts[i].level == level && s->sopts[i].name == name) { v = s->sopts[i].val; break; }
        pthread_mutex_unlock(&fmu);
        if (i < s->nsopts) { memcpy(val, &v, 4); *sz = 4; return 0; }
    }
    if (level == 0xffff && name == 0x1007) { pthread_mutex_lock(&fmu); v = s->so_error; s->so_error = 0; pthread_mutex_unlock(&fmu); }   /* reading clears it */
    else if (level == 0xffff && name == 0x1008) v = s->type;
    else if (level == 6 && name == 1) v = 1;
    else return 42;
    memcpy(val, &v, 4);
    *sz = 4;
    return 0;
}
static int m_getsockopt(void *td, int fd, int level, int name, void *val, int seg, unsigned *sz)
{
    (void)td;
    if (seg != 1) abort();
    return so_getopt_mock(fdt[fd]->so, level, name, val, sz);
}
static int so_shutdown_mock(struct fsock *s, int how)
{
    struct fsock *p;

    if (g_shutdown_err) return g_shutdown_err;
    pthread_mutex_lock(&fmu);
    if (s->state != S_CONN) { pthread_mutex_unlock(&fmu); return 57; }
    if (how == 0 || how == 2) s->shut_rd = 1;
    if (how == 1 || how == 2) s->shut_wr = 1;
    mock_sync(s);
    p = s->peer;
    pthread_mutex_unlock(&fmu);
    if (p) upcall(p);
    return 0;
}
static int m_shutdown(void *td, int fd, int how)
{
    (void)td;
    return so_shutdown_mock(fdt[fd]->so, how);
}
static int name_of_so(struct fsock *s, void **sa, unsigned *alen, int peer)
{
    struct fsock *src = peer ? s->peer : s;
    unsigned char *o;
    pthread_mutex_lock(&fmu);
    if (!src || !src->alen) { pthread_mutex_unlock(&fmu); return peer ? 57 : 0 /* unbound: zero address */; }
    o = calloc(1, 128);
    memcpy(o, src->addr, src->alen);
    *sa = o;
    *alen = src->alen;
    pthread_mutex_unlock(&fmu);
    return 0;
}
static int m_getsockname(void *td, int fd, void **sa, unsigned *alen) { (void)td; return name_of_so(fdt[fd]->so, sa, alen, 0); }
static int m_getpeername(void *td, int fd, void **sa, unsigned *alen) { (void)td; return name_of_so(fdt[fd]->so, sa, alen, 1); }
static int m_so_setsockopt(void *so, int level, int name, const void *val, unsigned sz, void *td) { (void)td; return so_setopt_mock(so, level, name, val, sz); }
static int m_so_getsockopt(void *so, int level, int name, void *val, unsigned *sz, void *td) { (void)td; return so_getopt_mock(so, level, name, val, sz); }
static int m_so_shutdown(void *so, int how, void *td) { (void)td; return so_shutdown_mock(so, how); }
static int m_so_sockaddr(void *so, int peer, void **sa)
{
    struct fsock *s = so;
    unsigned len = 0;
    int e = name_of_so(s, sa, &len, peer);

    if (e == 0 && *sa == NULL) {                  /* unbound: the zero address of the family, as the protocol's pru_sockaddr gives it */
        unsigned char *o = calloc(1, 128);

        o[0] = s->fam == 28 ? 28 : 16; o[1] = (unsigned char)s->fam;
        *sa = o;
    }
    return e;
}
static int m_ioctl(void *td, int fd, unsigned long com, void *data)
{
    struct fsock *s = fdt[fd]->so;

    (void)td;
    if (com == FB_FIONWRITE) {
        *(int *)data = __atomic_load_n(&g_tcp_pending, __ATOMIC_RELAXED);
        return 0;
    }
    if (com == 0x40046676UL) {                                                /* FIONSPACE: room in the send queue */
        pthread_mutex_lock(&fmu);
        *(int *)data = s->type == 1 ? (s->peer ? (int)(QCAP - s->peer->qlen) : (int)QCAP) : (int)QCAP;
        pthread_mutex_unlock(&fmu);
        return 0;
    }
    if (com != 0x4004667fUL) return 25;
    *(int *)data = (int)s->qlen;
    return 0;
}
static void m_free_soname(void *sa) { free(sa); }

static int irq_calls, irq_last, irq_off_anchor;
static int irq_overlap_on, irq_overlap_active, irq_overlap_both;
static int up_ctr;
static struct lkl_host_socket_ready ready_map;
static unsigned int ready_count[LKL_HOST_SOCKET_SLOTS], ready_expect, ready_base;

int lkl_trigger_irq(int irq)
{
    if (__atomic_load_n(&irq_overlap_on, __ATOMIC_ACQUIRE)) {
        int active = __atomic_add_fetch(&irq_overlap_active, 1, __ATOMIC_SEQ_CST);

        if (active >= 2)
            __atomic_store_n(&irq_overlap_both, 1, __ATOMIC_RELEASE);
        for (int i = 0; i < 2000 && !__atomic_load_n(&irq_overlap_both, __ATOMIC_ACQUIRE); i++)
            usleep(100);
    }
    unsigned long long words = __atomic_exchange_n(&ready_map.words, 0, __ATOMIC_ACQ_REL);

    while (words) {
        unsigned int word = __builtin_ctzll(words);
        unsigned long long slots = __atomic_exchange_n(&ready_map.slots[word], 0, __ATOMIC_ACQ_REL);

        words &= words - 1;
        while (slots) {
            unsigned int slot = word * 64 + __builtin_ctzll(slots);

            __atomic_add_fetch(&ready_count[slot], 1, __ATOMIC_SEQ_CST);
            slots &= slots - 1;
        }
    }
    __atomic_store_n(&irq_last, irq, __ATOMIC_RELEASE);
    if (host_test_curthread() != lkl_host_anchor_td())
        __atomic_add_fetch(&irq_off_anchor, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&irq_calls, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&irq_overlap_on, __ATOMIC_ACQUIRE))
        __atomic_sub_fetch(&irq_overlap_active, 1, __ATOMIC_SEQ_CST);
    return 0;
}

/* The guest's side of the IRQ mitigation (host_arm() in kernel/arch/lkl/kernel/host_socket.c): a direction's one-shot arm bit.  An upcall raises the IRQ only through it. */
static void arm_dir(unsigned long handle, int snd)
{
    unsigned slot = (unsigned)handle - 1;
    unsigned long long *a = snd ? ready_map.snd_arm : ready_map.rcv_arm;

    __atomic_fetch_or(&a[slot / 64], 1ull << (slot % 64), __ATOMIC_SEQ_CST);
}
static int armed_dir(unsigned long handle, int snd)
{
    unsigned slot = (unsigned)handle - 1;
    unsigned long long *a = snd ? ready_map.snd_arm : ready_map.rcv_arm;

    return (__atomic_load_n(&a[slot / 64], __ATOMIC_SEQ_CST) >> (slot % 64)) & 1;
}
static void arm_both(unsigned long handle)
{
    arm_dir(handle, 0);
    arm_dir(handle, 1);
}

/* ---- test helpers ----------------------------------------------------------------------- */

static int call_raw(int op, struct lkl_host_socket_request *r) { return lkl_net_host_socket(NULL, op, r); }
/* The guest's host_call(): a busy socket is answered at once, never waited behind. */
static int call(int op, struct lkl_host_socket_request *r)
{
    int e;

    while ((e = call_raw(op, r)) == LKL_HOST_SOCKET_BUSY)
        usleep(200);
    return e;
}
static unsigned long mksock(int fam, int type)
{
    struct lkl_host_socket_request r = { .family = fam, .type = type };

    return call(LKL_HOST_SOCKET_CREATE, &r) == 0 ? r.result_handle : 0;
}
static int create_proto(int fam, int type, int protocol)
{
    struct lkl_host_socket_request r = { .family = fam, .type = type, .protocol = protocol };

    return call(LKL_HOST_SOCKET_CREATE, &r);
}
static void gaddr4(unsigned char *a, unsigned port, unsigned char b0, unsigned char b1, unsigned char b2, unsigned char b3)
{
    memset(a, 0, 16);
    a[0] = 2; a[2] = (unsigned char)(port >> 8); a[3] = (unsigned char)port;
    a[4] = b0; a[5] = b1; a[6] = b2; a[7] = b3;
}
static int do_bind(unsigned long h, unsigned char *a, unsigned len)
{
    struct lkl_host_socket_request r = { .handle = h, .address = a, .address_length = len };
    return call(LKL_HOST_SOCKET_BIND, &r);
}
static int do_connect(unsigned long h, unsigned char *a)
{
    struct lkl_host_socket_request r = { .handle = h, .address = a, .address_length = 16 };
    return call(LKL_HOST_SOCKET_CONNECT, &r);
}
static int do_send(unsigned long h, const void *b, unsigned long n, unsigned char *to)
{
    struct lkl_host_socket_request r = { .handle = h, .buffer = (void *)b, .length = n, .address = to, .address_length = to ? 16 : 0 };
    return call(LKL_HOST_SOCKET_SENDMSG, &r);
}
static int do_recv(unsigned long h, void *b, unsigned long n, int flags, unsigned char *from, unsigned *flen, int *rflags)
{
    struct lkl_host_socket_request r = { .handle = h, .buffer = b, .length = n, .flags = flags,
                                         .address = from, .address_length = flen ? *flen : 0 };
    int e = call(LKL_HOST_SOCKET_RECVMSG, &r);
    if (flen) *flen = r.address_length;
    if (rflags) *rflags = r.result_flags;
    return e;
}
static int g_last_hoplimit, g_last_tos, g_last_tclass;
static int do_recv_local(unsigned long h, void *b, unsigned long n, unsigned char *local, unsigned *llen)
{
    unsigned char from[28];
    struct lkl_host_socket_request r = { .handle = h, .buffer = b, .length = n, .address = from, .address_length = 28,
                                         .local_address = local, .local_address_length = *llen, .hoplimit = -1,
                                         .tos = -1, .traffic_class = -1 };
    int e = call(LKL_HOST_SOCKET_RECVMSG, &r);
    *llen = r.local_address_length;
    g_last_hoplimit = r.hoplimit;
    g_last_tos = r.tos;
    g_last_tclass = r.traffic_class;
    return e;
}
static int do_poll(unsigned long h, int ev)
{
    struct lkl_host_socket_request r = { .handle = h, .events = ev };
    return call(LKL_HOST_SOCKET_POLL, &r);
}
static int do_close(unsigned long h)
{
    struct lkl_host_socket_request r = { .handle = h };
    return call(LKL_HOST_SOCKET_CLOSE, &r);
}
static unsigned long do_accept(unsigned long l, int *err)
{
    struct lkl_host_socket_request r = { .handle = l };
    *err = call(LKL_HOST_SOCKET_ACCEPT, &r);
    return *err == 0 ? r.result_handle : 0;
}

/* ---- tests ---------------------------------------------------------------------------------- */

/* dev_usbip.c's path: a native socket the core connected itself becomes a hosted one (lkl_net_adopt), used and closed through the guest's ops; lkl_net_drop
 * closes one nobody received.  Nothing is left open either way. */
static void test_adopt(void)
{
    unsigned char ga[16], fb[16] = { 16, 2, 0x1f, 0x91, 127, 0, 0, 1 }, buf[8], from[28];
    unsigned long srv, handle = 0, acc;
    struct lkl_host_socket_request r;
    struct lkl_net_stats st;
    long fds_before = fds_live;
    unsigned live, armed, flen = sizeof(from);
    void *td = lkl_host_curthread();
    int e, fd, rf, pass;

    lkl_net_stats(&st);
    live = st.sockets_live;
    armed = st.upcalls_armed;
    CHECK((srv = mksock(LX_AF_INET, LX_SOCK_STREAM)) != 0);
    gaddr4(ga, 0x1f91, 127, 0, 0, 1);
    CHECK(do_bind(srv, ga, 16) == 0);
    r = (struct lkl_host_socket_request){ .handle = srv, .backlog = 4 };
    CHECK(call(LKL_HOST_SOCKET_LISTEN, &r) == 0);
    for (pass = 0; pass < 2; pass++) {
        CHECK(ki.kern_socket(td, 2, 1 | 0x20000000, 0) == 0);           /* the mock's sockets are nonblocking from the start */
        fd = (int)((struct mock_td *)td)->retval[0];
        e = ((int (*)(void *, int, int, void *))(void *)ki.kern_connectat)(td, -100, fd, fb);
        CHECK(e == 0 || e == 36);                                       /* EINPROGRESS */
        lkl_fd_acct_open(LKL_FA_SOCK);
        CHECK(lkl_net_adopt(fd, &handle) == 0 && handle != 0);
        CHECK(do_poll(srv, LKL_HOST_SOCKET_READABLE) & LKL_HOST_SOCKET_READABLE);
        CHECK((acc = do_accept(srv, &e)) != 0);
        lkl_net_stats(&st);
        CHECK(st.sockets_live == live + 3 && st.upcalls_armed > armed);
        if (pass == 0) {
            CHECK(do_send(handle, "urb", 3, NULL) == 3);
            CHECK(do_recv(acc, buf, sizeof(buf), 0, from, &flen, &rf) == 3 && memcmp(buf, "urb", 3) == 0);
            CHECK(do_close(handle) == 0);                               /* the guest closes what it adopted */
        } else {
            lkl_net_drop(handle);                                       /* nobody received it */
        }
        CHECK(do_close(handle) == -LX_EBADF);
        lkl_net_drop(handle);                                           /* stale: nothing */
        CHECK(do_close(acc) == 0);
    }
    CHECK(do_close(srv) == 0);
    lkl_net_stats(&st);
    CHECK(st.sockets_live == live && st.upcalls_armed == armed && fds_live == fds_before);
}

static void test_tcp_user_timeout(void)
{
    const int events = LKL_HOST_SOCKET_READABLE | LKL_HOST_SOCKET_WRITABLE;
    unsigned char addr[16], byte;
    int ms = -1, err, i;
    unsigned long listener = mksock(LX_AF_INET, LX_SOCK_STREAM);
    unsigned long client = mksock(LX_AF_INET, LX_SOCK_STREAM), peer;
    struct lkl_host_socket_request r = { .handle = listener, .backlog = 1 };
    struct lkl_host_socket_request opt = {
        .handle = listener, .level = LX_IPPROTO_TCP, .option_name = 18,
        .option = &ms, .option_length = sizeof(ms),
    };

    CHECK(call(LKL_HOST_SOCKET_GETSOCKOPT, &opt) == 0 && ms == 0);
    ms = -1;
    CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &opt) == -LX_EINVAL);
    ms = 120000;
    CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &opt) == 0);
    CHECK(g_fwd_level == 6 && g_fwd_name == 68 && g_fwd_val == 120);
    opt.option_length = 2;
    CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &opt) == -LX_EINVAL);
    opt.option_length = sizeof(ms);
    gaddr4(addr, 6311, 127, 0, 0, 1);
    CHECK(do_bind(listener, addr, sizeof(addr)) == 0);
    CHECK(call(LKL_HOST_SOCKET_LISTEN, &r) == 0);
    CHECK(do_connect(client, addr) == -LX_EINPROGRESS);
    peer = do_accept(listener, &err);
    CHECK(err == 0);
    opt.handle = peer;
    ms = 0;
    CHECK(call(LKL_HOST_SOCKET_GETSOCKOPT, &opt) == 0 && ms == 120000);

    /* An old host gets the exact guest value without the native timer.
     * No queued data must not arm it; an ACK before the deadline restarts
     * the progress clock, and clearing the option cancels the deadline. */
    g_sopt_fail_name = 68;
    g_sopt_fail_errno = 42;
    opt.handle = client;
    ms = 180;
    CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &opt) == 0);
    sleep_ms(200);
    CHECK((do_poll(client, events) & LKL_HOST_SOCKET_HANGUP) == 0);
    ms = 0;
    CHECK(call(LKL_HOST_SOCKET_GETSOCKOPT, &opt) == 0 && ms == 180);
    set_pending(4);
    CHECK(do_send(client, "ping", 4, NULL) == 4);
    sleep_ms(105);
    set_pending(2);
    sleep_ms(105);
    CHECK((do_poll(client, events) & LKL_HOST_SOCKET_HANGUP) == 0);
    ms = 0;
    CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &opt) == 0);
    sleep_ms(200);
    CHECK((do_poll(client, events) & LKL_HOST_SOCKET_HANGUP) == 0);

    ms = 40;
    CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &opt) == 0);   /* existing queued data */
    for (i = 0; i < 400 && !(do_poll(client, events) & LKL_HOST_SOCKET_ERROR); i++)
        sleep_ms(2);
    CHECK(i < 400);
    CHECK(g_fwd_level == FB_SOL_SOCKET && g_fwd_name == FB_SO_LINGER && g_fwd_val == 1);
    CHECK(do_recv(client, &byte, sizeof(byte), 0, NULL, NULL, NULL) == -LX_ETIMEDOUT);
    CHECK(do_recv(client, &byte, sizeof(byte), 0, NULL, NULL, NULL) == 0);
    CHECK(do_send(client, "x", 1, NULL) == -LX_EPIPE);
    CHECK((do_poll(client, events) & (LKL_HOST_SOCKET_ERROR | LKL_HOST_SOCKET_HANGUP)) == LKL_HOST_SOCKET_HANGUP);
    ms = 0;
    CHECK(call(LKL_HOST_SOCKET_GETSOCKOPT, &opt) == 0 && ms == 40);
    set_pending(0);
    g_sopt_fail_name = -1;
    g_sopt_fail_errno = 0;
    CHECK(do_close(client) == 0 && do_close(peer) == 0 && do_close(listener) == 0);
}

static void test_bind_ports(void)
{
    const int types[] = { LX_SOCK_STREAM, LX_SOCK_DGRAM };

    for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        struct mock_td td = { 0 };
        unsigned char native[16] = { 16, 2, 0x63, 0x44 };
        unsigned char addr[16], name[16];
        int fd, expected_port;
        unsigned long s, loop;
        struct lkl_host_socket_request n = { .address = name, .address_length = sizeof(name) };

        /* Occupy the native port outside the guest socket registry. */
        CHECK(m_socket(&td, FB_AF_INET, types[i] | FB_SOCK_NONBLOCK, 0) == 0);
        fd = (int)td.retval[0];
        CHECK(m_bindat(&td, FB_AT_FDCWD, fd, native) == 0);
        s = mksock(LX_AF_INET, types[i]);
        CHECK(s != 0);
        gaddr4(addr, port_of(native), 0, 0, 0, 0);
        CHECK(do_bind(s, addr, sizeof(addr)) == -LX_EADDRINUSE);
        loop = mksock(LX_AF_INET, types[i]);
        CHECK(loop != 0);
        gaddr4(addr, port_of(native), 127, 0, 0, 53);
        CHECK(do_bind(loop, addr, sizeof(addr)) == 0);
        n.handle = loop;
        CHECK(call(LKL_HOST_SOCKET_GETSOCKNAME, &n) == 0 &&
              memcmp(name, addr, sizeof(addr)) == 0);
        CHECK(do_close(loop) == 0);
        gaddr4(addr, port_of(native), 0, 0, 0, 0);
        CHECK(m_close(&td, fd) == 0);
        CHECK(do_bind(s, addr, sizeof(addr)) == 0);
        n.handle = s;
        CHECK(call(LKL_HOST_SOCKET_GETSOCKNAME, &n) == 0 && port_of(name) == port_of(native));
        CHECK(do_close(s) == 0);

        s = mksock(LX_AF_INET, types[i]);
        CHECK(s != 0);
        gaddr4(addr, 22, 0, 0, 0, 0);
        g_privileged_bind_err = 13;
        CHECK(do_bind(s, addr, sizeof(addr)) == -LX_EACCES);
        g_privileged_bind_err = 0;
        CHECK(do_bind(s, addr, sizeof(addr)) == 0);
        n.handle = s;
        CHECK(call(LKL_HOST_SOCKET_GETSOCKNAME, &n) == 0 && port_of(name) == 22);
        CHECK(do_close(s) == 0);

        s = mksock(LX_AF_INET, types[i]);
        CHECK(s != 0);
        gaddr4(addr, 0, 127, 0, 0, 1);
        expected_port = next_port;
        CHECK(do_bind(s, addr, sizeof(addr)) == 0);
        n.handle = s;
        CHECK(call(LKL_HOST_SOCKET_GETSOCKNAME, &n) == 0 && port_of(name) == expected_port);
        CHECK(do_close(s) == 0);
    }
}

static void test_xlate(void)
{
    unsigned char lx[28] = { 0 }, fb[28] = { 0 }, back[28] = { 0 };
    unsigned fl = 0, bl;
    int nl, nn, ign;

    CHECK(lkl_net_errno_to_linux(0) == 0 && lkl_net_errno_to_linux(35) == LX_EAGAIN &&
          lkl_net_errno_to_linux(36) == LX_EINPROGRESS && lkl_net_errno_to_linux(61) == LX_ECONNREFUSED &&
          lkl_net_errno_to_linux(48) == LX_EADDRINUSE && lkl_net_errno_to_linux(32) == LX_EPIPE &&
          lkl_net_errno_to_linux(54) == LX_ECONNRESET && lkl_net_errno_to_linux(57) == LX_ENOTCONN &&
          lkl_net_errno_to_linux(60) == LX_ETIMEDOUT && lkl_net_errno_to_linux(9999) == LX_EIO);
    CHECK(lkl_net_errno_to_linux(40) == LX_EMSGSIZE && lkl_net_errno_to_linux(47) == LX_EAFNOSUPPORT &&
          lkl_net_errno_to_linux(43) == LX_EPROTONOSUPPORT && lkl_net_errno_to_linux(42) == LX_ENOPROTOOPT);

    gaddr4(lx, 0x1f90, 10, 1, 2, 3);
    CHECK(lkl_net_sockaddr_to_native(lx, 16, fb, &fl) == 0 && fl == 16 && fb[0] == 16 && fb[1] == FB_AF_INET &&
          fb[2] == 0x1f && fb[3] == 0x90 && fb[4] == 10 && fb[7] == 3);
    bl = 28;
    CHECK(lkl_net_sockaddr_to_linux(fb, 16, back, &bl) == 0 && bl == 16 && memcmp(back, lx, 16) == 0);
    bl = 8;
    CHECK(lkl_net_sockaddr_to_linux(fb, 16, back, &bl) == -LX_EINVAL && bl == 16);      /* buffer too small: required size */
    bl = 0;
    CHECK(lkl_net_sockaddr_to_linux(fb, 16, NULL, &bl) == 0 && bl == 16);
    memset(lx, 0, sizeof(lx));
    lx[0] = LX_AF_INET6; lx[2] = 0; lx[3] = 53; lx[8 + 15] = 1; lx[24] = 5;
    CHECK(lkl_net_sockaddr_to_native(lx, 28, fb, &fl) == 0 && fl == 28 && fb[0] == 28 && fb[1] == FB_AF_INET6 && fb[23] == 1 && fb[24] == 5);
    bl = 28;
    CHECK(lkl_net_sockaddr_to_linux(fb, 28, back, &bl) == 0 && bl == 28 && back[0] == LX_AF_INET6 && memcmp(back + 2, lx + 2, 26) == 0);
    CHECK(lkl_net_sockaddr_to_native(lx, 20, fb, &fl) == -LX_EAFNOSUPPORT);             /* short v6 */
    lx[0] = 1;
    CHECK(lkl_net_sockaddr_to_native(lx, 28, fb, &fl) == -LX_EAFNOSUPPORT);             /* AF_UNIX */
    CHECK(lkl_net_sockaddr_to_native(NULL, 28, fb, &fl) == -LX_EINVAL);

    CHECK(lkl_net_family_to_native(LX_AF_INET) == FB_AF_INET && lkl_net_family_to_native(LX_AF_INET6) == FB_AF_INET6 &&
          lkl_net_family_to_native(1) == -1);
    CHECK(lkl_net_type_to_native(LX_SOCK_STREAM) == 1 && lkl_net_type_to_native(LX_SOCK_DGRAM) == 2 && lkl_net_type_to_native(3) == -1);
    CHECK(lkl_net_msgflags_to_native(LX_MSG_PEEK | LX_MSG_DONTWAIT | LX_MSG_NOSIGNAL) == (FB_MSG_PEEK | FB_MSG_DONTWAIT | FB_MSG_NOSIGNAL));
    CHECK(lkl_net_msgflags_to_native(LX_MSG_OOB | LX_MSG_WAITALL | LX_MSG_TRUNC | LX_MSG_DONTROUTE) ==
          (FB_MSG_OOB | FB_MSG_WAITALL | FB_MSG_TRUNC | FB_MSG_DONTROUTE));
    CHECK(lkl_net_msgflags_to_linux(FB_MSG_TRUNC | FB_MSG_CTRUNC | FB_MSG_PEEK) == (LX_MSG_TRUNC | LX_MSG_CTRUNC));

    CHECK(lkl_net_sockopt_to_native(LX_SOL_SOCKET, 2, &nl, &nn, &ign) == 0 && nl == 0xffff && nn == 4 && !ign);       /* REUSEADDR */
    CHECK(lkl_net_sockopt_to_native(LX_SOL_SOCKET, 4, &nl, &nn, &ign) == 0 && nn == 0x1007);                          /* SO_ERROR */
    CHECK(lkl_net_sockopt_to_native(LX_SOL_SOCKET, 13, &nl, &nn, &ign) == 0 && ign);                                  /* LINGER ignored */
    CHECK(lkl_net_sockopt_to_native(LX_IPPROTO_TCP, 1, &nl, &nn, &ign) == 0 && nl == 6 && nn == 1);
    CHECK(lkl_net_sockopt_to_native(LX_IPPROTO_TCP, 4, &nl, &nn, &ign) == 0 && nn == 256);
    CHECK(lkl_net_sockopt_to_native(LX_IPPROTO_IP, 2, &nl, &nn, &ign) == 0 && nn == 4);
    CHECK(lkl_net_sockopt_to_native(LX_IPPROTO_IPV6, 26, &nl, &nn, &ign) == 0 && nl == 41 && nn == 27);
    CHECK(lkl_net_sockopt_to_native(LX_SOL_SOCKET, 99, &nl, &nn, &ign) == -LX_ENOPROTOOPT);
    CHECK(lkl_net_sockopt_to_native(77, 1, &nl, &nn, &ign) == -LX_ENOPROTOOPT);
}

static int irq_pred_calls(void) { return __atomic_load_n(&irq_calls, __ATOMIC_SEQ_CST) > up_ctr; }

static int ready_pred(void) { return __atomic_load_n(&ready_count[ready_expect], __ATOMIC_SEQ_CST) > ready_base; }

static void test_ready_slots(void)
{
    unsigned long sockets[67];
    unsigned char addr[16];
    unsigned int i, others;

    for (i = 0; i < sizeof(sockets) / sizeof(sockets[0]); i++) {
        sockets[i] = mksock(LX_AF_INET, LX_SOCK_DGRAM);
        CHECK(sockets[i] != 0);
    }
    /* The receiver is in another bitmap word from the sender. */
    ready_expect = (unsigned int)sockets[65] - 1;
    CHECK(ready_expect / 64 != ((unsigned int)sockets[0] - 1) / 64);
    others = __atomic_load_n(&ready_count[(unsigned int)sockets[66] - 1], __ATOMIC_SEQ_CST);
    gaddr4(addr, 19191, 127, 0, 0, 1);
    CHECK(do_bind(sockets[65], addr, sizeof(addr)) == 0);
    for (i = 0; i < 2; i++) {
        arm_dir(sockets[65], 0);                                         /* the guest saw the receiver not ready */
        ready_base = __atomic_load_n(&ready_count[ready_expect], __ATOMIC_SEQ_CST);
        CHECK(do_send(sockets[0], "r", 1, addr) == 1);
        CHECK(wait_for(ready_pred, 2000));
    }
    CHECK(__atomic_load_n(&ready_count[(unsigned int)sockets[66] - 1], __ATOMIC_SEQ_CST) == others);
    for (i = 0; i < sizeof(sockets) / sizeof(sockets[0]); i++)
        CHECK(do_close(sockets[i]) == 0);
}

static void test_socket_capacity(void)
{
    static unsigned long handles[LKL_HOST_SOCKET_SLOTS];
    struct lkl_net_stats st;
    unsigned long replacement;
    unsigned int last = LKL_HOST_SOCKET_SLOTS - 1, i;
    unsigned char addr[16];

    g_socket_err = 24; /* native EMFILE, not the core's 4,096-slot cap */
    CHECK(create_proto(LX_AF_INET, LX_SOCK_DGRAM, 0) == -LX_EMFILE);
    g_socket_err = 0;
    lkl_net_stats(&st);
    CHECK(st.native_fd_full == 1 && st.slots_full == 0);
    for (i = 0; i <= last; i++) {
        handles[i] = mksock(LX_AF_INET, LX_SOCK_DGRAM);
        CHECK(handles[i] != 0 && (unsigned int)handles[i] == i + 1);
    }
    CHECK(create_proto(LX_AF_INET, LX_SOCK_DGRAM, 0) == -LX_EMFILE);
    lkl_net_stats(&st);
    CHECK(st.sockets_live == LKL_HOST_SOCKET_SLOTS && st.sockets_peak == LKL_HOST_SOCKET_SLOTS &&
          st.slots_full == 1 && st.native_fd_full == 1 && fds_live == LKL_HOST_SOCKET_SLOTS);
    {   /* NT1 line is bounded; KF1 ledger agrees with the mock's descriptor table */
        char line[200];
        int n = lkl_net_io_line(line, sizeof(line));

        CHECK(n == (int)strlen(line) && n > 0 && n <= 199 && strncmp(line, "net q=", 6) == 0);
        CHECK((long)(lkl_fd_acct[LKL_FA_SOCK][0] - lkl_fd_acct[LKL_FA_SOCK][1]) == (long)fds_live);
    }

    /* The highest bit of the ready summary and the slot word must reach the IRQ. */
    gaddr4(addr, 29792, 127, 0, 0, 1);
    CHECK(do_bind(handles[last], addr, sizeof(addr)) == 0);
    ready_expect = last;
    arm_dir(handles[last], 0);
    ready_base = __atomic_load_n(&ready_count[last], __ATOMIC_SEQ_CST);
    CHECK(do_send(handles[0], "r", 1, addr) == 1);
    CHECK(wait_for(ready_pred, 2000));

    CHECK(do_close(handles[last]) == 0);
    replacement = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    CHECK(replacement != 0 && (unsigned int)replacement == last + 1 && replacement != handles[last]);
    CHECK(do_close(handles[last]) == -LX_EBADF);
    CHECK(do_close(replacement) == 0);
    for (i = 0; i < last; i++)
        CHECK(do_close(handles[i]) == 0);
    lkl_net_stats(&st);
    CHECK(st.sockets_live == 0 && st.sockets_peak == LKL_HOST_SOCKET_SLOTS && fds_live == 0);
}

/* Readiness is emulated with plain socket calls (sopoll aborts in the mock): listener pre-accept stash, connecting
 * detection, FIONSPACE, MSG_PEEK, sticky so_error. */
static int get_error(unsigned long h)
{
    int err = -1;
    struct lkl_host_socket_request g = { .handle = h, .option = &err, .option_length = 4 };

    return call(LKL_HOST_SOCKET_GET_ERROR, &g) == 0 ? err : -999;
}
static void test_poll_emul(void)
{
    const int R = LKL_HOST_SOCKET_READABLE, W = LKL_HOST_SOCKET_WRITABLE, ER = LKL_HOST_SOCKET_ERROR, H = LKL_HOST_SOCKET_HANGUP;
    unsigned long srv, c1, c2, c3, a1, a2, s2, c4, c5;
    struct fsock *a2so;
    unsigned char ga[16], buf[4096];
    struct lkl_host_socket_request r;
    long fds_before = fds_live;
    int e, i, n;

    srv = mksock(LX_AF_INET, LX_SOCK_STREAM);
    gaddr4(ga, 8081, 0, 0, 0, 0);
    CHECK(do_bind(srv, ga, 16) == 0);
    r = (struct lkl_host_socket_request){ .handle = srv, .backlog = 8 };
    CHECK(call(LKL_HOST_SOCKET_LISTEN, &r) == 0);
    c1 = mksock(LX_AF_INET, LX_SOCK_STREAM);
    c2 = mksock(LX_AF_INET, LX_SOCK_STREAM);
    gaddr4(ga, 8081, 127, 0, 0, 1);
    CHECK(do_connect(c1, ga) == -LX_EINPROGRESS && do_connect(c2, ga) == -LX_EINPROGRESS);

    /* listener: the first poll pre-accepts exactly one connection, accept hands it out first */
    CHECK(do_poll(srv, R) == R && do_poll(srv, R) == R);
    CHECK(do_poll(srv, W) == 0);                                        /* a listener is never writable */
    a1 = do_accept(srv, &e);
    CHECK(a1 != 0 && e == 0);
    CHECK(do_poll(srv, R) == R);                                        /* the second one */
    a2 = do_accept(srv, &e);
    CHECK(a2 != 0 && e == 0);
    a2so = last_accept_so;
    /* Distinct sockbuf callbacks must advance only their own generation. */
    {
        unsigned int slot = (unsigned int)a2 - 1;
        unsigned int rcv = __atomic_load_n(&ready_map.rcv_gen[slot], __ATOMIC_ACQUIRE);
        unsigned int snd = __atomic_load_n(&ready_map.snd_gen[slot], __ATOMIC_ACQUIRE);

        CHECK(a2so->up_rcv != NULL && a2so->up_snd != NULL);
        a2so->up_rcv(a2so, a2so->up_rcv_arg, 0);
        CHECK(__atomic_load_n(&ready_map.rcv_gen[slot], __ATOMIC_ACQUIRE) == rcv + 1);
        CHECK(__atomic_load_n(&ready_map.snd_gen[slot], __ATOMIC_ACQUIRE) == snd);
        a2so->up_snd(a2so, a2so->up_snd_arg, 0);
        CHECK(__atomic_load_n(&ready_map.rcv_gen[slot], __ATOMIC_ACQUIRE) == rcv + 1);
        CHECK(__atomic_load_n(&ready_map.snd_gen[slot], __ATOMIC_ACQUIRE) == snd + 1);
        CHECK(__atomic_load_n(&ready_map.rcv_mask[slot], __ATOMIC_ACQUIRE) == 0);
        CHECK(__atomic_load_n(&ready_map.snd_mask[slot], __ATOMIC_ACQUIRE) == W);
        a2so->rcv.acc = 3;
        a2so->up_rcv(a2so, a2so->up_rcv_arg, 0);
        CHECK(__atomic_load_n(&ready_map.rcv_mask[slot], __ATOMIC_ACQUIRE) == R);
        a2so->rcv.acc = 0;
        a2so->rcv.state = 0x20;
        a2so->up_rcv(a2so, a2so->up_rcv_arg, 0);
        CHECK(__atomic_load_n(&ready_map.rcv_mask[slot], __ATOMIC_ACQUIRE) &
              LKL_HOST_SOCKET_READY_UNKNOWN);
        a2so->rcv.state = 0;
        a2so->snd.flags = 0x1000;                     /* SB_STOP zeros sbspace */
        a2so->up_snd(a2so, a2so->up_snd_arg, 0);
        CHECK(__atomic_load_n(&ready_map.snd_mask[slot], __ATOMIC_ACQUIRE) == 0);
        a2so->snd.flags = 0;
        a2so->snd.ccc = a2so->snd.mbcnt = QCAP;
        a2so->up_snd(a2so, a2so->up_snd_arg, 0);
        CHECK(__atomic_load_n(&ready_map.snd_mask[slot], __ATOMIC_ACQUIRE) == 0);
        a2so->snd.ccc = a2so->snd.mbcnt = 0;
        a2so->so_error = 54;
        a2so->up_snd(a2so, a2so->up_snd_arg, 0);
        CHECK((__atomic_load_n(&ready_map.snd_mask[slot], __ATOMIC_ACQUIRE) &
               (LKL_HOST_SOCKET_ERROR | LKL_HOST_SOCKET_READY_UNKNOWN)) ==
              (LKL_HOST_SOCKET_ERROR | LKL_HOST_SOCKET_READY_UNKNOWN));
        a2so->so_error = 0;
        a2so->up_snd(a2so, a2so->up_snd_arg, 0);
        CHECK(__atomic_load_n(&ready_map.snd_mask[slot], __ATOMIC_ACQUIRE) == W);
        /* A disagreeing PS5 signature scan marks lowat ABSENT.  Neither
         * upcall direction may read the invalid native offset. */
        lkl_core_kabi.sockbuf_sb_lowat = LKL_KABI_ABSENT;
        a2so->up_rcv(a2so, a2so->up_rcv_arg, 0);
        a2so->up_snd(a2so, a2so->up_snd_arg, 0);
        CHECK(__atomic_load_n(&ready_map.rcv_mask[slot], __ATOMIC_ACQUIRE) ==
              LKL_HOST_SOCKET_READY_UNKNOWN);
        CHECK(__atomic_load_n(&ready_map.snd_mask[slot], __ATOMIC_ACQUIRE) ==
              LKL_HOST_SOCKET_READY_UNKNOWN);
        lkl_core_kabi.sockbuf_sb_lowat = offsetof(struct m_sockbuf, lowat);
    }
    CHECK(do_poll(srv, R) == 0);
    CHECK(do_accept(srv, &e) == 0 && e == -LX_EAGAIN);

    /* readable = data (MSG_PEEK leaves it queued), EOF, writable = send-buffer room */
    CHECK(do_poll(a1, R | W) == W);
    CHECK(do_send(c1, "abc", 3, NULL) == 3);
    CHECK(do_poll(a1, R) == R && do_poll(a1, R) == R);                  /* polling does not consume */
    CHECK(do_recv(a1, buf, sizeof(buf), 0, NULL, NULL, NULL) == 3 && buf[0] == 'a');
    CHECK(do_poll(a1, R) == 0);
    {
        struct lkl_host_socket_request sh = { .handle = c1, .how = 1 };

        CHECK(call(LKL_HOST_SOCKET_SHUTDOWN, &sh) == 0);
    }
    CHECK(do_poll(a1, R) == (R | 0x2000));                              /* EOF is readable (+ EPOLLRDHUP: the peer's FIN) ... */
    CHECK(do_recv(a1, buf, sizeof(buf), 0, NULL, NULL, NULL) == 0);
    {
        struct lkl_host_socket_request sh = { .handle = a1, .how = 1 };

        CHECK(call(LKL_HOST_SOCKET_SHUTDOWN, &sh) == 0);
    }
    CHECK(do_poll(a1, R) == (R | H | 0x2000));                          /* ... and with our write side shut it is a hangup too */

    /* writable only while the peer's queue has room */
    for (i = 0; i < 100000; i++)
        if ((n = do_send(c2, buf, sizeof(buf), NULL)) <= 0)
            break;
    CHECK(n == -LX_EAGAIN && do_poll(c2, W) == 0);
    while (do_recv(a2, buf, sizeof(buf), 0, NULL, NULL, NULL) > 0)
        ;
    CHECK(do_poll(c2, W) == W);

    /* an error already pending on a connected socket: ERROR|HANGUP, returned once by GET_ERROR */
    a2so->so_error = 54;                                                /* ECONNRESET */
    CHECK(do_poll(a2, R | W) == (R | W | ER | H));
    CHECK(do_poll(a2, R) == (R | ER | H));                              /* sticky: still reported */
    CHECK(get_error(a2) == LX_ECONNRESET && get_error(a2) == 0);
    CHECK(do_poll(a2, W) == W);

    /* spin regression: POLL pulled the error out of the socket; the guest's next recv must get it ONCE (Linux sock_error), not
     * EAGAIN, otherwise POLL keeps reporting READABLE|ERROR and the guest loops poll/recv forever */
    a2so->so_error = 54;
    CHECK(do_poll(a2, R) == (R | ER | H));
    CHECK(do_recv(a2, buf, sizeof(buf), 0, NULL, NULL, NULL) == -LX_ECONNRESET);
    CHECK(do_poll(a2, R) == 0);                                         /* consumed: no longer readable */
    CHECK(do_recv(a2, buf, sizeof(buf), 0, NULL, NULL, NULL) == -LX_EAGAIN);
    a2so->so_error = 54;                                                /* ... and a pending error fails the next send once */
    CHECK(do_poll(a2, R) == (R | ER | H));
    CHECK(do_send(a2, buf, 1, NULL) == -LX_ECONNRESET);
    CHECK(do_poll(a2, W) == W);
    a2so->so_error = 54;                                                /* MSG_ERRQUEUE: no queue behind a FreeBSD socket */
    CHECK(do_poll(a2, R) == (R | ER | H));
    CHECK(do_recv(a2, buf, sizeof(buf), 0x2000, NULL, NULL, NULL) == -LX_EAGAIN);
    CHECK(do_poll(a2, R) == 0);

    /* a connect that is still in flight is not writable; the handshake completing makes it so */
    slow_connect = 1;
    s2 = mksock(LX_AF_INET, LX_SOCK_STREAM);
    gaddr4(ga, 8082, 0, 0, 0, 0);
    CHECK(do_bind(s2, ga, 16) == 0);
    r = (struct lkl_host_socket_request){ .handle = s2, .backlog = 8 };
    CHECK(call(LKL_HOST_SOCKET_LISTEN, &r) == 0);
    c4 = mksock(LX_AF_INET, LX_SOCK_STREAM);
    gaddr4(ga, 8082, 127, 0, 0, 1);
    CHECK(do_connect(c4, ga) == -LX_EINPROGRESS);
    CHECK(do_poll(c4, W) == 0 && do_poll(c4, R | W) == 0 && do_poll(s2, R) == 0);
    for (i = 3; i < MAXFD; i++)
        if (fdt[i] && fdt[i]->so->connect_to) { mock_finish_connect(i); break; }
    slow_connect = 0;
    CHECK(do_poll(c4, W) == W);
    CHECK(do_poll(s2, R) == R);

    /* a refused connect shows up as ERROR|HANGUP (+ the requested directions), SO_ERROR once */
    async_refuse = 1;
    c5 = mksock(LX_AF_INET, LX_SOCK_STREAM);
    gaddr4(ga, 9, 127, 0, 0, 1);
    CHECK(do_connect(c5, ga) == -LX_EINPROGRESS);
    CHECK(do_poll(c5, W) == (W | ER | H));
    CHECK(get_error(c5) == LX_ECONNREFUSED && get_error(c5) == 0);
    async_refuse = 0;

    /* closing a listener that still holds a pre-accepted connection closes it too */
    c3 = mksock(LX_AF_INET, LX_SOCK_STREAM);
    gaddr4(ga, 8082, 127, 0, 0, 1);
    CHECK(do_connect(c3, ga) == -LX_EINPROGRESS);
    CHECK(do_poll(s2, R) == R);                                         /* c4's connection is accepted into the stash */
    CHECK(do_close(s2) == 0);
    CHECK(do_close(srv) == 0 && do_close(c1) == 0 && do_close(c2) == 0 && do_close(c3) == 0 && do_close(c4) == 0 &&
          do_close(c5) == 0 && do_close(a1) == 0 && do_close(a2) == 0);
    CHECK(fds_live == fds_before);
}

static void test_stream(void)
{
    unsigned long srv, cli, acc;
    unsigned char ga[16], buf[256], from[28];
    unsigned flen;
    int e, rf;
    struct lkl_host_socket_request r;
    struct lkl_net_stats st;
    long fds_before = fds_live;

    CHECK((srv = mksock(LX_AF_INET, LX_SOCK_STREAM)) != 0);
    gaddr4(ga, 8080, 0, 0, 0, 0);
    CHECK(do_bind(srv, ga, 16) == 0);
    {
        int i;
        for (i = 3; i < MAXFD; i++)
            if (fdt[i] && fdt[i]->so->state == S_BOUND && port_of(fdt[i]->so->addr) == 8080)
                break;
        CHECK(i < MAXFD);                                               /* the native TCP socket bound the requested port */
    }
    r = (struct lkl_host_socket_request){ .handle = srv, .backlog = 8 };
    CHECK(call(LKL_HOST_SOCKET_LISTEN, &r) == 0);
    {
        unsigned char name[28]; struct lkl_host_socket_request n = { .handle = srv, .address = name, .address_length = 28 };

        CHECK(call(LKL_HOST_SOCKET_GETSOCKNAME, &n) == 0 && n.address_length == 16 && name[2] == 0x1f && name[3] == 0x90);   /* guest view */
    }
    CHECK(do_poll(srv, LKL_HOST_SOCKET_READABLE) == 0);                 /* nothing pending */
    CHECK(do_accept(srv, &e) == 0 && e == -LX_EAGAIN);

    CHECK((cli = mksock(LX_AF_INET, LX_SOCK_STREAM)) != 0);
    gaddr4(ga, 8080, 127, 0, 0, 1);
    arm_both(srv);
    arm_both(cli);
    up_ctr = __atomic_load_n(&irq_calls, __ATOMIC_SEQ_CST);
    e = do_connect(cli, ga);
    CHECK(e == -LX_EINPROGRESS);                                        /* nonblocking connect, like the user-space host */
    CHECK(wait_for(irq_pred_calls, 2000));                              /* the upcall raised lkl-irq which ran lkl_trigger_irq */
    CHECK(__atomic_load_n(&irq_last, __ATOMIC_ACQUIRE) == 7 &&
          __atomic_load_n(&irq_off_anchor, __ATOMIC_ACQUIRE) > 0);        /* net IRQ belongs to a non-anchor pump */
    CHECK(do_poll(srv, LKL_HOST_SOCKET_READABLE) == LKL_HOST_SOCKET_READABLE);        /* listener readable: pending accept */
    CHECK((do_poll(cli, LKL_HOST_SOCKET_WRITABLE) & LKL_HOST_SOCKET_WRITABLE) != 0);
    {
        int err = -1;
        struct lkl_host_socket_request g = { .handle = cli, .option = &err, .option_length = 4 };

        CHECK(call(LKL_HOST_SOCKET_GET_ERROR, &g) == 0 && err == 0);
    }
    CHECK(do_connect(cli, ga) == -LX_EISCONN);
    acc = do_accept(srv, &e);
    CHECK(acc != 0 && e == 0);
    CHECK(do_poll(srv, LKL_HOST_SOCKET_READABLE) == 0);                 /* backlog consumed */
    {
        unsigned char *region = aligned_alloc(4096, 16384);
        struct lkl_host_iovec sendv[2], recvv[2];
        struct lkl_host_socket_request io;

        CHECK(region != NULL);
        if (region != NULL) {
            memset(region + 7, 'A', 4089);
            memset(region + 4096, 'B', 2000);
            sendv[0] = (struct lkl_host_iovec){ region + 7, 4089 };
            sendv[1] = (struct lkl_host_iovec){ region + 4096, 2000 };
            recvv[0] = (struct lkl_host_iovec){ region + 8192 + 3, 4093 };
            recvv[1] = (struct lkl_host_iovec){ region + 12288, 1996 };
            CHECK(mock_iov_in_region(sendv, 2, region, 16384));
            CHECK(mock_iov_in_region(recvv, 2, region, 16384));
            CHECK(!mock_iov_in_region(&(struct lkl_host_iovec){ region + 16383, 2 },
                                      1, region, 16384)); /* reject a segment past the mapped region */
            io = (struct lkl_host_socket_request){ .handle = cli, .iov = sendv, .iovcnt = 2, .length = 6089 };
            CHECK(call(LKL_HOST_SOCKET_SENDMSG, &io) == 6089);
            io = (struct lkl_host_socket_request){ .handle = acc, .iov = recvv, .iovcnt = 2, .length = 6089 };
            CHECK(call(LKL_HOST_SOCKET_RECVMSG, &io) == 6089);
            CHECK(!memcmp(region + 8192 + 3, region + 7, 4089) &&
                  !memcmp(region + 8192 + 3 + 4089, region + 4096, 4) &&
                  !memcmp(region + 12288, region + 4100, 1996));
            free(region);
        }
    }

    CHECK(do_recv(acc, buf, sizeof(buf), 0, NULL, NULL, NULL) == -LX_EAGAIN);
    CHECK(do_send(cli, "hello", 5, NULL) == 5);
    CHECK(do_poll(acc, LKL_HOST_SOCKET_READABLE) == LKL_HOST_SOCKET_READABLE);
    {
        int n = 0;
        struct lkl_host_socket_request q = { .handle = acc, .command = LX_SIOCINQ, .option = &n };

        CHECK(call(LKL_HOST_SOCKET_IOCTL, &q) == 0 && n == 5);          /* FIONREAD */
        q.command = 0x1234;
        CHECK(call(LKL_HOST_SOCKET_IOCTL, &q) == -LX_ENOTTY);
    }
    flen = 0;
    CHECK(do_recv(acc, buf, 3, LX_MSG_PEEK, NULL, &flen, &rf) == 3 && memcmp(buf, "hel", 3) == 0);
    CHECK(do_recv(acc, buf, sizeof(buf), 0, NULL, &flen, &rf) == 5 && memcmp(buf, "hello", 5) == 0 && flen == 0 && rf == 0);
    CHECK(do_send(acc, "world!", 6, NULL) == 6);
    CHECK(do_recv(cli, buf, sizeof(buf), 0, from, &(unsigned){ 28 }, &rf) == 6 && memcmp(buf, "world!", 6) == 0);
    CHECK(do_send(cli, "abc", 3, NULL) == 3);
    CHECK(do_recv(acc, buf, 6, LX_MSG_WAITALL, NULL, NULL, NULL) == 3 &&
          memcmp(buf, "abc", 3) == 0);

    {
        struct lkl_host_socket_request g = { .handle = acc, .address = from, .address_length = 28 };

        CHECK(call(LKL_HOST_SOCKET_GETPEERNAME, &g) == 0 && g.address_length == 16 && from[0] == LX_AF_INET && from[4] == 127);
        g.handle = srv;
        CHECK(call(LKL_HOST_SOCKET_GETPEERNAME, &g) == -LX_ENOTCONN);   /* FreeBSD ENOTCONN -> Linux */
    }

    /* large transfer through the 64 KiB queue, in order */
    {
        static unsigned char big[40000], got[40000];
        unsigned i, off = 0;
        int n;

        for (i = 0; i < sizeof(big); i++)
            big[i] = (unsigned char)(i * 31 + 7);
        CHECK(do_send(cli, big, sizeof(big), NULL) == (int)sizeof(big));
        while (off < sizeof(got) && (n = do_recv(acc, got + off, 1000, 0, NULL, NULL, NULL)) > 0)
            off += (unsigned)n;
        CHECK(off == sizeof(got) && memcmp(big, got, sizeof(big)) == 0);
    }

    /* urgent data: a send with MSG_OOB makes the peer's poll(EPOLLPRI 0x2) ready (only when asked for), recv(MSG_OOB|PEEK) leaves it, recv(MSG_OOB) consumes it */
    {
        struct lkl_host_socket_request ou = { .handle = cli, .buffer = (void *)"U", .length = 1, .flags = LX_MSG_OOB };
        unsigned char b1;

        CHECK(do_poll(acc, LKL_HOST_SOCKET_READABLE | 0x2) == 0);                       /* nothing urgent yet */
        CHECK(call(LKL_HOST_SOCKET_SENDMSG, &ou) == 1);
        CHECK(__atomic_load_n(&ready_map.rcv_mask[(unsigned int)acc - 1], __ATOMIC_ACQUIRE) &
              LKL_HOST_SOCKET_READY_UNKNOWN); /* urgent data must go through native POLLPRI */
        CHECK((do_poll(acc, LKL_HOST_SOCKET_READABLE | 0x2) & 0x2) != 0);               /* POLLPRI */
        CHECK((do_poll(acc, LKL_HOST_SOCKET_READABLE) & 0x2) == 0);                     /* not asked for: not answered */
        CHECK(do_recv(acc, &b1, 1, LX_MSG_OOB | LX_MSG_PEEK, NULL, NULL, NULL) == 1);
        CHECK((do_poll(acc, LKL_HOST_SOCKET_READABLE | 0x2) & 0x2) != 0);               /* a peek leaves it pending */
        CHECK(do_recv(acc, &b1, 1, LX_MSG_OOB, NULL, NULL, NULL) == 1 && b1 == 'U');
        CHECK((do_poll(acc, LKL_HOST_SOCKET_READABLE | 0x2) & 0x2) == 0);               /* read: gone */
    }
    /* shutdown: peer sees EOF (0) and the socket reports readable/hangup */
    {
        struct lkl_host_socket_request s = { .handle = cli, .how = 1 };

        CHECK(call(LKL_HOST_SOCKET_SHUTDOWN, &s) == 0);
        CHECK(do_recv(acc, buf, sizeof(buf), 0, NULL, NULL, NULL) == 0);
        CHECK(do_poll(acc, LKL_HOST_SOCKET_READABLE) & LKL_HOST_SOCKET_READABLE);
        s.handle = srv;
        CHECK(call(LKL_HOST_SOCKET_SHUTDOWN, &s) == -LX_ENOTCONN);
    }
    /* peer close: EPIPE on send, hangup poll */
    CHECK(do_close(cli) == 0);
    CHECK(do_send(acc, "x", 1, NULL) == -LX_EPIPE);
    CHECK(do_poll(acc, LKL_HOST_SOCKET_READABLE) == (LKL_HOST_SOCKET_READABLE | 0x2000));     /* EOF: readable + EPOLLRDHUP; no HANGUP while our write side is open */
    CHECK(do_close(acc) == 0);
    CHECK(do_close(acc) == -LX_EBADF);                                  /* stale handle (generation check) */
    CHECK(do_send(0x7fffffffffull, "x", 1, NULL) == -LX_EBADF);

    /* connect refused / bind in use / sockopts */
    {
        unsigned long a = mksock(LX_AF_INET, LX_SOCK_STREAM), b = mksock(LX_AF_INET, LX_SOCK_STREAM);
        int one = 1, v = 0;
        struct lkl_host_socket_request o = { .handle = a, .level = LX_SOL_SOCKET, .option_name = 2, .option = &one, .option_length = 4 };

        gaddr4(ga, 9, 127, 0, 0, 1);
        CHECK(do_connect(a, ga) == -LX_ECONNREFUSED);
        CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &o) == 0);
        o.option_name = 99;
        CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &o) == -LX_ENOPROTOOPT);
        o.level = LX_SOL_SOCKET; o.option_name = 13;                    /* SO_LINGER: struct linger {l_onoff, l_linger} */
        CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &o) == -LX_EINVAL);      /* a 4-byte value is short (Linux: EINVAL) */
        {
            int lg[2] = { 1, 5 };                                       /* a lingering close of N s would sleep in the host's close: accepted, not forwarded */
            long calls = __atomic_load_n(&g_sopt_calls, __ATOMIC_RELAXED);

            o.option = lg; o.option_length = 8;
            CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &o) == 0);
            CHECK(__atomic_load_n(&g_sopt_calls, __ATOMIC_RELAXED) == calls);
            lg[0] = 0; lg[1] = 0;                                       /* linger off: accepted, not forwarded */
            CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &o) == 0);
            CHECK(__atomic_load_n(&g_sopt_calls, __ATOMIC_RELAXED) == calls);
            lg[0] = 1; lg[1] = 0;                                       /* {1,0}: abortive close (RST), forwarded to the host as SOL_SOCKET SO_LINGER */
            CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &o) == 0);
            CHECK(__atomic_load_n(&g_sopt_calls, __ATOMIC_RELAXED) == calls + 1 && g_fwd_level == 0xffff && g_fwd_name == 0x80 && g_fwd_val == 1);
            o.option = &one; o.option_length = 4;
        }
        o.option = &v; o.option_name = 3; o.option_length = 4;          /* SO_TYPE */
        CHECK(call(LKL_HOST_SOCKET_GETSOCKOPT, &o) == 0 && v == 1);
        o.option_name = 38;                                             /* SO_PROTOCOL: synthetic */
        CHECK(call(LKL_HOST_SOCKET_GETSOCKOPT, &o) == 0 && v == 0);
        o.option_name = 39;                                             /* SO_DOMAIN: synthetic */
        CHECK(call(LKL_HOST_SOCKET_GETSOCKOPT, &o) == 0 && v == LX_AF_INET);
        o.level = LX_IPPROTO_TCP; o.option_name = 1;                    /* TCP_NODELAY: the host socket always has it; the guest sees its own value (default 0), never forwarded */
        CHECK(call(LKL_HOST_SOCKET_GETSOCKOPT, &o) == 0 && v == 0);
        {
            long calls = __atomic_load_n(&g_sopt_calls, __ATOMIC_RELAXED);
            int on = 1;
            struct lkl_host_socket_request nd = { .handle = a, .level = LX_IPPROTO_TCP, .option_name = 1, .option = &on, .option_length = 4 };

            CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &nd) == 0);
            CHECK(__atomic_load_n(&g_sopt_calls, __ATOMIC_RELAXED) == calls);
            v = 0;
            CHECK(call(LKL_HOST_SOCKET_GETSOCKOPT, &o) == 0 && v == 1);
        }
        {
            unsigned long n1 = mksock(LX_AF_INET, LX_SOCK_STREAM);          /* the host socket is created with TCP_NODELAY on (delayed-ACK stall), the guest still reads 0 */
            int g = -1;
            struct lkl_host_socket_request q = { .handle = n1, .level = LX_IPPROTO_TCP, .option_name = 1, .option = &g, .option_length = 4 };

            CHECK(g_fwd_level == 6 && g_fwd_name == 1 && g_fwd_val == 1);
            CHECK(call(LKL_HOST_SOCKET_GETSOCKOPT, &q) == 0 && g == 0);
            CHECK(do_close(n1) == 0);
        }
        gaddr4(ga, 5555, 0, 0, 0, 0);
        CHECK(do_bind(a, ga, 16) == 0);
        CHECK(do_bind(b, ga, 16) == -LX_EADDRINUSE);
        CHECK(do_close(a) == 0 && do_close(b) == 0);
    }
    CHECK(mksock(1 /* AF_UNIX */, LX_SOCK_STREAM) == 0);
    CHECK(mksock(LX_AF_INET, 3) == 0);
    CHECK(create_proto(LX_AF_INET, LX_SOCK_STREAM, 132 /* IPPROTO_SCTP */) == -LX_EPROTONOSUPPORT);     /* not served on any tier: FreeBSD 11.4 has SCTP, 14.4 does not */
    CHECK(create_proto(LX_AF_INET6, LX_SOCK_STREAM, 132) == -LX_EPROTONOSUPPORT);
    CHECK(do_close(srv) == 0);

    lkl_net_stats(&st);
    CHECK(st.sockets_live == 0 && st.upcalls_armed == 0);
    CHECK(st.created == 5 && st.accepted == 1 && st.closed == st.created + st.accepted);
    {   /* the periodic host-sockets line: cumulative opened (created + accepted) and closed beside live/peak, one ring line under 200 bytes */
        char buf[1024];
        unsigned long long cur = 0;
        unsigned got;

        for (;;)                                                                   /* skip what the ring holds so far */
        { got = lkl_host_log_read(&cur, buf, sizeof(buf) - 1, NULL); if (got == 0) break; }
        lkl_net_socket_line();
        got = lkl_host_log_read(&cur, buf, sizeof(buf) - 1, NULL);
        buf[got] = 0;
        CHECK(strstr(buf, "ps5: stats: host-sockets live=0 peak=") != NULL && strstr(buf, " native_fd_full=") != NULL);
        CHECK(strstr(buf, " opened=6 closed=6\n") != NULL);
        CHECK(got < 200);
    }
    CHECK(st.sent_bytes >= 40011 && st.received_bytes >= 40011 && st.irq_raises > 0 && st.errors > 0);
    {   /* the stall-diagnosis ring line: raise -> lkl-irq -> trigger chain and the per-slot census (all slots are closed here) */
        static char all[65536];
        char buf[4096];
        lkl_u64 cursor = 0;
        lkl_u32 lost = 0, n, total = 0;
        unsigned long long raises = 0, irq_fn = 0, irq_skip = 0, trigger = 0, trigger_err = 0, last_err = 0, live = 9, listening = 9;
        const char *l;

        usleep(100 * 1000);                                              /* lkl-irq runs net_irq_fn asynchronously */
        while (lkl_host_log_read(&cursor, buf, sizeof(buf), &lost) != 0) {}
        lkl_net_dump();
        while ((n = lkl_host_log_read(&cursor, buf, sizeof(buf), &lost)) != 0)
            if (total + n < sizeof(all) - 1) { memcpy(all + total, buf, n); total += n; }
        all[total] = 0;
        l = strstr(all, "{\"event\":\"core_net_dump\"");
        CHECK(l != NULL);
        CHECK(l && sscanf(l, "{\"event\":\"core_net_dump\",\"raises\":%llu,\"irq_fn\":%llu,\"irq_skip\":%llu,\"trigger\":%llu,\"trigger_err\":%llu,"
                          "\"last_trigger_err\":%llu,\"slots_live\":%llu,\"listening\":%llu", &raises, &irq_fn, &irq_skip, &trigger, &trigger_err,
                          &last_err, &live, &listening) == 8);
        CHECK(raises > 0 && irq_fn > 0 && irq_fn <= raises && trigger + irq_skip == irq_fn && trigger_err == 0);
        CHECK(live == 0 && listening == 0);
        CHECK(l && strstr(l, ",\"ready_words\":0}\n") != NULL);
    }
    CHECK(fds_live == fds_before);                                       /* every descriptor was closed */
}

static void test_cached_completion_sem(void)
{
    unsigned long socket = mksock(LX_AF_INET, LX_SOCK_STREAM);
    unsigned before = __atomic_load_n(&sem_alloc_calls, __ATOMIC_RELAXED);

    CHECK(socket != 0);
    for (int i = 0; i < 16; i++)
        CHECK(do_poll(socket, LKL_HOST_SOCKET_READABLE) >= 0);
    CHECK(__atomic_load_n(&sem_alloc_calls, __ATOMIC_RELAXED) == before);
    CHECK(do_close(socket) == 0);
}
static int admission_paused, admission_resume;

static void hold_admitted_caller(void)
{
    __atomic_store_n(&admission_paused, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&admission_resume, __ATOMIC_ACQUIRE))
        usleep(500);
}

struct admission_call {
    unsigned long socket;
    int result;
};

static void *admission_caller(void *arg)
{
    struct admission_call *c = arg;

    c->result = do_poll(c->socket, LKL_HOST_SOCKET_READABLE);
    return NULL;
}

static void test_admission_fini_race(void)
{
    pthread_t thread;
    struct admission_call c;

    CHECK(lkl_net_init(NULL) == 0);
    c.socket = mksock(LX_AF_INET, LX_SOCK_STREAM);
    c.result = -1;
    CHECK(c.socket != 0);
    __atomic_store_n(&admission_paused, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&admission_resume, 0, __ATOMIC_RELEASE);
    net_test_admission_hook = hold_admitted_caller;
    CHECK(pthread_create(&thread, NULL, admission_caller, &c) == 0);
    for (int i = 0; i < 3000 &&
         !__atomic_load_n(&admission_paused, __ATOMIC_ACQUIRE); i++)
        usleep(1000);
    CHECK(__atomic_load_n(&admission_paused, __ATOMIC_ACQUIRE));
    CHECK(lkl_net_fini() == LKL_EBUSY);
    __atomic_store_n(&admission_resume, 1, __ATOMIC_RELEASE);
    pthread_join(thread, NULL);
    CHECK(c.result >= 0);
    CHECK(lkl_net_fini() == 0);
    net_test_admission_hook = NULL;
    CHECK(fds_live == 0 && fsocks_live == 0 && upcalls_set == 0);
}
static unsigned char dead_send_addr[16];
struct dead_call {
    unsigned long socket;
    int send, recv, connect, result;
    int entry_result;
    int pause_forget, unwound, release_forget;
};

static void dead_call_body(void *arg)
{
    struct dead_call *c = arg;

    if (c->send)
        c->result = do_send(c->socket, "dead", 4, dead_send_addr);
    else if (c->connect)
        c->result = do_connect(c->socket, dead_send_addr);
    else if (c->recv) {
        char byte;
        c->result = do_recv(c->socket, &byte, 1, 0, NULL, NULL, NULL);
    } else
        c->result = do_poll(c->socket, LKL_HOST_SOCKET_READABLE);
}

static void *dead_caller(void *arg)
{
    struct dead_call *c = arg;
    struct lkl_host_entry frame;

    c->entry_result = lkl_host_entry_run(&frame, dead_call_body, c);
    if (c->pause_forget) {
        __atomic_store_n(&c->unwound, 1, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&c->release_forget, __ATOMIC_ACQUIRE))
            usleep(500);
    }
    lkl_host_thread_forget();
    return NULL;
}

static void test_dead_queued_and_running(void)
{
    pthread_t send_thread, queued_thread;
    struct dead_call running = { .pause_forget = 1 }, queued = { .pause_forget = 1 };
    unsigned long independent;
    long long t0;

    unsigned char worker_peer[16];
    CHECK(lkl_net_init(NULL) == 0);
    running.socket = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    independent = mksock(LX_AF_INET, LX_SOCK_STREAM);
    queued.socket = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    running.send = queued.send = 1;
    CHECK(running.socket != 0 && independent != 0);
    gaddr4(dead_send_addr, 10003, 127, 0, 0, 1);
    /* Keep this specific DEAD fixture on the existing fd-based worker path:
     * a connected UDP send to a different destination reconnects around the
     * call.  Its blocked worker must remain abandonable by both callers. */
    gaddr4(worker_peer, 10004, 127, 0, 0, 1);
    CHECK(do_connect(running.socket, worker_peer) == 0);
    CHECK(do_connect(queued.socket, worker_peer) == 0);
    __atomic_store_n(&g_user_send_entered, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_user_send_block, 1, __ATOMIC_RELEASE);
    CHECK(pthread_create(&send_thread, NULL, dead_caller, &running) == 0);
    for (int i = 0; i < 3000 &&
         !__atomic_load_n(&g_user_send_entered, __ATOMIC_ACQUIRE); i++)
        usleep(1000);
    CHECK(__atomic_load_n(&g_user_send_entered, __ATOMIC_ACQUIRE));
    t0 = now_ns();
    CHECK(do_poll(independent, LKL_HOST_SOCKET_READABLE) >= 0);
    CHECK(now_ns() - t0 < 500000000ll);         /* a stalled bulk socket cannot hold an unrelated strand */
    CHECK(do_close(independent) == 0);
    CHECK(pthread_create(&queued_thread, NULL, dead_caller, &queued) == 0);
    for (int i = 0; i < 3000 && net_test_inflight() < 2; i++)
        usleep(1000);
    CHECK(net_test_inflight() == 2);
    lkl_host_dead_nounwind(LKL_HOST_DEAD_HALT);
    /* Neither thread may release its host TLS record yet. A bare sem_down
     * unwinds without a destructor and used to strand both admissions. */
    for (int i = 0; i < 3000 && (!__atomic_load_n(&running.unwound, __ATOMIC_ACQUIRE) ||
                                 !__atomic_load_n(&queued.unwound, __ATOMIC_ACQUIRE)); i++)
        usleep(1000);
    CHECK(__atomic_load_n(&running.unwound, __ATOMIC_ACQUIRE) &&
          __atomic_load_n(&queued.unwound, __ATOMIC_ACQUIRE));
    CHECK(running.entry_result == LKL_HOST_ENTRY_DEAD &&
          queued.entry_result == LKL_HOST_ENTRY_DEAD);
    CHECK(net_test_inflight() == 0);  /* DEAD callback ran before TLS teardown */
    CHECK(lkl_net_fini() == LKL_EBUSY); /* native worker still blocked */
    __atomic_store_n(&g_user_send_block, 0, __ATOMIC_RELEASE);
    CHECK(lkl_net_fini() == 0);        /* the worker drains while callers are paused */
    CHECK(fds_live == 0 && fsocks_live == 0 && upcalls_set == 0);
    __atomic_store_n(&running.release_forget, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&queued.release_forget, 1, __ATOMIC_RELEASE);
    pthread_join(send_thread, NULL);
    pthread_join(queued_thread, NULL);
    lkl_host_dead_clear();
}
/* The direct caller owns busy until its nonblocking native operation returns.
 * Force an artificial native hold and trigger DEAD in the overlap: once the
 * hold is released, TLS unwinding or normal completion must free the slot,
 * drain admission and allow FINI.  The worker-abandonment test above still
 * proves callers unwind BEFORE a blocked worker is released. */
static void test_dead_direct_inflight(void)
{
    pthread_t thread;
    struct dead_call running = { .send = 1, .pause_forget = 1 };

    CHECK(lkl_net_init(NULL) == 0);
    running.socket = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    CHECK(running.socket != 0);
    gaddr4(dead_send_addr, 10003, 127, 0, 0, 1);
    __atomic_store_n(&g_user_send_entered, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_user_send_block, 1, __ATOMIC_RELEASE);
    CHECK(pthread_create(&thread, NULL, dead_caller, &running) == 0);
    for (int i = 0; i < 3000 &&
         !__atomic_load_n(&g_user_send_entered, __ATOMIC_ACQUIRE); i++)
        usleep(1000);
    CHECK(__atomic_load_n(&g_user_send_entered, __ATOMIC_ACQUIRE));
    CHECK(net_test_inflight() == 1);
    lkl_host_dead_nounwind(LKL_HOST_DEAD_HALT);
    /* Every worker must have reached DEAD cleanup while the direct native
     * call remains held; only then does retained fd/upcall state prove that
     * even the last exiting worker could not close the socket too early. */
    for (int i = 0; i < 3000 && !net_test_dead_all_workers_seen(); i++)
        usleep(1000);
    CHECK(net_test_dead_all_workers_seen());
    CHECK(net_test_inflight() == 1);
    CHECK(fds_live == 1 && fsocks_live == 1 && upcalls_set != 0);
    CHECK(lkl_net_fini() == LKL_EBUSY);
    __atomic_store_n(&g_user_send_block, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < 3000 && !__atomic_load_n(&running.unwound, __ATOMIC_ACQUIRE); i++)
        usleep(1000);
    CHECK(__atomic_load_n(&running.unwound, __ATOMIC_ACQUIRE));
    CHECK(running.entry_result == LKL_HOST_ENTRY_DEAD && net_test_inflight() == 0);
    CHECK(lkl_net_fini() == 0);
    CHECK(fds_live == 0 && fsocks_live == 0 && upcalls_set == 0);
    __atomic_store_n(&running.release_forget, 1, __ATOMIC_RELEASE);
    pthread_join(thread, NULL);
    lkl_host_dead_clear();
}
/* Bare K1 must stop only the network before Linux HALT: a native recv may
 * still hold a guest buffer, while a second same-socket call sits in queue.
 * Cancel the latter without reading its guest pages; bound a blocked native
 * caller instead of freeing RAM while it still runs. */
static void test_k1_native_recv_halt(void)
{
    pthread_t native, queued_thread;
    struct dead_call running = { .recv = 1 }, queued = { .connect = 1 };
    long long started;

    struct dead_call busy[3];
    pthread_t busy_threads[3];
    unsigned char peer[16];

    CHECK(lkl_net_init(NULL) == 0);
    running.socket = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    queued.socket = mksock(LX_AF_INET, LX_SOCK_STREAM);
    CHECK(running.socket != 0);
    gaddr4(dead_send_addr, 10003, 127, 0, 0, 1);
    gaddr4(peer, 10004, 127, 0, 0, 1);
    for (int i = 0; i < 3; i++) {
        busy[i] = (struct dead_call){ .send = 1, .socket = mksock(LX_AF_INET, LX_SOCK_DGRAM) };
        CHECK(do_connect(busy[i].socket, peer) == 0);
    }
    __atomic_store_n(&g_user_send_block, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 3; i++)
        CHECK(pthread_create(&busy_threads[i], NULL, dead_caller, &busy[i]) == 0);
    for (int i = 0; i < 3000 && (net_test_inflight() < 3 || net_test_queued_calls() != 0); i++)
        usleep(1000);
    __atomic_store_n(&g_user_recv_entered, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_user_recv_block, 1, __ATOMIC_RELEASE);
    CHECK(pthread_create(&native, NULL, dead_caller, &running) == 0);
    for (int i = 0; i < 3000 &&
         !__atomic_load_n(&g_user_recv_entered, __ATOMIC_ACQUIRE); i++)
        usleep(1000);
    CHECK(__atomic_load_n(&g_user_recv_entered, __ATOMIC_ACQUIRE));
    CHECK(pthread_create(&queued_thread, NULL, dead_caller, &queued) == 0);
    for (int i = 0; i < 3000 && net_test_queued_calls() == 0; i++)
        usleep(1000);
    CHECK(net_test_queued_calls() == 1);
    started = now_ns();
    CHECK(lkl_net_halt_prepare() == LKL_EBUSY);
    CHECK(now_ns() - started < 500000000ll);
    pthread_join(queued_thread, NULL);
    CHECK(queued.entry_result == LKL_HOST_ENTRY_NORMAL &&
          queued.result == -LX_EAFNOSUPPORT);
    CHECK(do_poll(running.socket, LKL_HOST_SOCKET_READABLE) == -LX_EAFNOSUPPORT);
    CHECK(net_test_inflight() == 4 && fds_live == 5 && upcalls_set != 0);
    __atomic_store_n(&g_user_recv_block, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_user_send_block, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < 3; i++)
        pthread_join(busy_threads[i], NULL);
    pthread_join(native, NULL);
    CHECK(running.entry_result == LKL_HOST_ENTRY_NORMAL);
    CHECK(lkl_net_halt_prepare() == 0);
    CHECK(fds_live == 0 && fsocks_live == 0 && upcalls_set == 0);
}

/* No route on the host (an IPv6 destination with no IPv6 default route): connect() must fail IMMEDIATELY with the Linux errno, never sit in a pending connect
 * (the guest's applications fall back to IPv4 only after the AAAA attempt fails).  TCP and UDP, blocking handle, and the socket stays usable for IPv4. */
static int do_connect6(unsigned long h, unsigned char *a)
{
    struct lkl_host_socket_request r = { .handle = h, .address = a, .address_length = 28 };

    return call(LKL_HOST_SOCKET_CONNECT, &r);
}
static void test_unreachable_fails_fast(void)
{
    unsigned long s6 = mksock(LX_AF_INET6, LX_SOCK_STREAM), d6 = mksock(LX_AF_INET6, LX_SOCK_DGRAM);
    unsigned char a6[28];
    long long t0;
    int i, r[3];
    static const int host_errs[3] = { 51 /* ENETUNREACH */, 65 /* EHOSTUNREACH */, 49 /* EADDRNOTAVAIL */ };
    static const int linux_errs[3] = { LX_ENETUNREACH, LX_EHOSTUNREACH, LX_EADDRNOTAVAIL };

    memset(a6, 0, sizeof(a6));
    a6[0] = LX_AF_INET6; a6[2] = 0x01; a6[3] = 0xbb;               /* [2607:f8b0:4004:c07::65]:443 */
    a6[8] = 0x26; a6[9] = 0x07; a6[10] = 0xf8; a6[11] = 0xb0; a6[12] = 0x40; a6[13] = 0x04; a6[14] = 0x0c; a6[15] = 0x07; a6[23] = 0x65;
    CHECK(s6 != 0 && d6 != 0);
    for (i = 0; i < 3; i++) {
        g_connect_err = host_errs[i];
        t0 = now_ns();
        r[0] = do_connect6(s6, a6);
        CHECK(r[0] == -linux_errs[i]);                            /* the same call, answered synchronously with the Linux errno ... */
        CHECK(now_ns() - t0 < 200 * 1000000ll);                   /* ... not after a timeout */
        r[1] = do_connect6(d6, a6);
        CHECK(r[1] == -linux_errs[i]);                            /* UDP connect() too (a route lookup on the host) */
    }
    g_connect_err = 0;
    (void)r[2];
    (void)lkl_net_host_socket(NULL, LKL_HOST_SOCKET_CLOSE, &(struct lkl_host_socket_request){ .handle = s6 });
    (void)lkl_net_host_socket(NULL, LKL_HOST_SOCKET_CLOSE, &(struct lkl_host_socket_request){ .handle = d6 });
}

/* A guest AF_INET6 socket is dual-stack by default (Linux net.ipv6.bindv6only = 0): a connect to ::ffff:a.b.c.d is an IPv4 connect.  FreeBSD's default is
 * IPV6_V6ONLY = 1 and answers EINVAL, so the bridge sets the native option to 0 when it creates the socket; a guest that sets IPV6_V6ONLY itself gets it
 * (and Linux's ENETUNREACH for a v4-mapped destination). */
static void test_v4mapped_dual_stack(void)
{
    unsigned long srv = mksock(LX_AF_INET, LX_SOCK_STREAM), c6 = mksock(LX_AF_INET6, LX_SOCK_STREAM), d6 = mksock(LX_AF_INET6, LX_SOCK_DGRAM), v6o = mksock(LX_AF_INET6, LX_SOCK_STREAM);
    unsigned char ga[16], a6[28];
    struct lkl_host_socket_request r;
    int one = 1, res;

    CHECK(srv && c6 && d6 && v6o);
    gaddr4(ga, 8089, 127, 0, 0, 1);
    CHECK(do_bind(srv, ga, 16) == 0);
    r = (struct lkl_host_socket_request){ .handle = srv, .backlog = 8 };
    CHECK(call(LKL_HOST_SOCKET_LISTEN, &r) == 0);
    memset(a6, 0, sizeof(a6));
    a6[0] = LX_AF_INET6; a6[2] = 8089 >> 8; a6[3] = 8089 & 255;
    a6[18] = 0xff; a6[19] = 0xff; a6[20] = 127; a6[23] = 1;        /* ::ffff:127.0.0.1 */
    res = do_connect6(c6, a6);
    CHECK(res == 0 || res == -LX_EINPROGRESS);                    /* connects (was EINVAL: FreeBSD's V6ONLY default) */
    res = do_connect6(d6, a6);
    CHECK(res == 0);                                              /* UDP too */
    r = (struct lkl_host_socket_request){ .handle = v6o, .level = 41 /* IPPROTO_IPV6 */, .option_name = 26 /* IPV6_V6ONLY */, .option = &one, .option_length = 4 };
    CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &r) == 0);             /* the guest asks for V6ONLY itself: honoured ... */
    CHECK(do_connect6(v6o, a6) == -LX_ENETUNREACH);               /* ... and a v4-mapped destination is then ENETUNREACH, as on Linux */
    r = (struct lkl_host_socket_request){ .handle = c6 };
    (void)lkl_net_host_socket(NULL, LKL_HOST_SOCKET_CLOSE, &r);
    r = (struct lkl_host_socket_request){ .handle = d6 };
    (void)lkl_net_host_socket(NULL, LKL_HOST_SOCKET_CLOSE, &r);
    r = (struct lkl_host_socket_request){ .handle = v6o };
    (void)lkl_net_host_socket(NULL, LKL_HOST_SOCKET_CLOSE, &r);
    r = (struct lkl_host_socket_request){ .handle = srv };
    (void)lkl_net_host_socket(NULL, LKL_HOST_SOCKET_CLOSE, &r);
}

static void test_dgram(void)
{
    unsigned long a, b;
    unsigned char ga[16], gb[16], buf[256], from[28];
    unsigned flen = 28;
    int rf, n;
    unsigned char big[100];

    a = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    b = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    CHECK(a && b);
    gaddr4(ga, 5353, 0, 0, 0, 0);
    gaddr4(gb, 0, 0, 0, 0, 0);
    CHECK(do_bind(a, ga, 16) == 0);
    CHECK(do_bind(b, gb, 16) == 0);                                     /* port 0: the native ephemeral port is reported to the guest */
    {
        unsigned char nm[28]; struct lkl_host_socket_request q = { .handle = b, .address = nm, .address_length = 28 };

        CHECK(call(LKL_HOST_SOCKET_GETSOCKNAME, &q) == 0 && (nm[2] << 8 | nm[3]) >= 40000);
        gb[2] = nm[2]; gb[3] = nm[3];
    }
    gaddr4(ga, 5353, 127, 0, 0, 1);
    CHECK(do_send(b, "ping", 4, ga) == 4);                               /* guest dest rewritten to a's native endpoint */
    CHECK(do_poll(a, LKL_HOST_SOCKET_READABLE) == LKL_HOST_SOCKET_READABLE);
    CHECK(do_recv(a, buf, sizeof(buf), 0, from, &flen, &rf) == 4 && memcmp(buf, "ping", 4) == 0);
    CHECK(flen == 16 && from[0] == LX_AF_INET && from[2] == gb[2] && from[3] == gb[3]);   /* source rewritten to b's guest port */
    CHECK(do_recv(a, buf, sizeof(buf), 0, from, &flen, &rf) == -LX_EAGAIN);
    /* a zero-length datagram is a datagram: delivered, readable, received as 0 bytes (not EAGAIN), then gone */
    CHECK(do_send(b, "", 0, ga) == 0);
    CHECK(do_poll(a, LKL_HOST_SOCKET_READABLE) == LKL_HOST_SOCKET_READABLE);
    flen = 28;
    CHECK(do_recv(a, buf, sizeof(buf), 0, from, &flen, &rf) == 0 && flen == 16);
    CHECK(do_recv(a, buf, sizeof(buf), 0, from, &flen, &rf) == -LX_EAGAIN);

    /* a CONNECTED datagram socket sends to an explicit destination (Linux; FreeBSD says EISCONN): the peer as connected, another one by reconnecting and restoring the peer */
    {
        unsigned long c1 = mksock(LX_AF_INET, LX_SOCK_DGRAM), r1 = mksock(LX_AF_INET, LX_SOCK_DGRAM), r2 = mksock(LX_AF_INET, LX_SOCK_DGRAM);
        unsigned char g1[16], g2[16];

        gaddr4(g1, 6001, 127, 0, 0, 1);
        gaddr4(g2, 6002, 127, 0, 0, 1);
        CHECK(do_bind(r1, g1, 16) == 0 && do_bind(r2, g2, 16) == 0);
        CHECK(do_connect(c1, g1) == 0);
        flen = 28;
        CHECK(do_send(c1, "peer", 4, g1) == 4);
        CHECK(do_recv(r1, buf, sizeof(buf), 0, from, &flen, &rf) == 4 && memcmp(buf, "peer", 4) == 0);
        CHECK(do_send(c1, "othr", 4, g2) == 4);
        CHECK(do_recv(r2, buf, sizeof(buf), 0, from, &flen, &rf) == 4 && memcmp(buf, "othr", 4) == 0);
        CHECK(do_recv(r1, buf, sizeof(buf), 0, from, &flen, &rf) == -LX_EAGAIN);
        CHECK(do_send(c1, "back", 4, NULL) == 4);                       /* still connected to r1 */
        CHECK(do_recv(r1, buf, sizeof(buf), 0, from, &flen, &rf) == 4 && memcmp(buf, "back", 4) == 0);
        CHECK(do_recv(r2, buf, sizeof(buf), 0, from, &flen, &rf) == -LX_EAGAIN);
        {
            unsigned char un[16] = { 0 };                                /* connect(AF_UNSPEC): disconnect, returns 0 (the host's EAFNOSUPPORT is dropped), later sends carry a destination again */

            CHECK(do_connect(c1, un) == 0);
            CHECK(do_send(c1, "free", 4, g2) == 4);
            CHECK(do_recv(r2, buf, sizeof(buf), 0, from, &flen, &rf) == 4 && memcmp(buf, "free", 4) == 0);
        }
        CHECK(do_close(c1) == 0 && do_close(r1) == 0 && do_close(r2) == 0);
    }

    memset(big, 0x5a, sizeof(big));
    CHECK(do_send(b, big, 100, ga) == 100);
    flen = 28;
    n = do_recv(a, buf, 10, LX_MSG_TRUNC, from, &flen, &rf);
    CHECK(n == 100 && (rf & LX_MSG_TRUNC) && buf[0] == 0x5a && buf[9] == 0x5a);        /* full length reported, flag set */
    CHECK(do_send(b, big, 100, ga) == 100);
    n = do_recv(a, buf, 10, 0, from, &flen, &rf);
    CHECK(n == 10 && (rf & LX_MSG_TRUNC));                              /* plain truncation flag */
    CHECK(do_close(a) == 0 && do_close(b) == 0);

    /* IP_PKTINFO: the address a datagram arrived on (systemd-resolved's 127.0.0.53 stub depends on it) */
    {
        unsigned long s1 = mksock(LX_AF_INET, LX_SOCK_DGRAM), s2 = mksock(LX_AF_INET, LX_SOCK_DGRAM), s3 = mksock(LX_AF_INET, LX_SOCK_DGRAM);
        unsigned long s54 = mksock(LX_AF_INET, LX_SOCK_DGRAM);
        unsigned char g1[16], g2[16], g54[16], dst[16], loc[64];
        unsigned llen;

        gaddr4(g1, 53, 127, 0, 0, 53);                           /* specific guest address: reported exactly */
        gaddr4(g2, 5454, 0, 0, 0, 0);                            /* wildcard */
        CHECK(s1 && s2 && s3 && do_bind(s1, g1, 16) == 0 && do_bind(s2, g2, 16) == 0);
        gaddr4(g54, 53, 127, 0, 0, 54);
        CHECK(s54 && do_bind(s54, g54, sizeof(g54)) == 0);
        gaddr4(dst, 53, 127, 0, 0, 53);
        CHECK(do_send(s3, "q", 1, dst) == 1);
        llen = sizeof(loc); memset(loc, 0xaa, sizeof(loc));
        CHECK(do_recv_local(s1, buf, sizeof(buf), loc, &llen) == 1);
        CHECK(llen == 16 && loc[0] == LX_AF_INET && loc[2] == 0 && loc[3] == 53 && loc[4] == 127 && loc[5] == 0 && loc[6] == 0 && loc[7] == 53);
        CHECK(do_send(s3, "p", 1, g54) == 1);
        llen = sizeof(loc);
        CHECK(do_recv_local(s54, buf, sizeof(buf), loc, &llen) == 1 && buf[0] == 'p');
        CHECK(llen == sizeof(g54) && memcmp(loc, g54, sizeof(g54)) == 0);
        CHECK(do_close(s54) == 0);
        gaddr4(dst, 5454, 127, 0, 0, 1);
        CHECK(do_send(s3, "w", 1, dst) == 1);
        llen = sizeof(loc); memset(loc, 0xaa, sizeof(loc));
        CHECK(do_recv_local(s2, buf, sizeof(buf), loc, &llen) == 1);   /* wildcard socket, loopback sender: loopback, its port */
        CHECK(llen == 16 && loc[0] == LX_AF_INET && loc[2] == (5454 >> 8) && loc[3] == (5454 & 255) && loc[4] == 127 && loc[7] == 1);
        {   /* a non-loopback sender to the wildcard socket and BOOT gave no guest address: nothing to report (never a literal) */
            unsigned long s4 = mksock(LX_AF_INET, LX_SOCK_DGRAM);
            unsigned char g4[16];

            gaddr4(g4, 777, 192, 168, 7, 9);
            g_force_src[0] = 93; g_force_src[1] = 184; g_force_src[2] = 216; g_force_src[3] = 34;
            CHECK(s4 && do_bind(s4, g4, 16) == 0 && do_send(s4, "x", 1, dst) == 1);
            g_force_src[0] = 0;
            llen = sizeof(loc); memset(loc, 0xaa, sizeof(loc));
            CHECK(do_recv_local(s2, buf, sizeof(buf), loc, &llen) == 1 && llen == 0);
            CHECK(do_close(s4) == 0);
        }
        CHECK(do_send(s3, "n", 1, dst) == 1);
        llen = 8;                                                 /* a too-small buffer: nothing reported, no overrun */
        memset(loc, 0xaa, sizeof(loc));
        CHECK(do_recv_local(s2, buf, sizeof(buf), loc, &llen) == 1 && llen == 0 && loc[8] == 0xaa);
        CHECK(do_close(s1) == 0 && do_close(s2) == 0 && do_close(s3) == 0);
    }

    /* IP_PKTINFO from the FreeBSD socket's real destination (IP_RECVDSTADDR in the soreceive control data), mapped with the
     * old rules: guest-bound specific address wins, native loopback is guest loopback, any other host address as is,
     * unspecified/none -> BOOT's address (none configured in this init: nothing, never a literal); every mbuf is freed */
    {
        unsigned long w = mksock(LX_AF_INET, LX_SOCK_DGRAM), p = mksock(LX_AF_INET, LX_SOCK_DGRAM), sp = mksock(LX_AF_INET, LX_SOCK_DGRAM);
        unsigned char gw[16], gp[16], gs[16], dstw[16], dsts[16], loc[64], b2[16];
        unsigned llen;
        int freed0 = g_mbufs_freed;

        gaddr4(gw, 7100, 0, 0, 0, 0); gaddr4(gp, 778, 192, 168, 7, 9); gaddr4(gs, 7101, 10, 77, 0, 3);
        gaddr4(dstw, 7100, 127, 0, 0, 1); gaddr4(dsts, 7101, 127, 0, 0, 1);
        CHECK(w && p && sp && do_bind(w, gw, 16) == 0 && do_bind(p, gp, 16) == 0 && do_bind(sp, gs, 16) == 0);
        g_ctl_on = 1;
        g_ctl_dst[0] = 203; g_ctl_dst[1] = 0; g_ctl_dst[2] = 113; g_ctl_dst[3] = 7;                   /* a real host address */
        CHECK(do_send(p, "a", 1, dstw) == 1);
        llen = sizeof(loc); memset(loc, 0xaa, sizeof(loc));
        CHECK(do_recv_local(w, b2, sizeof(b2), loc, &llen) == 1 && llen == 16 && loc[0] == LX_AF_INET && loc[2] == (7100 >> 8) &&
              loc[3] == (7100 & 255) && loc[4] == 203 && loc[5] == 0 && loc[6] == 113 && loc[7] == 7);
        g_ctl_dst[0] = 127; g_ctl_dst[1] = 0; g_ctl_dst[2] = 0; g_ctl_dst[3] = 53;                   /* a native loopback alias */
        CHECK(do_send(p, "b", 1, dstw) == 1);
        llen = sizeof(loc); memset(loc, 0xaa, sizeof(loc));
        CHECK(do_recv_local(w, b2, sizeof(b2), loc, &llen) == 1 && llen == 16 && loc[4] == 127 && loc[5] == 0 && loc[6] == 0 && loc[7] == 1);
        g_ctl_dst[0] = g_ctl_dst[1] = g_ctl_dst[2] = g_ctl_dst[3] = 0;                               /* unspecified: no host address */
        g_force_src[0] = 5; g_force_src[1] = 6; g_force_src[2] = 7; g_force_src[3] = 8;
        CHECK(do_send(p, "c", 1, dstw) == 1);
        g_force_src[0] = 0;
        llen = sizeof(loc); memset(loc, 0xaa, sizeof(loc));
        CHECK(do_recv_local(w, b2, sizeof(b2), loc, &llen) == 1 && llen == 0);                       /* BOOT gave no address: nothing */
        g_ctl_dst[0] = 198; g_ctl_dst[1] = 51; g_ctl_dst[2] = 100; g_ctl_dst[3] = 9;
        CHECK(do_send(p, "d", 1, dsts) == 1);                                                         /* socket bound to a specific guest address */
        llen = sizeof(loc); memset(loc, 0xaa, sizeof(loc));
        CHECK(do_recv_local(sp, b2, sizeof(b2), loc, &llen) == 1 && llen == 16 && loc[2] == (7101 >> 8) && loc[3] == (7101 & 255) &&
              loc[4] == 10 && loc[5] == 77 && loc[6] == 0 && loc[7] == 3);                            /* the guest-bound address, not the host's */
        g_ctl_ttl = 61;                                                                              /* IP_RECVTTL in a second mbuf */
        g_ctl_dst[0] = 203; g_ctl_dst[1] = 0; g_ctl_dst[2] = 113; g_ctl_dst[3] = 8;
        CHECK(do_send(p, "e", 1, dstw) == 1);
        llen = sizeof(loc); memset(loc, 0xaa, sizeof(loc));
        CHECK(do_recv_local(w, b2, sizeof(b2), loc, &llen) == 1 && llen == 16 && loc[7] == 8 && g_last_hoplimit == 61);
        g_ctl_ttl = -1;
        g_ctl_on = 0;
        CHECK(g_mbufs_live == 0 && g_mbufs_freed - freed0 == 6);                                     /* 4 messages x1 mbuf + the TTL one x2 */
        {   /* no control data: the sender-based fallback (an unbound sender is a loopback one) */
            unsigned long q = mksock(LX_AF_INET, LX_SOCK_DGRAM);

            CHECK(q != 0 && do_send(q, "f", 1, dstw) == 1);
            llen = sizeof(loc); memset(loc, 0xaa, sizeof(loc));
            CHECK(do_recv_local(w, b2, sizeof(b2), loc, &llen) == 1 && llen == 16 && loc[4] == 127 && loc[7] == 1 && g_last_hoplimit == -1);
            CHECK(do_close(q) == 0);
        }
        CHECK(do_close(w) == 0 && do_close(p) == 0 && do_close(sp) == 0);
    }
}

struct echo_ctx { unsigned long srv; int id, ok; };
static void *echo_client(void *p)
{
    struct echo_ctx *c = p;
    unsigned long cli = mksock(LX_AF_INET, LX_SOCK_STREAM);
    unsigned char ga[16], buf[64];
    char msg[32];
    int i, e;

    gaddr4(ga, 8080, 127, 0, 0, 1);
    e = do_connect(cli, ga);
    if (cli == 0 || (e != -LX_EINPROGRESS && e != 0))
        return NULL;
    for (i = 0; i < 100; i++) {
        int n, tries = 0;

        snprintf(msg, sizeof(msg), "c%d-%d", c->id, i);
        if (do_send(cli, msg, strlen(msg), NULL) != (int)strlen(msg))
            return NULL;
        while ((n = do_recv(cli, buf, sizeof(buf), 0, NULL, NULL, NULL)) == -LX_EAGAIN && tries++ < 5000)
            usleep(200);
        if (n != (int)strlen(msg) || memcmp(buf, msg, (size_t)n) != 0)
            return NULL;
    }
    c->ok = 1;
    (void)do_close(cli);
    return NULL;
}
static void *echo_server(void *p)
{
    struct echo_ctx *c = p;
    unsigned long conns[8];
    int nconn = 0, e, done = 0, idle = 0;
    unsigned char buf[64];

    while (done < 4 && idle < 20000) {
        int i, progress = 0;
        unsigned long a = do_accept(c->srv, &e);

        if (a)
            conns[nconn++] = a, progress = 1;
        for (i = 0; i < nconn; i++) {
            int n;

            if (!conns[i])
                continue;
            n = do_recv(conns[i], buf, sizeof(buf), 0, NULL, NULL, NULL);
            if (n > 0) {
                (void)do_send(conns[i], buf, (unsigned long)n, NULL);
                progress = 1;
            } else if (n == 0) {
                (void)do_close(conns[i]);
                conns[i] = 0;
                done++;
                progress = 1;
            }
        }
        idle = progress ? 0 : idle + 1;
        if (!progress)
            usleep(200);
    }
    c->ok = done == 4;
    return NULL;
}

/* Socket options a QUIC stack applies (fixtures/udp_sockopts.c, measured against native Linux): the ones the host CAN do are forwarded to the real FreeBSD
 * option (same numbers on 11.0, 11.4 and 14.4), the host's control messages come back to the guest; only what the host truly lacks is accepted and dropped. */
static int sopt_set(unsigned long h, int level, int name, int val)
{
    struct lkl_host_socket_request o = { .handle = h, .level = level, .option_name = name, .option = &val, .option_length = 4 };
    return call(LKL_HOST_SOCKET_SETSOCKOPT, &o);
}
static int sopt_get(unsigned long h, int level, int name, int *val)
{
    struct lkl_host_socket_request o = { .handle = h, .level = level, .option_name = name, .option = val, .option_length = 4 };
    int e = call(LKL_HOST_SOCKET_GETSOCKOPT, &o);

    return e == 0 && o.option_length != 4 ? -1000 : e;
}
/* The option the core last handed to the fake host (level, name, int value). */
static int lastfwd(int level, int name, int val) { return g_fwd_level == level && g_fwd_name == name && g_fwd_val == val; }

static void test_sockopt_parity(void)
{
    unsigned long u4 = mksock(LX_AF_INET, LX_SOCK_DGRAM), u6 = mksock(LX_AF_INET6, LX_SOCK_DGRAM);
    int v, nl, nn, ign;
    long calls0;

    CHECK(u4 != 0 && u6 != 0);
    /* translation table */
    CHECK(lkl_net_sockopt_to_native(LX_IPPROTO_IP, 13, &nl, &nn, &ign) == 0 && nl == 0 && nn == 68 && ign == NET_OPT_NATIVE);          /* IP_RECVTOS */
    CHECK(lkl_net_sockopt_to_native(LX_IPPROTO_IPV6, 66, &nl, &nn, &ign) == 0 && nl == 41 && nn == 57 && ign == NET_OPT_NATIVE);      /* IPV6_RECVTCLASS */
    CHECK(lkl_net_sockopt_to_native(LX_IPPROTO_IPV6, 67, &nl, &nn, &ign) == 0 && nn == 61 && ign == NET_OPT_NATIVE);                  /* IPV6_TCLASS */
    CHECK(lkl_net_sockopt_to_native(LX_IPPROTO_IPV6, 62, &nl, &nn, &ign) == 0 && nn == 62 && ign == NET_OPT_NATIVE);                  /* IPV6_DONTFRAG */
    CHECK(lkl_net_sockopt_to_native(LX_IPPROTO_IP, 10, &nl, &nn, &ign) == 0 && nn == 67 && ign == NET_OPT_MTU);                       /* IP_MTU_DISCOVER */
    CHECK(lkl_net_sockopt_to_native(LX_IPPROTO_IPV6, 23, &nl, &nn, &ign) == 0 && nn == 62 && ign == NET_OPT_MTU);                     /* IPV6_MTU_DISCOVER */
    CHECK(lkl_net_sockopt_to_native(LX_IPPROTO_IP, 15, &nl, &nn, &ign) == 0 && nn == 24 && ign == NET_OPT_NATIVE);                    /* IP_FREEBIND */
    CHECK(lkl_net_sockopt_to_native(LX_IPPROTO_IPV6, 78, &nl, &nn, &ign) == 0 && nn == 64 && ign == NET_OPT_NATIVE);                  /* IPV6_FREEBIND */
    CHECK(lkl_net_sockopt_to_native(LX_IPPROTO_IP, 11, &nl, &nn, &ign) == 0 && ign == NET_OPT_KEEP);                                  /* IP_RECVERR */
    CHECK(lkl_net_sockopt_to_native(LX_IPPROTO_IPV6, 25, &nl, &nn, &ign) == 0 && ign == NET_OPT_KEEP);                                /* IPV6_RECVERR */
    CHECK(lkl_net_sockopt_to_native(LX_IPPROTO_IP, 25, &nl, &nn, &ign) == 0 && ign == NET_OPT_KEEP);                                  /* IP_RECVFRAGSIZE */
    CHECK(lkl_net_sockopt_to_native(LX_IPPROTO_IPV6, 77, &nl, &nn, &ign) == 0 && ign == NET_OPT_KEEP);                                /* IPV6_RECVFRAGSIZE */
    CHECK(lkl_net_sockopt_to_native(17, 103, &nl, &nn, &ign) == -LX_ENOPROTOOPT);                                                     /* UDP_SEGMENT stays rejected */
    CHECK(lkl_net_sockopt_to_native(17, 104, &nl, &nn, &ign) == -LX_ENOPROTOOPT && lkl_net_sockopt_to_native(17, 1, &nl, &nn, &ign) == -LX_ENOPROTOOPT);

    /* forwarded to the host, read back from it */
    calls0 = g_sopt_calls;
    CHECK(sopt_set(u4, LX_IPPROTO_IP, 13, 1) == 0 && lastfwd(0, 68, 1) && sopt_get(u4, LX_IPPROTO_IP, 13, &v) == 0 && v == 1);                  /* IP_RECVTOS */
    CHECK(sopt_set(u4, LX_IPPROTO_IP, 15, 1) == 0 && lastfwd(0, 24, 1) && sopt_get(u4, LX_IPPROTO_IP, 15, &v) == 0 && v == 1);                  /* IP_FREEBIND -> IP_BINDANY */
    CHECK(sopt_set(u6, LX_IPPROTO_IPV6, 66, 1) == 0 && lastfwd(41, 57, 1) && sopt_get(u6, LX_IPPROTO_IPV6, 66, &v) == 0 && v == 1);              /* IPV6_RECVTCLASS */
    CHECK(sopt_set(u6, LX_IPPROTO_IPV6, 67, 0x10) == 0 && lastfwd(41, 61, 0x10) && sopt_get(u6, LX_IPPROTO_IPV6, 67, &v) == 0 && v == 0x10);   /* IPV6_TCLASS */
    CHECK(sopt_set(u6, LX_IPPROTO_IPV6, 62, 1) == 0 && lastfwd(41, 62, 1) && sopt_get(u6, LX_IPPROTO_IPV6, 62, &v) == 0 && v == 1);              /* IPV6_DONTFRAG */
    CHECK(sopt_set(u6, LX_IPPROTO_IPV6, 78, 1) == 0 && lastfwd(41, 64, 1) && sopt_get(u6, LX_IPPROTO_IPV6, 78, &v) == 0 && v == 1);              /* IPV6_FREEBIND */
    CHECK(g_sopt_calls - calls0 == 6);                                                                                                  /* every one really reached the host */

    /* IP_MTU_DISCOVER / IPV6_MTU_DISCOVER: DO and PROBE set the host's don't-fragment bit, DONT / WANT clear it, the value set is read back */
    {
        struct { unsigned long h; int level, name, host_name, host_level; } k[2] = {
            { u4, LX_IPPROTO_IP, 10, 67, 0 }, { u6, LX_IPPROTO_IPV6, 23, 62, 41 } };
        static const int in[] = { 2, 3, 0, 1 }, df[] = { 1, 1, 0, 0 };

        for (int i = 0; i < 2; i++)
            for (int j = 0; j < 4; j++) {
                int host;
                struct lkl_host_socket_request g = { .handle = k[i].h, .level = k[i].host_level, .option_name = k[i].host_name,
                                                     .option = &host, .option_length = 4 };

                CHECK(sopt_set(k[i].h, k[i].level, k[i].name, in[j]) == 0);
                CHECK(sopt_get(k[i].h, k[i].level, k[i].name, &v) == 0 && v == in[j]);
                (void)g;
                CHECK(lastfwd(k[i].host_level, k[i].host_name, df[j]));
            }
        CHECK(sopt_set(u4, LX_IPPROTO_IP, 10, 4) == -LX_EINVAL && sopt_set(u4, LX_IPPROTO_IP, 10, -1) == -LX_EINVAL);
    }

    /* what the host truly lacks: accepted, never forwarded, the value read back like Linux (0 before the first set) */
    calls0 = g_sopt_calls;
    CHECK(sopt_get(u4, LX_IPPROTO_IP, 11, &v) == 0 && v == 0);
    CHECK(sopt_set(u4, LX_IPPROTO_IP, 11, 1) == 0 && sopt_get(u4, LX_IPPROTO_IP, 11, &v) == 0 && v == 1);                            /* IP_RECVERR */
    CHECK(sopt_set(u4, LX_IPPROTO_IP, 25, 1) == 0 && sopt_get(u4, LX_IPPROTO_IP, 25, &v) == 0 && v == 1);                            /* IP_RECVFRAGSIZE */
    CHECK(sopt_set(u6, LX_IPPROTO_IPV6, 25, 1) == 0 && sopt_get(u6, LX_IPPROTO_IPV6, 25, &v) == 0 && v == 1);                         /* IPV6_RECVERR */
    CHECK(sopt_set(u6, LX_IPPROTO_IPV6, 77, 1) == 0 && sopt_get(u6, LX_IPPROTO_IPV6, 77, &v) == 0 && v == 1);                         /* IPV6_RECVFRAGSIZE */
    CHECK(g_sopt_calls == calls0);

    /* level of the wrong family */
    CHECK(sopt_set(u4, LX_IPPROTO_IPV6, 26, 1) == -LX_ENOPROTOOPT && sopt_get(u4, LX_IPPROTO_IPV6, 26, &v) == -LX_EOPNOTSUPP);
    CHECK(sopt_set(u4, 17, 103, 1200) == -LX_ENOPROTOOPT && sopt_get(u4, 17, 103, &v) == -LX_ENOPROTOOPT);                          /* UDP_SEGMENT rejected */
    CHECK(sopt_get(u4, 255, 1, &v) == -LX_EOPNOTSUPP);
    g_host_ip_on_v6_einval = 1;                                           /* FreeBSD: IP-level option on a v6-only socket */
    CHECK(sopt_get(u6, LX_IPPROTO_IP, 2, &v) == 0 && v == 64);                                                                          /* IP_TTL default */
    CHECK(sopt_set(u6, LX_IPPROTO_IP, 13, 1) == 0 && sopt_get(u6, LX_IPPROTO_IP, 13, &v) == 0 && v == 1);                           /* accepted, remembered */
    CHECK(sopt_set(u6, LX_IPPROTO_IP, 10, 2) == 0 && sopt_get(u6, LX_IPPROTO_IP, 10, &v) == 0 && v == 2);
    g_host_ip_on_v6_einval = 0;
    CHECK(sopt_set(u6, LX_IPPROTO_IP, 99, 7) == -LX_ENOPROTOOPT);                                                                      /* unknown IP option stays unknown */

    /* the control messages the host delivers come back as tos / traffic_class */
    {
        unsigned long r4 = mksock(LX_AF_INET, LX_SOCK_DGRAM), s4 = mksock(LX_AF_INET, LX_SOCK_DGRAM);
        unsigned char ga[16], loc[16], b2[8];
        unsigned llen;

        gaddr4(ga, 7301, 127, 0, 0, 1);
        CHECK(r4 != 0 && s4 != 0 && do_bind(r4, ga, 16) == 0);
        g_ctl_on = 1; g_ctl_dst[0] = 127; g_ctl_dst[1] = 0; g_ctl_dst[2] = 0; g_ctl_dst[3] = 1;
        g_ctl_tos = 0x12;
        CHECK(do_send(s4, "t", 1, ga) == 1);
        llen = sizeof(loc);
        CHECK(do_recv_local(r4, b2, sizeof(b2), loc, &llen) == 1 && g_last_tos == 0x12 && g_last_tclass == -1);
        g_ctl_tos = -1;
        CHECK(do_send(s4, "t", 1, ga) == 1);
        llen = sizeof(loc);
        CHECK(do_recv_local(r4, b2, sizeof(b2), loc, &llen) == 1 && g_last_tos == -1 && g_last_tclass == -1);
        g_ctl_tclass = 0x28;
        CHECK(do_send(s4, "t", 1, ga) == 1);
        llen = sizeof(loc);
        CHECK(do_recv_local(r4, b2, sizeof(b2), loc, &llen) == 1 && g_last_tos == -1 && g_last_tclass == 0x28);
        g_ctl_tclass = -1; g_ctl_on = 0;
        CHECK(g_mbufs_live == 0);
        CHECK(do_close(r4) == 0 && do_close(s4) == 0);
    }
    /* the destination address options share the host's ONE control message: either Linux option keeps it on, each reads back its own value */
    {
        unsigned long d4 = mksock(LX_AF_INET, LX_SOCK_DGRAM), d6 = mksock(LX_AF_INET6, LX_SOCK_DGRAM);

        CHECK(d4 && d6);
        CHECK(sopt_set(d4, LX_IPPROTO_IP, 8, 1) == 0 && lastfwd(0, 7, 1));                                                    /* IP_PKTINFO */
        CHECK(sopt_set(d4, LX_IPPROTO_IP, 20, 1) == 0 && lastfwd(0, 7, 1));                                                   /* IP_RECVORIGDSTADDR */
        CHECK(sopt_set(d4, LX_IPPROTO_IP, 8, 0) == 0 && lastfwd(0, 7, 1));                                                    /* the other one still on */
        CHECK(sopt_get(d4, LX_IPPROTO_IP, 8, &v) == 0 && v == 0 && sopt_get(d4, LX_IPPROTO_IP, 20, &v) == 0 && v == 1);
        CHECK(sopt_set(d4, LX_IPPROTO_IP, 20, 0) == 0 && lastfwd(0, 7, 0));                                                   /* both off: the host's switch off */
        /* the host refusing the switch (ENOMEM here) must leave the remembered value as it was: the error is returned and a read does not report it as accepted */
        CHECK(sopt_set(d4, LX_IPPROTO_IP, 8, 1) == 0 && sopt_get(d4, LX_IPPROTO_IP, 8, &v) == 0 && v == 1);
        g_sopt_fail_name = 7; g_sopt_fail_errno = 12;
        CHECK(sopt_set(d4, LX_IPPROTO_IP, 8, 0) == -LX_ENOMEM);
        CHECK(sopt_get(d4, LX_IPPROTO_IP, 8, &v) == 0 && v == 1);                                                              /* unchanged */
        CHECK(sopt_set(d4, LX_IPPROTO_IP, 20, 1) == -LX_ENOMEM);
        CHECK(sopt_get(d4, LX_IPPROTO_IP, 20, &v) == 0 && v == 0);                                                             /* was never accepted */
        g_sopt_fail_name = -1; g_sopt_fail_errno = 0;
        CHECK(sopt_set(d4, LX_IPPROTO_IP, 8, 0) == 0 && lastfwd(0, 7, 0));
        CHECK(sopt_set(d6, LX_IPPROTO_IPV6, 74, 1) == 0 && lastfwd(41, 36, 1) && sopt_get(d6, LX_IPPROTO_IPV6, 74, &v) == 0 && v == 1);
        CHECK(sopt_set(d6, LX_IPPROTO_IPV6, 49, 1) == 0 && sopt_set(d6, LX_IPPROTO_IPV6, 74, 0) == 0 && lastfwd(41, 36, 1));  /* IPV6_RECVPKTINFO keeps it on */
        CHECK(sopt_set(d6, LX_IPPROTO_IPV6, 49, 0) == 0 && lastfwd(41, 36, 0));
        CHECK(do_close(d4) == 0 && do_close(d6) == 0);
    }
    CHECK(do_close(u4) == 0 && do_close(u6) == 0);
}

static void test_concurrent(void)
{
    struct echo_ctx srvc = { 0 }, cc[4];
    pthread_t st, ct[4];
    unsigned char ga[16];
    struct lkl_host_socket_request r;
    int i;

    srvc.srv = mksock(LX_AF_INET, LX_SOCK_STREAM);
    gaddr4(ga, 8080, 0, 0, 0, 0);
    CHECK(do_bind(srvc.srv, ga, 16) == 0);
    r = (struct lkl_host_socket_request){ .handle = srvc.srv, .backlog = 8 };
    CHECK(call(LKL_HOST_SOCKET_LISTEN, &r) == 0);
    pthread_create(&st, NULL, echo_server, &srvc);
    for (i = 0; i < 4; i++) {
        cc[i].id = i; cc[i].ok = 0;
        pthread_create(&ct[i], NULL, echo_client, &cc[i]);
    }
    for (i = 0; i < 4; i++) {
        pthread_join(ct[i], NULL);
        CHECK(cc[i].ok);
    }
    pthread_join(st, NULL);
    CHECK(srvc.ok);
    CHECK(do_close(srvc.srv) == 0);
}

struct strand_load {
    pthread_barrier_t *start;
    unsigned id;
    unsigned failures;
};

static void *strand_load_thread(void *opaque)
{
    struct strand_load *w = opaque;
    unsigned long sockets[64] = { 0 };
    unsigned char addr[16];

    pthread_barrier_wait(w->start);
    for (unsigned i = 0; i < 64; i++) {
        sockets[i] = mksock(LX_AF_INET, LX_SOCK_DGRAM);
        if (sockets[i] == 0) {
            w->failures++;
            continue;
        }
        gaddr4(addr, 10000 + w->id * 64 + i, 127, 0, 0, 1);
        if (do_bind(sockets[i], addr, sizeof(addr)) != 0)
            w->failures++;
    }
    for (unsigned i = 0; i < 64; i++) {
        if (sockets[i] == 0)
            continue;
        for (unsigned j = 0; j < 8; j++)
            if (do_poll(sockets[i], LKL_HOST_SOCKET_READABLE) < 0)
                w->failures++;
        if (do_close(sockets[i]) != 0)
            w->failures++;
    }
    return NULL;
}

static void test_strand_pool(void)
{
    pthread_t threads[8];
    struct strand_load callers[8] = { 0 };
    pthread_barrier_t start;

    CHECK(pthread_barrier_init(&start, NULL, 8) == 0);
    for (unsigned i = 0; i < 8; i++) {
        callers[i].start = &start;
        callers[i].id = i;
        CHECK(pthread_create(&threads[i], NULL, strand_load_thread, &callers[i]) == 0);
    }
    for (unsigned i = 0; i < 8; i++) {
        pthread_join(threads[i], NULL);
        CHECK(callers[i].failures == 0);
    }
    CHECK(pthread_barrier_destroy(&start) == 0);
    CHECK(fsocks_live == 0 && fds_live == 0 && upcalls_set == 0);
}
/* A blocked native call occupies only its socket. Another socket completes
 * before release, while later calls on the blocked socket preserve FIFO. */
struct isolated_send {
    unsigned long socket;
    char payload;
    unsigned char dst[16];
    int result, done, native_direct;
};

static void *isolated_send_thread(void *opaque)
{
    struct isolated_send *s = opaque;
    direct_call_seen = &s->native_direct;

    s->result = do_send(s->socket, &s->payload, 1, s->dst);
    direct_call_seen = NULL;
    __atomic_store_n(&s->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static int bulk_entered(void)
{
    return __atomic_load_n(&g_bulk_entered, __ATOMIC_ACQUIRE);
}
static struct isolated_send fast_send;

static int fast_done(void)
{
    return __atomic_load_n(&fast_send.done, __ATOMIC_ACQUIRE);
}

static void test_socket_isolation(void)
{
    unsigned long bulk = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    unsigned long fast = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    unsigned long sink = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    struct isolated_send slow_send = { .socket = bulk, .payload = 'A' };
    struct isolated_send later_send = { .socket = bulk, .payload = 'B' };
    pthread_t slow_thread, later_thread, fast_thread;
    unsigned char addr[16];
    char arrivals[3] = { 0 };
    int direct_receives = 0;
    CHECK(bulk && fast && sink);
    if (!bulk || !fast || !sink)
        return;
    gaddr4(addr, 40123, 127, 0, 0, 1);
    CHECK(do_bind(bulk, addr, sizeof(addr)) == 0);
    gaddr4(addr, 40124, 127, 0, 0, 1);
    CHECK(do_bind(fast, addr, sizeof(addr)) == 0);
    gaddr4(addr, 40125, 127, 0, 0, 1);
    CHECK(do_bind(sink, addr, sizeof(addr)) == 0);
    gaddr4(slow_send.dst, 40125, 127, 0, 0, 1);
    gaddr4(later_send.dst, 40125, 127, 0, 0, 1);
    fast_send = (struct isolated_send){ .socket = fast, .payload = 'C' };
    gaddr4(fast_send.dst, 40125, 127, 0, 0, 1);
    g_bulk_block_port = 40123;
    __atomic_store_n(&g_bulk_entered, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bulk_block, 1, __ATOMIC_RELEASE);
    CHECK(pthread_create(&slow_thread, NULL, isolated_send_thread, &slow_send) == 0);
    CHECK(wait_for(bulk_entered, 2000));
    CHECK(pthread_create(&later_thread, NULL, isolated_send_thread, &later_send) == 0);
    CHECK(pthread_create(&fast_thread, NULL, isolated_send_thread, &fast_send) == 0);
    CHECK(wait_for(fast_done, 1000));
    CHECK(__atomic_load_n(&fast_send.done, __ATOMIC_ACQUIRE) &&
          fast_send.result == 1 &&
          !__atomic_load_n(&slow_send.done, __ATOMIC_ACQUIRE) &&
          !__atomic_load_n(&later_send.done, __ATOMIC_ACQUIRE));
    {
        struct lkl_host_socket_request busy = { .handle = bulk, .buffer = &later_send.payload, .length = 1,
                                                .address = later_send.dst, .address_length = 16 };
        CHECK(call_raw(LKL_HOST_SOCKET_SENDMSG, &busy) == LKL_HOST_SOCKET_BUSY);
    }
    CHECK(net_test_queued_calls() == 0);
    __atomic_store_n(&g_bulk_block, 0, __ATOMIC_RELEASE);
    pthread_join(fast_thread, NULL);
    pthread_join(slow_thread, NULL);
    pthread_join(later_thread, NULL);
    CHECK(slow_send.result == 1 && later_send.result == 1);
    CHECK(slow_send.native_direct == 1 && fast_send.native_direct == 1 &&
          later_send.native_direct == 1);
    for (int i = 0; i < 3; i++)
        CHECK(do_recv(sink, arrivals + i, 1, 0, NULL, NULL, NULL) == 1);
    CHECK(arrivals[0] == 'C' && arrivals[1] == 'A' && arrivals[2] == 'B');
    CHECK(do_send(fast, &fast_send.payload, 1, fast_send.dst) == 1);
    direct_recv_seen = &direct_receives;
    CHECK(do_recv(sink, arrivals, 1, 0, NULL, NULL, NULL) == 1);
    direct_recv_seen = NULL;
    CHECK(direct_receives == 1 && arrivals[0] == 'C');
    {
        struct lkl_host_socket_request invalid = {
            .handle = fast, .address = addr, .address_length = 129,
            .buffer = &fast_send.payload, .length = 1
        };
        CHECK(call(LKL_HOST_SOCKET_SENDMSG, &invalid) == -LX_EINVAL);
    }
    CHECK(do_close(bulk) == 0 && do_close(fast) == 0 && do_close(sink) == 0);
}



/* ---- one test per network finding ------------------------------------------------------------------------------------------------------------------- */

static int g_count_allocs, g_allocs;
static void *(*real_mem_alloc)(unsigned long);
static int g_chunk_probe, g_chunk_probe_ok = -1;
static unsigned long g_probe_tx;
static unsigned char g_probe_dst[16];

static void *probe_send(void *arg)
{
    (void)arg;
    (void)do_send(g_probe_tx, "p", 1, g_probe_dst);             /* a datagram with an address: the port lookup takes the table lock */
    return NULL;
}

static void *watch_alloc(unsigned long size)
{
    if (__atomic_load_n(&g_count_allocs, __ATOMIC_ACQUIRE))
        __atomic_add_fetch(&g_allocs, 1, __ATOMIC_RELAXED);
    if (__atomic_load_n(&g_chunk_probe, __ATOMIC_ACQUIRE) && size > 20000) {       /* a block of socket slots */
        pthread_t t;
        struct timespec until;

        __atomic_store_n(&g_chunk_probe, 0, __ATOMIC_RELEASE);
        pthread_create(&t, NULL, probe_send, NULL);
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 2;
        g_chunk_probe_ok = pthread_timedjoin_np(t, NULL, &until) == 0;
        if (!g_chunk_probe_ok)
            pthread_detach(t);
    }
    return real_mem_alloc(size);
}

static unsigned long bound_dgram(unsigned port)
{
    unsigned long h = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    unsigned char a[16];

    gaddr4(a, port, 127, 0, 0, 1);
    CHECK(h != 0 && do_bind(h, a, 16) == 0);
    return h;
}

static void stream_pair(unsigned port, unsigned long *listener, unsigned long *client, unsigned long *server)
{
    unsigned char a[16];
    struct lkl_host_socket_request r;
    int err = 0;

    *listener = mksock(LX_AF_INET, LX_SOCK_STREAM);
    *client = mksock(LX_AF_INET, LX_SOCK_STREAM);
    gaddr4(a, port, 127, 0, 0, 1);
    CHECK(do_bind(*listener, a, 16) == 0);
    r = (struct lkl_host_socket_request){ .handle = *listener, .backlog = 4 };
    CHECK(call(LKL_HOST_SOCKET_LISTEN, &r) == 0);
    CHECK(do_connect(*client, a) == -LX_EINPROGRESS);
    *server = do_accept(*listener, &err);
    CHECK(err == 0);
}

/* A MSG_TRUNC receive measures the datagram without allocating (it slept for minutes for that buffer). */
static void test_trunc_no_alloc(void)
{
    unsigned long rx = bound_dgram(41001), tx = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    static char big[3000], got[100];
    unsigned char to[16];
    struct lkl_host_socket_request r = { .handle = rx, .buffer = got, .length = sizeof(got), .flags = LX_MSG_TRUNC };

    for (unsigned i = 0; i < sizeof(big); i++)
        big[i] = (char)(i * 7);
    gaddr4(to, 41001, 127, 0, 0, 1);
    CHECK(do_send(tx, big, sizeof(big), to) == (int)sizeof(big));
    CHECK(do_poll(rx, LKL_HOST_SOCKET_READABLE) == LKL_HOST_SOCKET_READABLE);
    __atomic_store_n(&g_allocs, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_count_allocs, 1, __ATOMIC_RELEASE);
    CHECK(call(LKL_HOST_SOCKET_RECVMSG, &r) == (int)sizeof(big));
    __atomic_store_n(&g_count_allocs, 0, __ATOMIC_RELEASE);
    CHECK(g_allocs == 0);
    CHECK((r.result_flags & LX_MSG_TRUNC) && !memcmp(got, big, sizeof(got)));
    CHECK(do_close(rx) == 0 && do_close(tx) == 0);
}

/* The socket table grows without holding the lock every socket shares. */
static void test_table_alloc_unlocked(void)
{
    unsigned long sink = bound_dgram(41002), h[80];
    int n = 0;

    void *(*before)(unsigned long) = lkl_core_host_ops.mem_alloc;

    if (before != watch_alloc) {
        real_mem_alloc = before;
        lkl_core_host_ops.mem_alloc = watch_alloc;
    }
    g_probe_tx = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    gaddr4(g_probe_dst, 41002, 127, 0, 0, 1);
    CHECK(do_send(g_probe_tx, "w", 1, g_probe_dst) == 1);
    __atomic_store_n(&g_chunk_probe, 1, __ATOMIC_RELEASE);
    while (n < 80 && __atomic_load_n(&g_chunk_probe, __ATOMIC_ACQUIRE))
        h[n++] = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    CHECK(g_chunk_probe_ok == 1);
    while (n)
        CHECK(do_close(h[--n]) == 0);
    CHECK(do_close(sink) == 0 && do_close(g_probe_tx) == 0);
    lkl_core_host_ops.mem_alloc = before;
}

struct busy_probe { unsigned long h, other; int second, connect, recv, opt, name, done; };

static void *busy_probe_thread(void *arg)
{
    struct busy_probe *p = arg;
    unsigned char a[16], name[28];
    char c = 'x';
    int v = 1;
    struct lkl_host_socket_request send = { .handle = p->h, .buffer = &c, .length = 1 };
    struct lkl_host_socket_request conn = { .handle = p->h, .address = a, .address_length = 16 };
    struct lkl_host_socket_request recv = { .handle = p->h, .buffer = &c, .length = 1 };
    struct lkl_host_socket_request opt = { .handle = p->h, .level = LX_SOL_SOCKET, .option_name = 8, .option = &v, .option_length = sizeof(v) };
    struct lkl_host_socket_request gn = { .handle = p->h, .address = name, .address_length = sizeof(name) };

    gaddr4(a, 41004, 127, 0, 0, 1);
    v = 65536;
    p->second = call_raw(LKL_HOST_SOCKET_SENDMSG, &send);
    p->recv = call_raw(LKL_HOST_SOCKET_RECVMSG, &recv);
    p->opt = call_raw(LKL_HOST_SOCKET_SETSOCKOPT, &opt);
    p->name = call_raw(LKL_HOST_SOCKET_GETSOCKNAME, &gn);
    p->connect = call_raw(LKL_HOST_SOCKET_CONNECT, &conn);
    __atomic_store_n(&p->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static struct busy_probe g_busy;
static int busy_done(void) { return __atomic_load_n(&g_busy.done, __ATOMIC_ACQUIRE); }

/* While a send is inside the host, another send is told BUSY at once (it waited, freezing a guest CPU), and a receive, an option and a name run beside it. */
static void test_busy_not_queued(void)
{
    unsigned long bulk = bound_dgram(41003), sink = bound_dgram(41004);
    struct isolated_send slow = { .socket = bulk, .payload = 'A' };
    pthread_t slow_thread, probe;

    gaddr4(slow.dst, 41004, 127, 0, 0, 1);
    g_bulk_block_port = 41003;
    __atomic_store_n(&g_bulk_entered, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bulk_block, 1, __ATOMIC_RELEASE);
    CHECK(pthread_create(&slow_thread, NULL, isolated_send_thread, &slow) == 0);
    CHECK(wait_for(bulk_entered, 2000));
    g_busy = (struct busy_probe){ .h = bulk };
    CHECK(pthread_create(&probe, NULL, busy_probe_thread, &g_busy) == 0);
    CHECK(wait_for(busy_done, 1000));
    CHECK(g_busy.second == LKL_HOST_SOCKET_BUSY && g_busy.recv == -LX_EAGAIN && g_busy.opt == 0 && g_busy.name == 0 &&
          g_busy.connect == LKL_HOST_SOCKET_BUSY);
    __atomic_store_n(&g_bulk_block, 0, __ATOMIC_RELEASE);
    pthread_join(slow_thread, NULL);
    pthread_join(probe, NULL);
    CHECK(slow.result == 1);
    CHECK(do_close(bulk) == 0 && do_close(sink) == 0);
}

/* Guest UDP gets Linux's buffer sizes, a refused size the largest the host takes, and new sockets small ones once the budget is used. */
static void test_buffer_sizes(void)
{
    unsigned long d, t;
    struct fsock *fs;
    int v = 400000;
    struct lkl_host_socket_request opt = { .level = LX_SOL_SOCKET, .option_name = 7, .option = &v, .option_length = sizeof(v) };

    d = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    fs = last_socket_so;
    CHECK(d != 0 && fs->sndbuf_req == 212992 && fs->rcvbuf_req == 212992);
    g_sbuf_max = 100000;
    opt.handle = d;
    CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &opt) == 0);
    CHECK(fs->sndbuf_req > 50000 && fs->sndbuf_req <= 100000);
    g_sbuf_max = 0;
    CHECK(do_close(d) == 0);

    {
        unsigned long rx = bound_dgram(41005), tx = mksock(LX_AF_INET, LX_SOCK_DGRAM);
        static char pkt[32000];
        unsigned char to[16];

        gaddr4(to, 41005, 127, 0, 0, 1);
        g_mbcnt_scale = 4096;                              /* 32 KB queued stand for 128 MiB of mbufs */
        CHECK(do_send(tx, pkt, sizeof(pkt), to) == (int)sizeof(pkt));
        t = mksock(LX_AF_INET, LX_SOCK_STREAM);
        CHECK(t != 0 && last_socket_so->rcvbuf_req == 32768 && last_socket_so->sndbuf_req == 32768);
        CHECK(do_close(t) == 0 && do_close(rx) == 0 && do_close(tx) == 0);
        g_mbcnt_scale = 1;
        t = mksock(LX_AF_INET, LX_SOCK_STREAM);
        CHECK(t != 0 && last_socket_so->rcvbuf_req == 0);      /* the charge left with the socket */
        CHECK(do_close(t) == 0);
    }
}

/* An accept that fails (EMFILE) leaves the connection queued: the listener reports it, so the program's accept gets the error. */
static void test_listener_emfile(void)
{
    unsigned long l = mksock(LX_AF_INET, LX_SOCK_STREAM), c = mksock(LX_AF_INET, LX_SOCK_STREAM), a;
    unsigned char addr[16];
    struct lkl_host_socket_request r = { .handle = l, .backlog = 4 };
    int err = 0;

    gaddr4(addr, 41006, 127, 0, 0, 1);
    CHECK(do_bind(l, addr, 16) == 0 && call(LKL_HOST_SOCKET_LISTEN, &r) == 0);
    CHECK(do_connect(c, addr) == -LX_EINPROGRESS);
    g_accept_err = 24;
    CHECK(do_poll(l, LKL_HOST_SOCKET_READABLE) == LKL_HOST_SOCKET_READABLE);
    g_accept_err = 0;
    a = do_accept(l, &err);
    CHECK(err == 0 && do_close(a) == 0 && do_close(c) == 0 && do_close(l) == 0);
}

/* WRITABLE means a send would take something: room up to the low-water mark.  An ACK that leaves less does not consume the one-shot arm bit.  A reset
 * connection's shutdown is ENOTCONN.  A send without host memory says so instead of sleeping. */
static void test_writable_arm_shutdown_nobufs(void)
{
    unsigned long l, c, s;
    static char fill[65536], sink[65536];
    struct fsock *cs;
    struct lkl_host_socket_request r = { .how = 1 };
    int total = 0, n;

    stream_pair(41007, &l, &c, &s);
    cs = last_accept_so->peer;                                   /* the client's native socket */
    cs->snd.lowat = 2048;
    while (total < 65536 - 100 && (n = do_send(c, fill, (unsigned long)(65536 - 100 - total), NULL)) > 0)
        total += n;
    CHECK(total == 65536 - 100);
    CHECK(do_poll(c, LKL_HOST_SOCKET_WRITABLE) == 0);
    arm_dir(c, 1);
    CHECK(do_recv(s, sink, 10, 0, NULL, NULL, NULL) == 10);      /* the peer's ACK: 110 bytes of room */
    CHECK(armed_dir(c, 1) == 1);
    CHECK(do_recv(s, sink, sizeof(sink), 0, NULL, NULL, NULL) > 2048);
    CHECK(armed_dir(c, 1) == 0 && do_poll(c, LKL_HOST_SOCKET_WRITABLE) == LKL_HOST_SOCKET_WRITABLE);
    g_sosend_nombuf = 1;
    CHECK(do_send(c, "x", 1, NULL) == LKL_HOST_SOCKET_NOBUFS);
    g_sosend_nombuf = 0;
    r.handle = c;
    g_shutdown_err = 54;
    CHECK(call(LKL_HOST_SOCKET_SHUTDOWN, &r) == -LX_ENOTCONN);
    g_shutdown_err = 0;
    CHECK(do_close(c) == 0 && do_close(s) == 0 && do_close(l) == 0);
}

/* The peer's FIN shows in poll although unread data is queued ahead of it. */
static void test_hangup_behind_data(void)
{
    unsigned long l, c, s;
    char got[8];

    stream_pair(41012, &l, &c, &s);
    CHECK(do_send(c, "unread", 6, NULL) == 6);
    CHECK(do_close(c) == 0);
    CHECK(do_poll(s, LKL_HOST_SOCKET_READABLE | 0x2000) == (LKL_HOST_SOCKET_READABLE | 0x2000 /* EPOLLRDHUP */));
    CHECK(do_recv(s, got, sizeof(got), 0, NULL, NULL, NULL) == 6 && !memcmp(got, "unread", 6));
    CHECK(do_close(s) == 0 && do_close(l) == 0);
}

/* A failed send to another destination leaves a connected datagram socket connected to its peer. */
static void test_resend_keeps_peer(void)
{
    unsigned long rx = bound_dgram(41008), tx = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    unsigned char peer[16], other[16];
    char got[8];

    gaddr4(peer, 41008, 127, 0, 0, 1);
    gaddr4(other, 41009, 127, 0, 0, 1);
    CHECK(do_connect(tx, peer) == 0);
    g_connect_err = 51;
    g_connect_err_port = 41009;
    CHECK(do_send(tx, "other", 5, other) == -LX_ENETUNREACH);
    g_connect_err = g_connect_err_port = 0;
    CHECK(do_send(tx, "back", 4, NULL) == 4);
    CHECK(do_recv(rx, got, sizeof(got), 0, NULL, NULL, NULL) == 4 && !memcmp(got, "back", 4));
    CHECK(do_close(rx) == 0 && do_close(tx) == 0);
}

struct short_lived { unsigned long h; };

static void short_lived_body(void *arg) { (void)do_poll(((struct short_lived *)arg)->h, LKL_HOST_SOCKET_READABLE); }
static void *short_lived_thread(void *arg)
{
    struct lkl_host_entry frame;

    (void)lkl_host_entry_run(&frame, short_lived_body, arg);
    lkl_host_thread_forget();
    return NULL;
}

/* A thread's call record serves the next thread instead of staying until HALT. */
static void test_call_records_reused(void)
{
    struct short_lived c = { mksock(LX_AF_INET, LX_SOCK_DGRAM) };
    unsigned before;

    before = __atomic_load_n(&sem_alloc_calls, __ATOMIC_RELAXED);
    for (int i = 0; i < 20; i++) {
        pthread_t t;

        CHECK(pthread_create(&t, NULL, short_lived_thread, &c) == 0);
        pthread_join(t, NULL);
    }
    CHECK(__atomic_load_n(&sem_alloc_calls, __ATOMIC_RELAXED) - before <= 1);
    CHECK(do_close(c.h) == 0);
}

static int g_irq_batches;
static int counting_pause(const char *wm, long long sbt, long long pr, int fl)
{
    if (!strcmp(wm, "lklnirq"))
        __atomic_add_fetch(&g_irq_batches, 1, __ATOMIC_RELAXED);
    return mock_pause(wm, sbt, pr, fl);
}

/* A streaming socket's arrivals wait briefly for more before the guest is interrupted; anything else interrupts at once. */
static void test_irq_batching(void)
{
    unsigned long l, c, s;
    static char data[60000];
    int (*saved)(const char *, long long, long long, int) = (void *)lkl_core_imports.pause_sbt;
    int before;

    stream_pair(41010, &l, &c, &s);
    lkl_core_imports.pause_sbt = (void *)counting_pause;
    CHECK(do_send(c, "a", 1, NULL) == 1 && do_recv(s, data, sizeof(data), 0, NULL, NULL, NULL) == 1);
    before = __atomic_load_n(&g_irq_batches, __ATOMIC_RELAXED);
    arm_dir(s, 0);
    CHECK(do_send(c, "b", 1, NULL) == 1);
    sleep_ms(20);
    CHECK(__atomic_load_n(&g_irq_batches, __ATOMIC_RELAXED) == before);      /* a trickle: at once */
    CHECK(do_recv(s, data, sizeof(data), 0, NULL, NULL, NULL) == 1);
    for (int i = 0; i < 4; i++)
        CHECK(do_send(c, data, sizeof(data), NULL) == (int)sizeof(data) &&
              do_recv(s, data, sizeof(data), 0, NULL, NULL, NULL) == (int)sizeof(data));
    sleep_ms(1);
    before = __atomic_load_n(&g_irq_batches, __ATOMIC_RELAXED);
    arm_dir(s, 0);
    CHECK(do_send(c, "c", 1, NULL) == 1);
    sleep_ms(20);
    CHECK(__atomic_load_n(&g_irq_batches, __ATOMIC_RELAXED) > before);       /* a stream: batched */
    lkl_core_imports.pause_sbt = (void *)saved;
    CHECK(do_close(c) == 0 && do_close(s) == 0 && do_close(l) == 0);
}

/* A send arming a fractional TCP_USER_TIMEOUT wakes the timer worker, not every worker. */
static void test_timer_wakes_one_worker(void)
{
    unsigned long l, c, s;
    int ms = 120500;
    struct lkl_host_socket_request opt = { .level = LX_IPPROTO_TCP, .option_name = 18, .option = &ms, .option_length = sizeof(ms) };
    lkl_u32 before;

    stream_pair(41011, &l, &c, &s);
    opt.handle = c;
    CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &opt) == 0);
    sleep_ms(100);
    set_pending(4);
    before = net_test_idle_wake_count();
    CHECK(do_send(c, "ping", 4, NULL) == 4);
    sleep_ms(8);
    CHECK(net_test_idle_wake_count() - before <= 1);
    set_pending(0);
    CHECK(do_close(c) == 0 && do_close(s) == 0 && do_close(l) == 0);
}

static int g_nowait_fail, g_nowait_tries, g_waitok;
static void *famine_malloc(unsigned long size, void *type, int flags)
{
    if (size >= 12345 && size < 12345 + 256) {          /* the host adds its object header */
        if (flags & 2)
            g_waitok++;
        else if (g_nowait_tries++ < g_nowait_fail)
            return NULL;
    }
    return mock_malloc(size, type, flags);
}

/* The host allocator does not sleep in the page allocator: it asks again shortly. */
static void test_alloc_never_waitok(void)
{
    void *p;

    g_nowait_fail = 3;
    g_nowait_tries = g_waitok = 0;
    ki.malloc = famine_malloc;
    p = lkl_core_host_ops.mem_alloc(12345);
    ki.malloc = mock_malloc;
    CHECK(p != NULL && g_waitok == 0 && g_nowait_tries == 4);
    lkl_core_host_ops.mem_free(p);
}

static const struct { const char *name; void (*run)(void); } findings[] = {
    { "trunc_no_alloc", test_trunc_no_alloc }, { "table_alloc_unlocked", test_table_alloc_unlocked }, { "busy_not_queued", test_busy_not_queued },
    { "buffer_sizes", test_buffer_sizes }, { "listener_emfile", test_listener_emfile }, { "writable_arm_shutdown_nobufs", test_writable_arm_shutdown_nobufs },
    { "resend_keeps_peer", test_resend_keeps_peer }, { "call_records_reused", test_call_records_reused }, { "irq_batching", test_irq_batching },
    { "timer_wakes_one_worker", test_timer_wakes_one_worker }, { "alloc_never_waitok", test_alloc_never_waitok },
    { "hangup_behind_data", test_hangup_behind_data },
};

static void test_findings(void)
{
    real_mem_alloc = lkl_core_host_ops.mem_alloc;
    lkl_core_host_ops.mem_alloc = watch_alloc;
    test_trunc_no_alloc();
    test_busy_not_queued();
    test_buffer_sizes();
    test_listener_emfile();
    test_writable_arm_shutdown_nobufs();
    test_resend_keeps_peer();
    test_call_records_reused();
    test_irq_batching();
    test_timer_wakes_one_worker();
    test_alloc_never_waitok();
    test_hangup_behind_data();
    lkl_core_host_ops.mem_alloc = real_mem_alloc;
    CHECK(fsocks_live == 0 && fds_live == 0 && upcalls_set == 0);
}

#if LKL_TARGET_NET_ICMP
/* ---- the ICMP echo proxy (core/net/net_icmp.inc, LKL_TARGET_NET_ICMP) ---------------------------------------------------------------------------------------------------- */
extern void net_test_icmp_times(unsigned long long lifetime_ns, unsigned long long retry_ns);

static struct { int calls, ok; unsigned char src[4], ttl, icmp[1600]; unsigned len; int delay_ms; } g_sinkrec;
static int icmp_sink_fn(void *ctx, const unsigned char src[4], unsigned char ttl, const unsigned char *icmp, unsigned len)
{
    (void)ctx;
    int delay = __atomic_load_n(&g_sinkrec.delay_ms, __ATOMIC_SEQ_CST);

    if (delay) usleep((useconds_t)delay * 1000);
    memcpy(g_sinkrec.src, src, 4);
    g_sinkrec.ttl = ttl;
    g_sinkrec.len = len;
    memcpy(g_sinkrec.icmp, icmp, len < sizeof(g_sinkrec.icmp) ? len : sizeof(g_sinkrec.icmp));
    __atomic_add_fetch(&g_sinkrec.calls, 1, __ATOMIC_SEQ_CST);
    return __atomic_load_n(&g_sinkrec.ok, __ATOMIC_SEQ_CST);
}

#define SINKC __atomic_load_n(&g_sinkrec.calls, __ATOMIC_SEQ_CST)
#define RAWC __atomic_load_n(&g_raw_calls, __ATOMIC_SEQ_CST)
#define RAWN __atomic_load_n(&g_raw_nsent, __ATOMIC_SEQ_CST)
static struct lkl_net_icmp_stats ics(void) { struct lkl_net_icmp_stats s; lkl_net_icmp_stats(&s); return s; }
#define WAITC(cond) do { for (int w_ = 0; w_ < 3000 && !(cond); w_++) usleep(1000); } while (0)

/* An ICMP message: type, code 0, id, seq and `plen` payload bytes (pattern), checksum filled.  Returns its length. */
static unsigned icmp_msg(unsigned char *m, int type, unsigned id, unsigned seq, unsigned plen)
{
    unsigned i, sum = 0;

    memset(m, 0, 8 + plen);
    m[0] = (unsigned char)type; m[4] = (unsigned char)(id >> 8); m[5] = (unsigned char)id; m[6] = (unsigned char)(seq >> 8); m[7] = (unsigned char)seq;
    for (i = 0; i < plen; i++) m[8 + i] = (unsigned char)(i * 7 + 3);
    for (i = 0; i + 1 < 8 + plen; i += 2) sum += (unsigned)(m[i] << 8 | m[i + 1]);
    if ((8 + plen) & 1) sum += (unsigned)m[7 + plen] << 8;
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    sum = ~sum & 0xffff;
    m[2] = (unsigned char)(sum >> 8); m[3] = (unsigned char)sum;
    return 8 + plen;
}

/* What the host's raw socket hands up: IP header + ICMP, from `src`. */
static unsigned ip_icmp(unsigned char *pkt, const unsigned char *src, unsigned ttl, int type, unsigned id, unsigned seq, unsigned plen)
{
    unsigned n = icmp_msg(pkt + 20, type, id, seq, plen);

    memset(pkt, 0, 20);
    pkt[0] = 0x45; pkt[2] = (unsigned char)((20 + n) >> 8); pkt[3] = (unsigned char)(20 + n); pkt[8] = (unsigned char)ttl; pkt[9] = 1;
    memcpy(pkt + 12, src, 4); pkt[16] = 10; pkt[17] = 0; pkt[18] = 2; pkt[19] = 15;
    return 20 + n;
}

/* The host's raw socket receives `pkt`: queue it on the mock raw socket and run the readiness upcall (the real path: sockbuf upcall -> irq source -> lkl-net thread). */
static void raw_inject(const unsigned char *pkt, unsigned len)
{
    struct fsock *rs = NULL;
    unsigned l32 = len;
    int i;

    pthread_mutex_lock(&fmu);
    for (i = 3; i < MAXFD; i++)
        if (fdt[i] && fdt[i]->so->type == 3 && fdt[i]->so->state != S_CLOSED) rs = fdt[i]->so;
    if (rs != NULL && rs->qlen + 32 + len < QCAP) {
        memcpy(rs->q + rs->qlen, &l32, 4);
        memset(rs->q + rs->qlen + 4, 0, 28);
        rs->q[rs->qlen + 4] = 16; rs->q[rs->qlen + 5] = 2;
        memcpy(rs->q + rs->qlen + 32, pkt, len);
        rs->qlen += 32 + len;
    }
    pthread_mutex_unlock(&fmu);
    CHECK(rs != NULL);
    if (rs) upcall(rs);
}

static void icmp_reset_mock(void)
{
    __atomic_store_n(&g_raw_err, 0, __ATOMIC_SEQ_CST); __atomic_store_n(&g_raw_send_err, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_raw_block, 0, __ATOMIC_SEQ_CST);
    g_raw_calls = 0;
    g_raw_nsent = 0;
    memset(&g_sinkrec, 0, sizeof(g_sinkrec));
    __atomic_store_n(&g_sinkrec.ok, 1, __ATOMIC_SEQ_CST);
}

static void test_icmp(void)
{
    static const unsigned char far[4] = { 8, 8, 4, 4 }, other[4] = { 1, 1, 1, 1 };
    unsigned char m[1600], pkt[1700];
    unsigned n, i;
    struct lkl_net_icmp_stats s;
    struct lkl_net_stats ns;

    icmp_reset_mock();
    lkl_net_icmp_sink(icmp_sink_fn, (void *)&g_sinkrec);
    net_test_icmp_times(400ull * 1000000ull, 300ull * 1000000ull);

    /* the layer down: dropped and counted, never queued */
    n = icmp_msg(m, 8, 0x1234, 1, 56);
    CHECK(lkl_net_icmp_echo(far, m, n) == -LX_ENETDOWN);
    s = ics();
    CHECK(s.drop_down == 1 && s.req == 0 && RAWC == 0);

    CHECK(lkl_net_init(NULL) == 0);
    s = ics();
    CHECK(s.req == 0 && s.drop_down == 0 && s.sock_state == 0);                  /* counters restart with the layer */
    CHECK(lkl_net_icmp_echo(far, m, 7) == -LX_EINVAL && lkl_net_icmp_echo(far, m, LKL_NET_ICMP_MAX + 1) == -LX_EINVAL && ics().drop_size == 2);
    CHECK(RAWC == 0);                                                      /* the raw socket is created by the first request, not at init */

    /* 1. a round trip: request out through the raw socket, the reply back to the sink */
    CHECK(lkl_net_icmp_echo(far, m, n) == 0);
    WAITC(ics().sent == 1);
    s = ics();
    CHECK(s.req == 1 && s.sent == 1 && s.sock_open == 1 && s.sock_state == 1 && RAWC == 1 && RAWN == 1);
    CHECK(!memcmp(g_raw_sent[0].sa + 4, far, 4) && g_raw_sent[0].sa[2] == 0 && g_raw_sent[0].len == n && !memcmp(g_raw_sent[0].data, m, n));
    lkl_net_stats(&ns);
    CHECK(ns.upcalls_armed == 1 && ns.sockets_live == 0);                         /* the raw socket's upcall counts for the unload gate, it is no guest socket */
    n = ip_icmp(pkt, far, 55, 0, 0x1234, 1, 56);
    raw_inject(pkt, n);
    WAITC(SINKC == 1);
    CHECK(ics().wake >= 1);                                                        /* the reply arrived by the readiness upcall, not by the 100 ms idle timeout */
    CHECK(SINKC == 1 && !memcmp(g_sinkrec.src, far, 4) && g_sinkrec.ttl == 55 && g_sinkrec.len == 64 && !memcmp(g_sinkrec.icmp, pkt + 20, 64));
    s = ics();
    CHECK(s.rep == 1 && s.rep_drop == 0 && s.unmatched == 0);
    raw_inject(pkt, n);                                                           /* the same reply again: the entry was consumed */
    WAITC(ics().unmatched == 1);
    CHECK(ics().unmatched == 1 && SINKC == 1);
    /* replies that match nothing, and ICMP that is not an echo reply, never reach the guest */
    n = icmp_msg(m, 8, 0x1234, 2, 56); CHECK(lkl_net_icmp_echo(far, m, n) == 0);
    WAITC(ics().sent == 2);
    n = ip_icmp(pkt, far, 55, 0, 0x1235, 2, 56); raw_inject(pkt, n);              /* other identifier */
    n = ip_icmp(pkt, far, 55, 0, 0x1234, 3, 56); raw_inject(pkt, n);              /* other sequence */
    n = ip_icmp(pkt, other, 55, 0, 0x1234, 2, 56); raw_inject(pkt, n);           /* other source */
    WAITC(ics().unmatched == 4);
    CHECK(ics().unmatched == 4 && SINKC == 1);
    n = ip_icmp(pkt, far, 55, 8, 0x1234, 2, 56); raw_inject(pkt, n);              /* somebody else's echo REQUEST arriving at the host */
    n = ip_icmp(pkt, far, 55, 3, 0x1234, 2, 56); raw_inject(pkt, n);              /* destination unreachable */
    n = ip_icmp(pkt, far, 55, 0, 0x1234, 2, 56); pkt[0] = 0x43; raw_inject(pkt, n);   /* bad IHL */
    n = ip_icmp(pkt, far, 55, 0, 0x1234, 2, 56); raw_inject(pkt, 21);             /* truncated */
    raw_inject(pkt, 5);
    usleep(80000);
    CHECK(ics().unmatched == 4 && SINKC == 1 && ics().rep == 1);
    n = ip_icmp(pkt, far, 55, 0, 0x1234, 2, 56); raw_inject(pkt, n);              /* the real reply still works afterwards */
    WAITC(SINKC == 2);
    CHECK(SINKC == 2 && ics().rep == 2);
    /* the sink refuses (the NIC's RX FIFO is full): counted, not retried */
    n = icmp_msg(m, 8, 0x77, 5, 20); CHECK(lkl_net_icmp_echo(other, m, n) == 0);
    WAITC(ics().sent == 3);
    __atomic_store_n(&g_sinkrec.ok, 0, __ATOMIC_SEQ_CST);
    n = ip_icmp(pkt, other, 60, 0, 0x77, 5, 20); raw_inject(pkt, n);
    WAITC(ics().rep_drop == 1);
    CHECK(ics().rep_drop == 1 && ics().rep == 2 && SINKC == 3);
    __atomic_store_n(&g_sinkrec.ok, 1, __ATOMIC_SEQ_CST);
    /* two guest processes ping the same host with the same sequence: the identifier tells them apart */
    n = icmp_msg(m, 8, 0xa, 1, 8); CHECK(lkl_net_icmp_echo(far, m, n) == 0);
    n = icmp_msg(m, 8, 0xb, 1, 8); CHECK(lkl_net_icmp_echo(far, m, n) == 0);
    WAITC(ics().sent == 5);
    n = ip_icmp(pkt, far, 50, 0, 0xb, 1, 8); raw_inject(pkt, n);
    n = ip_icmp(pkt, far, 50, 0, 0xa, 1, 8); raw_inject(pkt, n);
    WAITC(SINKC == 5);
    CHECK(SINKC == 5 && ics().rep == 4 && g_sinkrec.icmp[5] == 0xa);

    /* 2. an unanswered echo is forgotten after its lifetime (400 ms here), its late reply is then unmatched */
    n = icmp_msg(m, 8, 0xe0, 1, 8); CHECK(lkl_net_icmp_echo(far, m, n) == 0);
    WAITC(ics().sent == 6);
    WAITC(ics().expired == 1);
    CHECK(ics().expired == 1);
    n = ip_icmp(pkt, far, 50, 0, 0xe0, 1, 8); raw_inject(pkt, n);
    WAITC(ics().unmatched == 5);
    CHECK(ics().unmatched == 5 && SINKC == 5);

    /* 3. the outstanding table is bounded (64): the 65th distinct echo is dropped and counted, a reply frees a slot */
    net_test_icmp_times(5000ull * 1000000ull, 300ull * 1000000ull);
    {
        unsigned long long sent0 = ics().sent;

        for (i = 0; i < 64; i++) {                                                  /* paced: the pending ring (32) is a different bound */
            n = icmp_msg(m, 8, 0x100, i, 8); CHECK(lkl_net_icmp_echo(far, m, n) == 0);
            if (i % 16 == 15) WAITC(ics().sent == sent0 + i + 1);
        }
        WAITC(ics().sent == sent0 + 64);
        CHECK(ics().sent == sent0 + 64 && ics().drop_table == 0);
        n = icmp_msg(m, 8, 0x100, 64, 8); CHECK(lkl_net_icmp_echo(far, m, n) == 0);
        WAITC(ics().drop_table == 1);
        CHECK(ics().drop_table == 1 && ics().sent == sent0 + 64);
        n = icmp_msg(m, 8, 0x100, 3, 8); CHECK(lkl_net_icmp_echo(far, m, n) == 0);   /* a retransmission of an outstanding echo reuses its entry */
        WAITC(ics().sent == sent0 + 65);
        CHECK(ics().sent == sent0 + 65 && ics().drop_table == 1);
        n = ip_icmp(pkt, far, 50, 0, 0x100, 7, 8); raw_inject(pkt, n);
        WAITC(ics().rep == 5);
        n = icmp_msg(m, 8, 0x100, 64, 8); CHECK(lkl_net_icmp_echo(far, m, n) == 0);
        WAITC(ics().sent == sent0 + 66);
        CHECK(ics().sent == sent0 + 66 && ics().drop_table == 1);
        /* more replies than one pump pass takes (budget 64) and junk among them: all consumed, none lost */
        {
            unsigned long long rep0 = ics().rep, un0 = ics().unmatched;

            for (i = 0; i < 100; i++) { n = ip_icmp(pkt, other, 50, 0, 0x999, i, 8); raw_inject(pkt, n); }
            for (i = 0; i < 64; i++) { if (i == 7) continue; n = ip_icmp(pkt, far, 50, 0, 0x100, i, 8); raw_inject(pkt, n); }
            n = ip_icmp(pkt, far, 50, 0, 0x100, 64, 8); raw_inject(pkt, n);
            WAITC(ics().rep == rep0 + 64);
            CHECK(ics().rep == rep0 + 64 && ics().unmatched == un0 + 100);
        }
    }
    lkl_net_stats(&ns);
    CHECK(ns.upcalls_armed == 1);
    {                                                                              /* the periodic line: exactly these counters, two ring lines under 200 bytes */
        char buf[1024];
        unsigned long long cur = 0;
        unsigned got;
        struct lkl_net_icmp_stats z = ics();

        for (;;)                                                                   /* skip what the ring holds so far */
        { got = lkl_host_log_read(&cur, buf, sizeof(buf) - 1, NULL); if (got == 0) break; }
        lkl_net_icmp_line();
        got = lkl_host_log_read(&cur, buf, sizeof(buf) - 1, NULL);
        buf[got] = 0;
        CHECK(strstr(buf, "ps5: stats: net-icmp req=") != NULL && strstr(buf, " unmatched=") != NULL && strstr(buf, " wake=") != NULL);
        CHECK(strstr(buf, "ps5: stats: net-icmp-sock state=1 open=1 fail=0 errno=0 send_errno=0\n") != NULL);
        CHECK(strstr(buf, "ps5: stats: net-icmp-drop ring=0 table=1 nosock=0 send=0 down=0 dst=0 frag=0 ttl=0 size=2\n") != NULL);
        (void)z;
    }
    CHECK(lkl_net_fini() == 0);                                                    /* the raw socket is closed by the lkl-net thread, its upcall cleared */
    CHECK(__atomic_load_n(&fds_live, __ATOMIC_SEQ_CST) == 0 && __atomic_load_n(&fsocks_live, __ATOMIC_SEQ_CST) == 0 && __atomic_load_n(&upcalls_set, __ATOMIC_SEQ_CST) == 0);
    CHECK(lkl_net_icmp_echo(far, m, 64) == -LX_ENETDOWN);

    /* 4. the pending ring is bounded (32): with the lkl-net thread held inside the host send, the 33rd request is dropped */
    icmp_reset_mock();
    net_test_icmp_times(5000ull * 1000000ull, 300ull * 1000000ull);
    CHECK(lkl_net_init(NULL) == 0);
    __atomic_store_n(&g_raw_block, 1, __ATOMIC_SEQ_CST);
    n = icmp_msg(m, 8, 0x200, 0, 8);
    CHECK(lkl_net_icmp_echo(far, m, n) == 0);
    WAITC(RAWC == 1);
    usleep(20000);                                                                 /* it is now inside kern_sendit, holding its ring slot */
    for (i = 1; i < 32; i++) { n = icmp_msg(m, 8, 0x200, i, 8); CHECK(lkl_net_icmp_echo(far, m, n) == 0); }
    n = icmp_msg(m, 8, 0x200, 32, 8);
    CHECK(lkl_net_icmp_echo(far, m, n) == -LX_ENOBUFS);
    CHECK(ics().drop_ring == 1 && ics().req == 32);
    __atomic_store_n(&g_raw_block, 0, __ATOMIC_SEQ_CST);
    WAITC(ics().sent == 32);
    CHECK(ics().sent == 32 && RAWN == 32);
    for (i = 0; i < 32; i++)                                                       /* in order, intact */
        CHECK(g_raw_sent[i].data[7] == i && g_raw_sent[i].data[5] == 0 && g_raw_sent[i].data[4] == 2);
    n = icmp_msg(m, 8, 0x200, 40, 8); CHECK(lkl_net_icmp_echo(far, m, n) == 0);    /* the ring is usable again */
    WAITC(ics().sent == 33);
    CHECK(ics().sent == 33);

    /* 5. the host refuses the send: counted with its errno, the entry is not left behind (an identical echo is accepted afterwards) */
    __atomic_store_n(&g_raw_send_err, 55, __ATOMIC_SEQ_CST);                                                           /* ENOBUFS */
    n = icmp_msg(m, 8, 0x300, 1, 8); CHECK(lkl_net_icmp_echo(far, m, n) == 0);
    WAITC(ics().drop_send == 1);
    CHECK(ics().drop_send == 1 && ics().send_errno == 55 && ics().sent == 33);
    n = ip_icmp(pkt, far, 50, 0, 0x300, 1, 8); raw_inject(pkt, n);                 /* the echo never left: a reply for it is nobody's */
    WAITC(ics().unmatched == 1);
    CHECK(ics().unmatched == 1 && SINKC == 0);
    n = icmp_msg(m, 8, 0x300, 1, 8);
    __atomic_store_n(&g_raw_send_err, 0, __ATOMIC_SEQ_CST);
    CHECK(lkl_net_icmp_echo(far, m, n) == 0);
    WAITC(ics().sent == 34);
    CHECK(ics().sent == 34);
    CHECK(lkl_net_fini() == 0 && __atomic_load_n(&fds_live, __ATOMIC_SEQ_CST) == 0 && __atomic_load_n(&upcalls_set, __ATOMIC_SEQ_CST) == 0);

    /* 6. the host refuses the raw socket (the PS5 question: EPERM): a counter and the errno, no retry storm, the guest's echoes are dropped, one new attempt after the pause */
    icmp_reset_mock();
    net_test_icmp_times(5000ull * 1000000ull, 300ull * 1000000ull);
    CHECK(lkl_net_init(NULL) == 0);
    __atomic_store_n(&g_raw_err, 1, __ATOMIC_SEQ_CST);                                                                 /* EPERM */
    n = icmp_msg(m, 8, 0x400, 1, 56);
    CHECK(lkl_net_icmp_echo(far, m, n) == 0);                                      /* accepted into the ring: the failure is found by the lkl-net thread */
    WAITC(ics().sock_fail == 1 && ics().sock_state == 2 && ics().drop_nosock == 1 && RAWC == 1);
    s = ics();
    CHECK(s.sock_fail == 1 && s.sock_errno == 1 && s.sock_state == 2 && s.drop_nosock == 1 && s.sent == 0 && RAWC == 1);
    for (i = 0; i < 500; i++)                                                      /* a guest pinging in a loop: fail fast, no queueing, no new socket() */
        CHECK(lkl_net_icmp_echo(far, m, n) == -LX_ENETUNREACH);
    s = ics();
    CHECK(RAWC == 1 && s.sock_fail == 1 && s.drop_nosock == 501 && s.req == 1);
    lkl_net_stats(&ns);
    CHECK(ns.upcalls_armed == 0 && ns.errors == 0);
    usleep(350000);                                                                /* the pause is over: ONE more attempt, which fails again and pauses again */
    CHECK(lkl_net_icmp_echo(far, m, n) == 0);
    WAITC(ics().sock_fail == 2);
    CHECK(ics().sock_fail == 2 && RAWC == 2 && lkl_net_icmp_echo(far, m, n) == -LX_ENETUNREACH);
    __atomic_store_n(&g_raw_err, 0, __ATOMIC_SEQ_CST);
    usleep(350000);                                                                /* the host allows it now (e.g. a transient ENOBUFS): the proxy recovers on its own */
    CHECK(lkl_net_icmp_echo(far, m, n) == 0);
    WAITC(ics().sent == 1);
    s = ics();
    CHECK(s.sent == 1 && s.sock_state == 1 && s.sock_open == 1 && RAWC == 3 && s.sock_errno == 1);
    CHECK(lkl_net_fini() == 0 && __atomic_load_n(&fds_live, __ATOMIC_SEQ_CST) == 0 && __atomic_load_n(&upcalls_set, __ATOMIC_SEQ_CST) == 0);

    /* 7. teardown with the raw socket open and requests in flight: HALT flags the core DEAD before fini; the lkl-net thread still closes the socket and clears its upcall */
    icmp_reset_mock();
    CHECK(lkl_net_init(NULL) == 0);
    n = icmp_msg(m, 8, 0x500, 1, 8); CHECK(lkl_net_icmp_echo(far, m, n) == 0);
    WAITC(ics().sent == 1);
    CHECK(__atomic_load_n(&fds_live, __ATOMIC_SEQ_CST) == 1 && __atomic_load_n(&upcalls_set, __ATOMIC_SEQ_CST) == 1);
    usleep(150000);
    lkl_host_dead_nounwind(LKL_HOST_DEAD_HALT);
    usleep(200000);
    CHECK(lkl_net_fini() == 0);
    CHECK(__atomic_load_n(&fds_live, __ATOMIC_SEQ_CST) == 0 && __atomic_load_n(&fsocks_live, __ATOMIC_SEQ_CST) == 0 && __atomic_load_n(&upcalls_set, __ATOMIC_SEQ_CST) == 0);
    lkl_host_dead_clear();

    /* 8. a sink that is running delays its own withdrawal: the NIC must be able to go away without the lkl-net thread inside it */
    icmp_reset_mock();
    CHECK(lkl_net_init(NULL) == 0);
    n = icmp_msg(m, 8, 0x600, 1, 8); CHECK(lkl_net_icmp_echo(far, m, n) == 0);
    WAITC(ics().sent == 1);
    __atomic_store_n(&g_sinkrec.delay_ms, 300, __ATOMIC_SEQ_CST);
    n = ip_icmp(pkt, far, 50, 0, 0x600, 1, 8); raw_inject(pkt, n);
    usleep(80000);                                                                 /* the sink call is in its sleep */
    {
        struct timespec t0, t1;

        clock_gettime(CLOCK_MONOTONIC, &t0);
        lkl_net_icmp_sink(NULL, (void *)&g_sinkrec);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        CHECK((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000 >= 150);   /* waited for the running call */
        CHECK(SINKC == 1);
    }
    __atomic_store_n(&g_sinkrec.delay_ms, 0, __ATOMIC_SEQ_CST);
    n = icmp_msg(m, 8, 0x601, 1, 8); CHECK(lkl_net_icmp_echo(far, m, n) == 0);
    WAITC(ics().sent == 2);
    n = ip_icmp(pkt, far, 50, 0, 0x601, 1, 8); raw_inject(pkt, n);                 /* no sink registered: dropped and counted, nothing called */
    WAITC(ics().rep_drop == 1);
    CHECK(ics().rep_drop == 1 && SINKC == 1);
    lkl_net_icmp_sink(icmp_sink_fn, (void *)&g_sinkrec);
    CHECK(lkl_net_fini() == 0 && __atomic_load_n(&fds_live, __ATOMIC_SEQ_CST) == 0 && __atomic_load_n(&upcalls_set, __ATOMIC_SEQ_CST) == 0);
    lkl_net_icmp_sink(NULL, (void *)&g_sinkrec);
    net_test_icmp_times(0, 0);
}
#endif

/* A stream socket polled BEFORE connect() (select / poll / epoll_ctl ADD): Linux's tcp_poll() on an unconnected socket is POLLOUT|POLLHUP with SO_ERROR 0.  FreeBSD's soreceive answers
 * ENOTCONN for it; that used to be parked as the socket's error, so the connect that followed completed with ERROR|HUP and SO_ERROR 107 (Steam: ConnectFailed 'Connection Failed':6b). */
static void test_poll_before_connect(void)
{
    const int R = LKL_HOST_SOCKET_READABLE, W = LKL_HOST_SOCKET_WRITABLE, ER = LKL_HOST_SOCKET_ERROR, H = LKL_HOST_SOCKET_HANGUP;
    unsigned long srv, c;
    unsigned char ga[16];
    struct lkl_host_socket_request r;
    char buf[8];
    int e;

    srv = mksock(LX_AF_INET, LX_SOCK_STREAM);
    gaddr4(ga, 8091, 0, 0, 0, 0);
    CHECK(do_bind(srv, ga, 16) == 0);
    r = (struct lkl_host_socket_request){ .handle = srv, .backlog = 8 };
    CHECK(call(LKL_HOST_SOCKET_LISTEN, &r) == 0);
    c = mksock(LX_AF_INET, LX_SOCK_STREAM);
    CHECK(do_poll(c, R | W | ER | H) == (W | H));                      /* fresh socket: writable + hangup, not readable, no error */
    CHECK(do_poll(c, R) == H);                                          /* only readability asked: hangup alone (epoll registered for EPOLLIN: ev=0x10) */
    CHECK(do_poll(c, R | W | ER | H) == (W | H));                      /* and again: polling leaves nothing behind */
    CHECK(get_error(c) == 0);                                           /* SO_ERROR is 0, not ENOTCONN */
    gaddr4(ga, 8091, 127, 0, 0, 1);
    CHECK(do_connect(c, ga) == -LX_EINPROGRESS);
    CHECK(do_poll(c, R | W | ER | H) == W);                             /* connected: plainly writable */
    CHECK(get_error(c) == 0);
    CHECK(do_send(c, "x", 1, NULL) == 1);                               /* the first send is not failed with the parked error */
    CHECK(do_recv(c, buf, sizeof(buf), 0, NULL, NULL, NULL) == -LX_EAGAIN);
    CHECK(do_close(c) == 0);
    c = mksock(LX_AF_INET, LX_SOCK_STREAM);                             /* a refused connect still reports its own error */
    gaddr4(ga, 8092, 127, 0, 0, 1);
    CHECK(do_poll(c, R | W | ER | H) == (W | H));
    e = do_connect(c, ga);
    CHECK(e == -LX_ECONNREFUSED || e == -LX_EINPROGRESS);
    CHECK(do_close(c) == 0);
    CHECK(do_close(srv) == 0);
}

/* An unclassified source, such as virtio-GPU, must progress while a block
 * callback owns pump 0. Network has its own pump at the opposite end. */
static unsigned irq_route_block_entered, irq_route_block_released, irq_route_others;

static void irq_route_block(void *arg)
{
    (void)arg;
    __atomic_store_n(&irq_route_block_entered, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&irq_route_block_released, __ATOMIC_ACQUIRE))
        usleep(100);
    __atomic_store_n(&irq_route_block_entered, 2, __ATOMIC_RELEASE);
}

static void irq_route_other(void *arg)
{
    (void)arg;
    __atomic_add_fetch(&irq_route_others, 1, __ATOMIC_RELEASE);
}

static int irq_route_block_started(void)
{
    return __atomic_load_n(&irq_route_block_entered, __ATOMIC_ACQUIRE) == 1;
}

static int irq_route_block_done(void)
{
    return __atomic_load_n(&irq_route_block_entered, __ATOMIC_ACQUIRE) == 2;
}

static int irq_route_others_done(void)
{
    return __atomic_load_n(&irq_route_others, __ATOMIC_ACQUIRE) == 2;
}

static void test_irq_source_routing(void)
{
    int blk = lkl_host_irq_src_alloc(irq_route_block, NULL, NULL);
    int gpu = lkl_host_irq_src_alloc(irq_route_other, NULL, NULL);
    int net = lkl_host_irq_src_alloc(irq_route_other, NULL, NULL);

    CHECK(blk >= 0 && gpu >= 0 && net >= 0);
    if (blk < 0 || gpu < 0 || net < 0)
        return;
    lkl_host_irq_src_set_class(blk, LKL_IRQ_SRC_BLOCK);
    lkl_host_irq_src_set_class(net, LKL_IRQ_SRC_NETWORK);
    lkl_host_irq_raise(blk);
    CHECK(wait_for(irq_route_block_started, 1000));
    lkl_host_irq_raise(gpu);
    lkl_host_irq_raise(net);
    CHECK(wait_for(irq_route_others_done, 1000));
    CHECK(irq_route_block_started());
    __atomic_store_n(&irq_route_block_released, 1, __ATOMIC_RELEASE);
    CHECK(wait_for(irq_route_block_done, 1000));
    lkl_host_irq_src_free(blk);
    lkl_host_irq_src_free(gpu);
    lkl_host_irq_src_free(net);
}

static unsigned irq_halt_entered, irq_halt_release;
static unsigned irq_halt_cpu_slot[63];
static int irq_halt_cpu[4], irq_halt_num_cpu, irq_halt_seen_cpu[4], irq_halt_affinity_error;

static void irq_halt_hold(void *arg)
{
    unsigned slot = *(unsigned *)arg;
    cpu_set_t affinity;

    CPU_ZERO(&affinity);
    CPU_SET(irq_halt_cpu[slot % irq_halt_num_cpu], &affinity);
    if (pthread_setaffinity_np(pthread_self(), sizeof(affinity), &affinity))
        __atomic_store_n(&irq_halt_affinity_error, 1, __ATOMIC_RELEASE);
    irq_halt_seen_cpu[slot] = sched_getcpu();
    __atomic_add_fetch(&irq_halt_entered, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&irq_halt_entered, __ATOMIC_ACQUIRE) != 4)
        usleep(100);
    (void)lkl_trigger_irq(7); /* same guest IRQ from four simultaneously active pumps */
    while (!__atomic_load_n(&irq_halt_release, __ATOMIC_ACQUIRE))
        usleep(500);
}

static void test_irq_pump_halt(void)
{
    int ids[63], chosen[4] = { -1, -1, -1, -1 };
    unsigned count = 0, ready = 0, cpu_count = 0;
    int irq_calls_before = __atomic_load_n(&irq_calls, __ATOMIC_ACQUIRE);
    cpu_set_t allowed;

    CPU_ZERO(&allowed);
    CHECK(sched_getaffinity(0, sizeof(allowed), &allowed) == 0);
    for (int cpu = 0; cpu < CPU_SETSIZE && cpu_count < 4; cpu++)
        if (CPU_ISSET(cpu, &allowed))
            irq_halt_cpu[cpu_count++] = cpu;
    CHECK(cpu_count >= 2);
    irq_halt_num_cpu = cpu_count;
    for (; count < 63 && ready != 4; count++) {
        irq_halt_cpu_slot[count] = 0;
        int id = lkl_host_irq_src_alloc(irq_halt_hold, &irq_halt_cpu_slot[count], NULL);
        if (id < 0)
            break;
        irq_halt_cpu_slot[count] = id % 4;
        ids[count] = id;
        if (chosen[id % 4] < 0) {
            chosen[id % 4] = id;
            ready++;
        }
    }
    CHECK(ready == 4 && lkl_host_irq_pump_count() == 4);
    __atomic_store_n(&irq_halt_entered, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&irq_halt_release, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&irq_overlap_on, 1, __ATOMIC_RELEASE);
    if (ready == 4) {
        lkl_host_irq_src_set_class(chosen[0], LKL_IRQ_SRC_BLOCK);
        lkl_host_irq_src_set_class(chosen[3], LKL_IRQ_SRC_NETWORK);
        for (unsigned i = 0; i < 4; i++)
            lkl_host_irq_raise(chosen[i]);
    }
    for (unsigned i = 0; i < 3000 &&
         __atomic_load_n(&irq_halt_entered, __ATOMIC_ACQUIRE) < 4; i++)
        usleep(1000);
    CHECK(__atomic_load_n(&irq_halt_entered, __ATOMIC_ACQUIRE) == 4);
    for (unsigned i = 0; i < 3000 &&
         __atomic_load_n(&irq_calls, __ATOMIC_ACQUIRE) < irq_calls_before + 4; i++)
        usleep(1000);
    CHECK(__atomic_load_n(&irq_calls, __ATOMIC_ACQUIRE) == irq_calls_before + 4);
    CHECK(__atomic_load_n(&irq_overlap_both, __ATOMIC_ACQUIRE));
    __atomic_store_n(&irq_overlap_on, 0, __ATOMIC_RELEASE);
    CHECK(!__atomic_load_n(&irq_halt_affinity_error, __ATOMIC_ACQUIRE));
    CHECK(irq_halt_seen_cpu[0] != irq_halt_seen_cpu[1]);
    lkl_host_dead_nounwind(LKL_HOST_DEAD_HALT);
    CHECK(lkl_host_fini() == LKL_EBUSY);       /* all pumps are still executing their callback */
    for (unsigned i = 0; i < count; i++)
        lkl_host_irq_src_free(ids[i]);
    __atomic_store_n(&irq_halt_release, 1, __ATOMIC_RELEASE);
}

/* ---- post-call masks, direct POLL, IRQ arm bit, strands, bound-address hash, untimed workers ----------------------------------------------------------------------------- */

#define POST_VALID LKL_HOST_SOCKET_POST_VALID

/* SENDMSG/RECVMSG hand the guest the state of their direction after the call (request.post_mask); POLL runs on the caller's thread when the socket fields can answer it. */
static void test_post_mask_and_direct_poll(void)
{
    const int R = LKL_HOST_SOCKET_READABLE, W = LKL_HOST_SOCKET_WRITABLE;
    unsigned long srv, c1, a1, u1, u2;
    unsigned char ga[16], ua[16], buf[QCAP];
    struct lkl_host_socket_request r, sh;
    unsigned before;
    int e, n = 0, last = 0, i;

    srv = mksock(LX_AF_INET, LX_SOCK_STREAM);
    gaddr4(ga, 8190, 0, 0, 0, 0);
    CHECK(do_bind(srv, ga, 16) == 0);
    r = (struct lkl_host_socket_request){ .handle = srv, .backlog = 8 };
    CHECK(call(LKL_HOST_SOCKET_LISTEN, &r) == 0);
    c1 = mksock(LX_AF_INET, LX_SOCK_STREAM);
    gaddr4(ga, 8190, 127, 0, 0, 1);
    CHECK(do_connect(c1, ga) == -LX_EINPROGRESS);
    CHECK(do_poll(srv, R) == R);
    a1 = do_accept(srv, &e);
    CHECK(a1 != 0 && e == 0);
    if (!a1)
        return;

    CHECK(do_poll(c1, W) == W);                                             /* the connect has completed (a connecting socket reports no post-call word) */
    before = net_test_direct_count(LKL_HOST_SOCKET_POLL);
    for (i = 0; i < 8; i++)
        CHECK(do_poll(a1, R | W) == W);
    CHECK(net_test_direct_count(LKL_HOST_SOCKET_POLL) == before + 8);      /* answered on the caller's thread: no queued round trip */
    before = net_test_direct_count(LKL_HOST_SOCKET_POLL);
    CHECK(do_poll(srv, R) == 0);
    CHECK(net_test_direct_count(LKL_HOST_SOCKET_POLL) == before);          /* a listener's pre-accept needs the descriptor table: worker */
    lkl_core_kabi.sockbuf_sb_lowat = LKL_KABI_ABSENT;                       /* the fields are not trusted: the worker answers with its descriptor calls */
    CHECK(do_poll(a1, R | W) == W);
    CHECK(net_test_direct_count(LKL_HOST_SOCKET_POLL) == before);
    lkl_core_kabi.sockbuf_sb_lowat = offsetof(struct m_sockbuf, lowat);

    r = (struct lkl_host_socket_request){ .handle = c1, .buffer = "abc", .length = 3 };
    CHECK(call(LKL_HOST_SOCKET_SENDMSG, &r) == 3 && r.post_mask == (POST_VALID | W));
    r = (struct lkl_host_socket_request){ .handle = a1, .buffer = buf, .length = 1 };
    CHECK(call(LKL_HOST_SOCKET_RECVMSG, &r) == 1 && r.post_mask == (POST_VALID | R));   /* two bytes remain */
    r = (struct lkl_host_socket_request){ .handle = a1, .buffer = buf, .length = 16 };
    CHECK(call(LKL_HOST_SOCKET_RECVMSG, &r) == 2 && r.post_mask == POST_VALID);          /* drained: a valid word without READABLE */
    for (i = 0; i < 64; i++) {
        r = (struct lkl_host_socket_request){ .handle = c1, .buffer = buf, .length = 4096 };
        n = call(LKL_HOST_SOCKET_SENDMSG, &r);
        if (n <= 0)
            break;
        last = (int)r.post_mask;
    }
    CHECK(n == -LX_EAGAIN && last == (int)POST_VALID);                      /* the send that filled the buffer said so */
    while (do_recv(a1, buf, sizeof(buf), 0, NULL, NULL, NULL) > 0)
        ;
    sh = (struct lkl_host_socket_request){ .handle = c1, .how = 1 };
    CHECK(call(LKL_HOST_SOCKET_SHUTDOWN, &sh) == 0);
    r = (struct lkl_host_socket_request){ .handle = a1, .buffer = buf, .length = 16 };
    CHECK(call(LKL_HOST_SOCKET_RECVMSG, &r) == 0 && r.post_mask == 0);       /* the peer's FIN is exceptional: no word, the guest polls */

    u1 = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    u2 = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    gaddr4(ua, 15001, 127, 0, 0, 1);
    CHECK(do_bind(u1, ua, 16) == 0);
    CHECK(do_send(u2, "", 0, ua) == 0);                                     /* a zero-length datagram: a record without bytes */
    CHECK(do_poll(u1, R) == R);
    r = (struct lkl_host_socket_request){ .handle = u1, .buffer = buf, .length = 16 };
    CHECK(call(LKL_HOST_SOCKET_RECVMSG, &r) == 0 && r.post_mask == POST_VALID);
    CHECK(do_poll(u1, R) == 0);
    CHECK(do_close(u1) == 0 && do_close(u2) == 0);
    CHECK(do_close(a1) == 0 && do_close(c1) == 0 && do_close(srv) == 0);
}

/* The one-shot arm bit: an upcall always advances the generation and the mask, and raises the IRQ only through an armed direction (one raise per arming). */
static void test_irq_arm(void)
{
    const int R = LKL_HOST_SOCKET_READABLE;
    unsigned long u1 = mksock(LX_AF_INET, LX_SOCK_DGRAM), u2 = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    unsigned char ua[16];
    unsigned slot = (unsigned)u1 - 1, gen0, base;
    int calls0;
    struct lkl_net_stats s0, s1;

    gaddr4(ua, 15002, 127, 0, 0, 1);
    CHECK(u1 && u2 && do_bind(u1, ua, 16) == 0);
    usleep(30000);                                                          /* earlier IRQs have been delivered */
    CHECK(!armed_dir(u1, 0) && !armed_dir(u1, 1));

    /* not armed: the generation and the mask move, nothing is raised, no bit is left behind */
    lkl_net_stats(&s0);
    gen0 = __atomic_load_n(&ready_map.rcv_gen[slot], __ATOMIC_ACQUIRE);
    base = __atomic_load_n(&ready_count[slot], __ATOMIC_SEQ_CST);
    calls0 = __atomic_load_n(&irq_calls, __ATOMIC_SEQ_CST);
    CHECK(do_send(u2, "x", 1, ua) == 1);
    CHECK(__atomic_load_n(&ready_map.rcv_gen[slot], __ATOMIC_ACQUIRE) == gen0 + 1 &&
          __atomic_load_n(&ready_map.rcv_mask[slot], __ATOMIC_ACQUIRE) == (unsigned)R);
    usleep(30000);
    CHECK(__atomic_load_n(&ready_count[slot], __ATOMIC_SEQ_CST) == base && __atomic_load_n(&irq_calls, __ATOMIC_SEQ_CST) == calls0);
    CHECK((__atomic_load_n(&ready_map.slots[slot / 64], __ATOMIC_SEQ_CST) >> (slot % 64) & 1) == 0 &&
          __atomic_load_n(&ready_map.words, __ATOMIC_SEQ_CST) == 0);
    lkl_net_stats(&s1);
    CHECK(s1.irq_raises == s0.irq_raises && s1.irq_skipped > s0.irq_skipped);

    /* armed: exactly one raise, and the bit is consumed */
    arm_dir(u1, 0);
    ready_expect = slot;
    ready_base = __atomic_load_n(&ready_count[slot], __ATOMIC_SEQ_CST);
    CHECK(do_send(u2, "x", 1, ua) == 1);
    CHECK(wait_for(ready_pred, 2000));
    CHECK(!armed_dir(u1, 0));
    lkl_net_stats(&s0);
    CHECK(s0.irq_raises == s1.irq_raises + 1);

    /* one-shot: the next upcall does not raise */
    base = __atomic_load_n(&ready_count[slot], __ATOMIC_SEQ_CST);
    CHECK(do_send(u2, "x", 1, ua) == 1);
    usleep(30000);
    CHECK(__atomic_load_n(&ready_count[slot], __ATOMIC_SEQ_CST) == base);
    lkl_net_stats(&s1);
    CHECK(s1.irq_raises == s0.irq_raises);

    /* directions are independent: arming the send side leaves the receive side unarmed, and vice versa */
    arm_dir(u1, 1);
    ready_base = __atomic_load_n(&ready_count[slot], __ATOMIC_SEQ_CST);
    CHECK(do_send(u2, "x", 1, ua) == 1);
    CHECK(wait_for(ready_pred, 2000));
    CHECK(!armed_dir(u1, 1) && !armed_dir(u1, 0));
    arm_dir(u1, 0);
    ready_base = __atomic_load_n(&ready_count[slot], __ATOMIC_SEQ_CST);
    CHECK(do_send(u2, "x", 1, ua) == 1);
    CHECK(wait_for(ready_pred, 2000));
    CHECK(!armed_dir(u1, 0) && !armed_dir(u1, 1));
    CHECK(do_close(u1) == 0 && do_close(u2) == 0);
}

/* No lost wakeup: the receiver follows the guest's protocol exactly - sample the generation, call recv, on EAGAIN arm, full barrier, re-read the generation (changed: look
 * again), else sleep until the IRQ delivered its slot - while a sender blasts datagrams.  A wake the core drops would show as a receiver asleep past its deadline. */
struct arm_stress {
    unsigned long rx, tx;
    unsigned char addr[16];
    int total, received, lost;
};

static void *arm_sender(void *p)
{
    struct arm_stress *a = p;
    int i;

    for (i = 0; i < a->total; i++) {
        while (do_send(a->tx, "m", 1, a->addr) == -LX_EAGAIN)
            sched_yield();
        if ((i & 31) == 0)
            sched_yield();
    }
    return NULL;
}

static void *arm_receiver(void *p)
{
    struct arm_stress *a = p;
    unsigned slot = (unsigned)a->rx - 1;
    unsigned char b[8];

    while (a->received < a->total) {
        unsigned gen = __atomic_load_n(&ready_map.rcv_gen[slot], __ATOMIC_ACQUIRE);
        unsigned irq = __atomic_load_n(&ready_count[slot], __ATOMIC_SEQ_CST);
        int i;

        if (do_recv(a->rx, b, sizeof(b), 0, NULL, NULL, NULL) > 0) {
            a->received++;
            continue;
        }
        arm_dir(a->rx, 0);                                                  /* a seq_cst read-modify-write: the barrier */
        if (__atomic_load_n(&ready_map.rcv_gen[slot], __ATOMIC_ACQUIRE) != gen)
            continue;
        for (i = 0; i < 4000 && __atomic_load_n(&ready_count[slot], __ATOMIC_SEQ_CST) == irq; i++)
            usleep(500);
        if (__atomic_load_n(&ready_count[slot], __ATOMIC_SEQ_CST) == irq) {
            a->lost++;
            break;
        }
    }
    return NULL;
}

static void test_irq_arm_no_lost_wakeup(void)
{
    struct arm_stress a = { .total = 20000 };
    struct lkl_net_stats s0, s1;
    pthread_t t_rx, t_tx;

    a.rx = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    a.tx = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    gaddr4(a.addr, 15003, 127, 0, 0, 1);
    CHECK(a.rx && a.tx && do_bind(a.rx, a.addr, 16) == 0);
    lkl_net_stats(&s0);
    pthread_create(&t_rx, NULL, arm_receiver, &a);
    pthread_create(&t_tx, NULL, arm_sender, &a);
    pthread_join(t_tx, NULL);
    pthread_join(t_rx, NULL);
    lkl_net_stats(&s1);
    CHECK(a.lost == 0 && a.received == a.total);
    CHECK(s1.irq_raises - s0.irq_raises <= (unsigned)a.total);               /* never more raises than datagrams (an IRQ per segment is what this replaces) */
    CHECK(do_close(a.rx) == 0 && do_close(a.tx) == 0);
}

/* Direct callers and queued calls share one strand per slot without a global lock: close/reuse races, then a census of the free list. */
static unsigned long churn_handle;
static int churn_stop, churn_bad;

static void *churn_poller(void *p)
{
    int mode = (int)(long)p;
    unsigned char b[8];

    while (!__atomic_load_n(&churn_stop, __ATOMIC_ACQUIRE)) {
        unsigned long h = __atomic_load_n(&churn_handle, __ATOMIC_ACQUIRE);
        int e = mode == 0 ? do_poll(h, LKL_HOST_SOCKET_READABLE | LKL_HOST_SOCKET_WRITABLE) :
                mode == 1 ? do_recv(h, b, sizeof(b), 0, NULL, NULL, NULL) : do_send(h, "z", 1, NULL);

        if (e < 0 && e != -LX_EBADF && e != -LX_EAGAIN && e != -LX_EDESTADDRREQ && e != -LX_ENOTCONN && e != -LX_EPIPE)
            __atomic_add_fetch(&churn_bad, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

static void test_strand_churn(void)
{
    static unsigned long hs[300];
    static unsigned char seen[LKL_HOST_SOCKET_SLOTS];
    pthread_t th[6];
    struct lkl_net_stats s0, s1;
    long fds0 = fds_live;
    int i;

    lkl_net_stats(&s0);
    churn_stop = 0;
    churn_bad = 0;
    churn_handle = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    for (i = 0; i < 6; i++)
        pthread_create(&th[i], NULL, churn_poller, (void *)(long)(i % 3));
    for (i = 0; i < 1500; i++) {
        unsigned long h = __atomic_load_n(&churn_handle, __ATOMIC_ACQUIRE);

        usleep(i & 7);
        CHECK(do_close(h) == 0);                                            /* serialised behind whatever runs on the slot */
        __atomic_store_n(&churn_handle, mksock(LX_AF_INET, (i & 1) ? LX_SOCK_STREAM : LX_SOCK_DGRAM), __ATOMIC_RELEASE);
        CHECK(do_close(h) == -LX_EBADF);
    }
    __atomic_store_n(&churn_stop, 1, __ATOMIC_RELEASE);
    for (i = 0; i < 6; i++)
        pthread_join(th[i], NULL);
    CHECK(churn_bad == 0);
    CHECK(do_close(churn_handle) == 0);
    /* nothing leaked, nothing freed twice: 300 fresh sockets all get distinct slots */
    for (i = 0; i < 300; i++) {
        hs[i] = mksock(LX_AF_INET, LX_SOCK_DGRAM);
        CHECK(hs[i] != 0 && seen[(unsigned)hs[i] - 1] == 0);
        if (hs[i])
            seen[(unsigned)hs[i] - 1] = 1;
    }
    for (i = 0; i < 300; i++)
        CHECK(hs[i] && do_close(hs[i]) == 0);
    lkl_net_stats(&s1);
    CHECK(s1.sockets_live == s0.sockets_live && fds_live == fds0);
    CHECK(net_test_queued_calls() == 0);
}

/* The per-stripe counters add up exactly. */
struct hot_args {
    unsigned long h;
    int calls;
};

static void *hot_thread(void *p)
{
    struct hot_args *a = p;
    int i;

    for (i = 0; i < a->calls; i++)
        (void)do_poll(a->h, LKL_HOST_SOCKET_READABLE);
    return NULL;
}

static void test_hot_counters(void)
{
    struct hot_args args[4];
    pthread_t th[4];
    struct lkl_net_stats s0, s1;
    unsigned long rx = mksock(LX_AF_INET, LX_SOCK_DGRAM), tx = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    unsigned char a[16], b[16];
    int i;

    gaddr4(a, 15004, 127, 0, 0, 1);
    CHECK(rx && tx && do_bind(rx, a, 16) == 0);
    for (i = 0; i < 4; i++) {
        args[i].h = mksock(LX_AF_INET, LX_SOCK_DGRAM);
        args[i].calls = 2500;
    }
    lkl_net_stats(&s0);
    for (i = 0; i < 4; i++)
        pthread_create(&th[i], NULL, hot_thread, &args[i]);
    for (i = 0; i < 4; i++)
        pthread_join(th[i], NULL);
    for (i = 0; i < 10; i++)
        CHECK(do_send(tx, "0123456789", 10, a) == 10);
    for (i = 0; i < 10; i++)
        CHECK(do_recv(rx, b, sizeof(b), 0, NULL, NULL, NULL) == 10);
    CHECK(do_recv(rx, b, sizeof(b), 0, NULL, NULL, NULL) == -LX_EAGAIN);
    lkl_net_stats(&s1);
    CHECK(s1.calls - s0.calls == 4 * 2500 + 10 + 11);
    CHECK(s1.sent_bytes - s0.sent_bytes == 100 && s1.received_bytes - s0.received_bytes == 100);
    CHECK(s1.errors - s0.errors == 1);                                      /* the EAGAIN */
    for (i = 0; i < 4; i++)
        CHECK(do_close(args[i].h) == 0);
    CHECK(do_close(rx) == 0 && do_close(tx) == 0);
}

/* Bound-address lookups go through a port hash: colliding ports, unlink from head / middle / tail, re-bind, the native (reply) side with a guest port the host cannot give. */
static unsigned test_bucket(unsigned port)
{
    return ((port & 255u) ^ ((port >> 8) * 7u)) & 255u;
}

static void test_udp_hash(void)
{
    unsigned long s[3], cl, n53, n54;
    unsigned ports[3], p;
    unsigned char a[16], from[28], buf[16];
    unsigned flen;
    int i, j, found;

    ports[0] = 31000;
    for (p = 31001, found = 1; found < 3 && p < 40000; p++)
        if (test_bucket(p) == test_bucket(ports[0]))
            ports[found++] = p;
    CHECK(found == 3);
    cl = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    for (i = 0; i < 3; i++) {
        s[i] = mksock(LX_AF_INET, LX_SOCK_DGRAM);
        gaddr4(a, ports[i], 127, 0, 0, 1);
        CHECK(s[i] && do_bind(s[i], a, 16) == 0);
    }
    for (i = 0; i < 3; i++) {                                               /* each colliding port reaches its own socket only */
        unsigned char tag = (unsigned char)('A' + i);

        gaddr4(a, ports[i], 127, 0, 0, 1);
        CHECK(do_send(cl, &tag, 1, a) == 1);
        for (j = 0; j < 3; j++) {
            int n = do_recv(s[j], buf, sizeof(buf), 0, NULL, NULL, NULL);

            if (j == i)
                CHECK(n == 1 && buf[0] == tag);
            else
                CHECK(n == -LX_EAGAIN);
        }
    }
    CHECK(do_close(s[1]) == 0);                                             /* the middle of the chain (inserted second) */
    for (i = 0; i < 3; i += 2) {
        gaddr4(a, ports[i], 127, 0, 0, 1);
        CHECK(do_send(cl, "q", 1, a) == 1 && do_recv(s[i], buf, sizeof(buf), 0, NULL, NULL, NULL) == 1);
    }
    gaddr4(a, ports[1], 127, 0, 0, 1);
    CHECK(do_send(cl, "q", 1, a) == 1);                                     /* nobody is bound there now: dropped like UDP */
    CHECK(do_close(s[2]) == 0);                                             /* the head */
    gaddr4(a, ports[0], 127, 0, 0, 1);
    CHECK(do_send(cl, "q", 1, a) == 1 && do_recv(s[0], buf, sizeof(buf), 0, NULL, NULL, NULL) == 1);
    s[1] = mksock(LX_AF_INET, LX_SOCK_DGRAM);                               /* re-bound after its unlink */
    gaddr4(a, ports[1], 127, 0, 0, 1);
    CHECK(s[1] && do_bind(s[1], a, 16) == 0);
    CHECK(do_send(cl, "r", 1, a) == 1 && do_recv(s[1], buf, sizeof(buf), 0, NULL, NULL, NULL) == 1 && buf[0] == 'r');
    CHECK(do_close(s[0]) == 0);                                             /* the tail */
    CHECK(do_send(cl, "r", 1, a) == 1 && do_recv(s[1], buf, sizeof(buf), 0, NULL, NULL, NULL) == 1);
    CHECK(do_close(s[1]) == 0);

    /* guest ports below 1024 on loopback get an ephemeral native port: the destination lookup is by guest port, the source lookup by native port */
    n53 = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    n54 = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    gaddr4(a, 53, 127, 0, 0, 1);
    CHECK(do_bind(n53, a, 16) == 0);
    gaddr4(a, 54, 127, 0, 0, 1);
    CHECK(do_bind(n54, a, 16) == 0);
    gaddr4(a, 54, 127, 0, 0, 1);
    CHECK(do_send(cl, "x", 1, a) == 1);
    CHECK(do_recv(n53, buf, sizeof(buf), 0, NULL, NULL, NULL) == -LX_EAGAIN && do_recv(n54, buf, sizeof(buf), 0, NULL, NULL, NULL) == 1);
    gaddr4(a, 53, 127, 0, 0, 1);
    CHECK(do_send(n54, "y", 1, a) == 1);                                    /* from guest port 54 to guest port 53 */
    flen = sizeof(from);
    CHECK(do_recv(n53, buf, sizeof(buf), 0, from, &flen, NULL) == 1 && flen == 16 && from[2] == 0 && from[3] == 54);
    CHECK(do_close(n53) == 0 && do_close(n54) == 0 && do_close(cl) == 0);
}

/* A connected datagram socket sending to its own peer's address is an ordinary connected send on the caller's thread; another destination keeps the reconnect around the send. */
static void test_dgram_peer_direct(void)
{
    unsigned long c = mksock(LX_AF_INET, LX_SOCK_DGRAM), p1 = mksock(LX_AF_INET, LX_SOCK_DGRAM), p2 = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    unsigned char a1[16], a2[16], buf[16];
    unsigned before;

    gaddr4(a1, 15101, 127, 0, 0, 1);
    gaddr4(a2, 15102, 127, 0, 0, 1);
    CHECK(c && p1 && p2 && do_bind(p1, a1, 16) == 0 && do_bind(p2, a2, 16) == 0 && do_connect(c, a1) == 0);
    before = net_test_direct_count(LKL_HOST_SOCKET_SENDMSG);
    CHECK(do_send(c, "a", 1, a1) == 1);                                     /* the peer itself */
    CHECK(net_test_direct_count(LKL_HOST_SOCKET_SENDMSG) == before + 1);
    CHECK(do_recv(p1, buf, sizeof(buf), 0, NULL, NULL, NULL) == 1 && buf[0] == 'a');
    CHECK(do_send(c, "b", 1, a2) == 1);                                     /* another destination: reconnect on a worker */
    CHECK(net_test_direct_count(LKL_HOST_SOCKET_SENDMSG) == before + 1);
    CHECK(do_recv(p2, buf, sizeof(buf), 0, NULL, NULL, NULL) == 1 && buf[0] == 'b');
    CHECK(do_recv(p1, buf, sizeof(buf), 0, NULL, NULL, NULL) == -LX_EAGAIN);
    CHECK(do_send(c, "c", 1, NULL) == 1);                                   /* the peer was restored */
    CHECK(net_test_direct_count(LKL_HOST_SOCKET_SENDMSG) == before + 2);
    CHECK(do_recv(p1, buf, sizeof(buf), 0, NULL, NULL, NULL) == 1 && buf[0] == 'c');
    CHECK(do_close(c) == 0 && do_close(p1) == 0 && do_close(p2) == 0);
}

/* Idle workers sleep without a timer.  Every wake source still reaches them: a call, STOP, and DEAD (which must end the sleep of every worker by itself). */
static void test_idle_workers_untimed(void)
{
    long long t0;
    unsigned w0;
    unsigned long h;
    int i;

    CHECK(lkl_net_init(NULL) == 0);
    usleep(100000);                                                         /* the workers have settled in their idle wait */
    w0 = net_test_idle_wake_count();
    usleep(450000);                                                         /* a 100 ms timed wait woke each of the 4 workers ~4 times in this window */
    CHECK(net_test_idle_wake_count() == w0);
    h = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    t0 = now_ns();
    CHECK(h != 0 && do_close(h) == 0);                                      /* a queued call wakes a worker at once */
    CHECK(now_ns() - t0 < 200000000ll);
    lkl_host_dead_nounwind(LKL_HOST_DEAD_HALT);
    for (i = 0; i < 500 && !net_test_dead_all_workers_seen(); i++)
        usleep(1000);
    CHECK(net_test_dead_all_workers_seen());                                /* DEAD itself woke every idle worker */
    CHECK(lkl_net_fini() == 0);
    lkl_host_dead_clear();
    CHECK(lkl_net_init(NULL) == 0);
    usleep(100000);
    t0 = now_ns();
    CHECK(lkl_net_fini() == 0);                                             /* STOP kicks every worker: no timer to wait for */
    CHECK(now_ns() - t0 < 300000000ll);
    CHECK(fds_live == 0 && fsocks_live == 0 && upcalls_set == 0);
}

/* CORE_NET_BENCH=1: micro-benchmark of the call paths on the mock socket layer (ns per call, aggregate polls per second); prints one JSON line and exits.  Not a check. */
static double bench_now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e9 + ts.tv_nsec;
}
struct bench_thr { unsigned long h; int n; };
static void *bench_poll_thread(void *p)
{
    struct bench_thr *b = p;

    for (int i = 0; i < b->n; i++)
        (void)do_poll(b->h, LKL_HOST_SOCKET_READABLE | LKL_HOST_SOCKET_WRITABLE);
    return NULL;
}
static void run_bench(void)
{
    unsigned long srv = mksock(LX_AF_INET, LX_SOCK_STREAM), c1 = mksock(LX_AF_INET, LX_SOCK_STREAM), a1, u1 = mksock(LX_AF_INET, LX_SOCK_DGRAM), u2 = mksock(LX_AF_INET, LX_SOCK_DGRAM);
    unsigned char ga[16], ua[16], buf[64];
    struct lkl_host_socket_request r;
    double t0, t_poll, t_lpoll, t_sr, t_mt;
    int e, i, n = 200000, nt = 8;
    struct bench_thr bt[8];
    pthread_t th[8];

    gaddr4(ga, 8300, 0, 0, 0, 0);
    do_bind(srv, ga, 16);
    r = (struct lkl_host_socket_request){ .handle = srv, .backlog = 8 };
    call(LKL_HOST_SOCKET_LISTEN, &r);
    gaddr4(ga, 8300, 127, 0, 0, 1);
    do_connect(c1, ga);
    do_poll(srv, LKL_HOST_SOCKET_READABLE);
    a1 = do_accept(srv, &e);
    do_poll(c1, LKL_HOST_SOCKET_WRITABLE);
    gaddr4(ua, 15300, 127, 0, 0, 1);
    do_bind(u1, ua, 16);
    for (i = 0; i < 2000; i++)
        do_poll(a1, LKL_HOST_SOCKET_READABLE | LKL_HOST_SOCKET_WRITABLE);
    t0 = bench_now();
    for (i = 0; i < n; i++)
        do_poll(a1, LKL_HOST_SOCKET_READABLE | LKL_HOST_SOCKET_WRITABLE);
    t_poll = (bench_now() - t0) / n;
    t0 = bench_now();
    for (i = 0; i < n / 4; i++)
        do_poll(srv, LKL_HOST_SOCKET_READABLE);
    t_lpoll = (bench_now() - t0) / (n / 4);
    t0 = bench_now();
    for (i = 0; i < n / 4; i++) {
        do_send(u2, "x", 1, ua);
        do_recv(u1, buf, sizeof(buf), 0, NULL, NULL, NULL);
    }
    t_sr = (bench_now() - t0) / (n / 4);
    for (i = 0; i < nt; i++) {
        bt[i].h = mksock(LX_AF_INET, LX_SOCK_DGRAM);
        bt[i].n = n;
    }
    t0 = bench_now();
    for (i = 0; i < nt; i++)
        pthread_create(&th[i], NULL, bench_poll_thread, &bt[i]);
    for (i = 0; i < nt; i++)
        pthread_join(th[i], NULL);
    t_mt = (double)nt * n / ((bench_now() - t0) / 1e9);
    printf("{\"bench\":\"core_net\",\"poll_ns\":%.0f,\"listener_poll_ns\":%.0f,\"send_recv_pair_ns\":%.0f,\"poll_8thr_per_s\":%.0f}\n", t_poll, t_lpoll, t_sr, t_mt);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    struct lkl_host_cfg cfg = { 0, 0, 0, 0 };
    struct lkl_net_stats st;
    struct lkl_host_socket_request reg = { .irq = 7, .buffer = &ready_map, .length = sizeof(ready_map) };
    long live_before;
    int i;

    setup_mock();
    ki.kern_socket = (void *)m_socket; ki.kern_close = (void *)m_close; ki.kern_bindat = (void *)m_bindat;
    ki.kern_listen = (void *)m_listen; ki.kern_connectat = (void *)m_connectat; ki.kern_accept = (void *)m_accept;
    ki.kern_sendit = (void *)m_sendit; ki.sosend = (void *)m_sosend; ki.soreceive = (void *)m_soreceive; ki.m_freem = (void *)m_m_freem; ki.sopoll = (void *)m_sopoll;
    ki.soupcall_set = (void *)m_soupcall_set; ki.soupcall_clear = (void *)m_soupcall_clear;
    ki.solisten_upcall_set = (void *)m_solisten_upcall_set;
    kabi.k_SO_RCV = 0; kabi.k_SO_SND = 1;
    kabi.socket_so_rcv = offsetof(struct fsock, rcv);
    kabi.socket_so_snd = offsetof(struct fsock, snd);
    kabi.socket_so_error = offsetof(struct fsock, so_error);
    kabi.socket_so_state = offsetof(struct fsock, so_state);
    kabi.socket_so_oobmark = offsetof(struct fsock, so_oobmark);
    kabi.socket_so_rerror = LKL_KABI_ABSENT;
    kabi.sockbuf_sb_state = offsetof(struct m_sockbuf, state);
    kabi.sockbuf_sb_flags = offsetof(struct m_sockbuf, flags);
    kabi.sockbuf_sb_acc = offsetof(struct m_sockbuf, acc);
    kabi.sockbuf_sb_ccc = offsetof(struct m_sockbuf, ccc);
    kabi.sockbuf_sb_mbcnt = offsetof(struct m_sockbuf, mbcnt);
    kabi.sockbuf_sb_hiwat = offsetof(struct m_sockbuf, hiwat);
    kabi.sockbuf_sb_lowat = offsetof(struct m_sockbuf, lowat);
    kabi.sockbuf_sb_mbmax = offsetof(struct m_sockbuf, mbmax);
    ki.fget = (void *)m_fget; ki.fdrop = (void *)m_fdrop; ki.kern_setsockopt = (void *)m_setsockopt;
    ki.kern_getsockopt = (void *)m_getsockopt; ki.kern_shutdown = (void *)m_shutdown;
    ki.kern_getsockname = (void *)m_getsockname; ki.kern_getpeername = (void *)m_getpeername;
    ki.kern_ioctl = (void *)m_ioctl; ki.free_soname = m_free_soname;
    ki.so_setsockopt = (void *)m_so_setsockopt; ki.so_getsockopt = (void *)m_so_getsockopt;
    ki.so_shutdown = (void *)m_so_shutdown; ki.so_sockaddr = (void *)m_so_sockaddr;
    kabi.thread_td_retval = offsetof(struct mock_td, retval);
    kabi.thread_td_ucred = offsetof(struct mock_td, ucred);
    kabi.file_f_data = 0;
    kabi.uio_uio_iov = offsetof(struct muio, iov); kabi.uio_uio_iovcnt = offsetof(struct muio, iovcnt);
    kabi.uio_uio_offset = offsetof(struct muio, offset); kabi.uio_uio_resid = offsetof(struct muio, resid);
    kabi.uio_uio_segflg = offsetof(struct muio, segflg); kabi.uio_uio_rw = offsetof(struct muio, rw);
    kabi.uio_uio_td = offsetof(struct muio, td);
    kabi.mbuf_m_next = offsetof(struct mmbuf, next); kabi.mbuf_m_data = offsetof(struct mmbuf, data); kabi.mbuf_m_len = offsetof(struct mmbuf, len);
    kabi.sizeof_uio = sizeof(struct muio); kabi.sizeof_msghdr = 48; kabi.sizeof_iovec = 16;
    kabi.sizeof_sockaddr_in = 16; kabi.sizeof_sockaddr_in6 = 28; kabi.sizeof_sockaddr_storage = 128;
    lkl_core_imports = ki;
    lkl_core_kabi = kabi;
    if (argc == 2 && strcmp(argv[1], "k1_native_recv_halt") == 0) {
        CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
        CHECK(lkl_host_irq_configure(4) == 0);
        test_k1_native_recv_halt();
        printf("{\"test\":\"k1_native_recv_halt\",\"checks\":%d,\"failures\":%d}\n", g_checks, g_fail);
        fflush(stdout);
        _exit(g_fail ? 1 : 0);
    }

    if (argc == 3 && strcmp(argv[1], "finding") == 0) {       /* one finding's test alone: tests/core_net_host NAME */
        CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
        CHECK(lkl_host_irq_configure(4) == 0);
        real_sem_alloc = lkl_core_host_ops.sem_alloc;
        lkl_core_host_ops.sem_alloc = count_sem_alloc;
        CHECK(lkl_net_init(NULL) == 0);
        CHECK(lkl_net_host_socket(NULL, LKL_HOST_SOCKET_REGISTER_IRQ, &reg) == 0);
        real_mem_alloc = lkl_core_host_ops.mem_alloc;
        lkl_core_host_ops.mem_alloc = watch_alloc;
        for (i = 0; i < (int)(sizeof(findings) / sizeof(findings[0])); i++)
            if (strcmp(findings[i].name, argv[2]) == 0)
                findings[i].run();
        printf("{\"test\":\"%s\",\"checks\":%d,\"failures\":%d}\n", argv[2], g_checks, g_fail);
        fflush(stdout);
        _exit(g_fail ? 1 : 0);
    }

    test_xlate();
    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    CHECK(lkl_host_irq_configure(4) == 0);
    CHECK(lkl_host_irq_pump_count() == 4);
    real_sem_alloc = lkl_core_host_ops.sem_alloc;
    lkl_core_host_ops.sem_alloc = count_sem_alloc;
    live_before = MOCK_LIVE();
    CHECK(lkl_net_host_socket(NULL, LKL_HOST_SOCKET_CREATE, &reg) == -LX_EAFNOSUPPORT);      /* not initialised: no network */
    CHECK(lkl_net_init(NULL) == 0);
    CHECK(lkl_net_init(NULL) == LKL_EALREADY);
    CHECK(lkl_net_host_socket(NULL, LKL_HOST_SOCKET_REGISTER_IRQ, &reg) == 0);
    if (getenv("CORE_NET_BENCH")) {
        run_bench();
        _exit(0);
    }
    test_irq_source_routing();
    CHECK(lkl_core_host_ops.thread_self != NULL);
    test_stream();
    test_adopt();
    test_cached_completion_sem();
    test_bind_ports();
    test_tcp_user_timeout();
    test_poll_emul();
    test_poll_before_connect();
    test_dgram();
    test_sockopt_parity();
    test_unreachable_fails_fast();
    test_v4mapped_dual_stack();
    test_concurrent();
    test_strand_pool();
    test_socket_isolation();
    test_ready_slots();
    test_socket_capacity();
    test_post_mask_and_direct_poll();
    test_irq_arm();
    test_irq_arm_no_lost_wakeup();
    test_strand_churn();
    test_hot_counters();
    test_udp_hash();
    test_dgram_peer_direct();
    test_findings();
    lkl_net_stats(&st);
    CHECK(st.sockets_live == 0 && st.upcalls_armed == 0 && __atomic_load_n(&upcalls_set, __ATOMIC_RELAXED) == 0);
    CHECK(fsocks_live == 0 && fds_live == 0);

    /* sockets left open at fini are closed by the lkl-net thread; re-init works */
    {
        unsigned long left = mksock(LX_AF_INET, LX_SOCK_STREAM);

        CHECK(left != 0 && fds_live == 1);
    }
    CHECK(lkl_net_fini() == 0);
    CHECK(fds_live == 0 && fsocks_live == 0 && upcalls_set == 0);
    CHECK(lkl_net_host_socket(NULL, LKL_HOST_SOCKET_CREATE, &reg) == -LX_EAFNOSUPPORT);
    test_admission_fini_race();
    CHECK(lkl_net_init(NULL) == 0);                              /* a fresh table: its second block is not allocated yet */
    test_table_alloc_unlocked();
    CHECK(lkl_net_fini() == 0);
    test_dead_queued_and_running();
    test_dead_direct_inflight();
    test_k1_native_recv_halt();
    test_idle_workers_untimed();


    /* HALT with live processes flags the core DEAD (lkl_host_dead_nounwind) BEFORE lkl_net_fini.  The idle lkl-net thread is asleep in a host wait that
     * DEAD wakes and unwinds; it must still close every socket it owns (the descriptors live in ITS process: nobody else can close them), clear their
     * upcalls (a socket still draining TCP after the module is unloaded would call a freed function) and exit, so fini can free the table.
     * A connected socket and a listener, both with armed upcalls. */
    CHECK(lkl_net_init((const unsigned char[4]){ 192, 168, 7, 9 }) == 0);
    {
        unsigned long a = mksock(LX_AF_INET, LX_SOCK_STREAM), b = mksock(LX_AF_INET, LX_SOCK_DGRAM);

        CHECK(a != 0 && b != 0 && fds_live == 2);
        usleep(150000);                                          /* the lkl-net thread is idle in its wait */
        lkl_host_dead_nounwind(LKL_HOST_DEAD_HALT);
        usleep(200000);                                          /* the lkl-net thread has been woken by DEAD and has run its course */
        CHECK(lkl_net_fini() == 0);
        CHECK(fds_live == 0 && fsocks_live == 0);                /* every native socket was closed ... */
        CHECK(upcalls_set == 0);                                 /* ... after its upcalls were cleared (none left pointing into the blob) */
        lkl_host_dead_clear();
    }

    /* fail closed: if the lkl-net thread is gone and a native socket (hence an armed upcall) remains, fini must REFUSE and stay up, repeatedly, and say so:
     * the unload gate counts sockets_live + upcalls_armed while the layer is up, so the module cannot be freed under a live upcall. */
    CHECK(lkl_net_init((const unsigned char[4]){ 192, 168, 7, 9 }) == 0);
    {
        unsigned long leak = mksock(LX_AF_INET, LX_SOCK_STREAM);
        struct lkl_net_stats st2;
        int i;

        CHECK(leak != 0 && fds_live == 1);
        net_test_skip_close_all = 1;
        for (i = 0; i < 3; i++)
            CHECK(lkl_net_fini() == LKL_EBUSY);                  /* idempotent: the join happens once, every retry re-checks */
        net_test_skip_close_all = 0;
        lkl_net_stats(&st2);
        CHECK(st2.sockets_live == 1 && st2.upcalls_armed == 2);  /* still reported, so the lifecycle counters keep the unload refused */
        CHECK(lkl_net_host_socket(NULL, LKL_HOST_SOCKET_CREATE, &reg) == -LX_EAFNOSUPPORT);   /* no new requests while stopping */
        net_test_abandon();                                      /* test cleanup only: free the stuck layer, then release the mock's leaked socket */
        for (i = 3; i < MAXFD; i++)
            if (fdt[i]) { struct ffile *lf = fdt[i]; m_soupcall_clear(lf->so, 0); m_soupcall_clear(lf->so, 1); (void)m_close(NULL, i); m_fdrop(lf, NULL); }
        CHECK(fds_live == 0 && fsocks_live == 0 && upcalls_set == 0);
    }

    CHECK(lkl_net_init((const unsigned char[4]){ 192, 168, 7, 9 }) == 0);
    {   /* BOOT's guest address (not the default seed's) is what a non-loopback sender's datagram reports as its local address */
        unsigned long w = mksock(LX_AF_INET, LX_SOCK_DGRAM), p = mksock(LX_AF_INET, LX_SOCK_DGRAM);
        unsigned char gw[16], gp[16], dstw[16], loc[32], b2[16];
        unsigned llen = sizeof(loc);

        gaddr4(gw, 6000, 0, 0, 0, 0); gaddr4(gp, 777, 192, 168, 7, 9); gaddr4(dstw, 6000, 127, 0, 0, 1);
        g_force_src[0] = 1; g_force_src[1] = 1; g_force_src[2] = 1; g_force_src[3] = 1;          /* an external sender */
        CHECK(w && p && do_bind(w, gw, 16) == 0 && do_bind(p, gp, 16) == 0 && do_send(p, "y", 1, dstw) == 1);
        g_force_src[0] = 0;
        memset(loc, 0xaa, sizeof(loc));
        CHECK(do_recv_local(w, b2, sizeof(b2), loc, &llen) == 1 && llen == 16 && loc[0] == LX_AF_INET && loc[2] == (6000 >> 8) &&
              loc[3] == (6000 & 255) && loc[4] == 192 && loc[5] == 168 && loc[6] == 7 && loc[7] == 9);
        {   /* with the FreeBSD destination available: a real host address wins over BOOT's; an unspecified one falls back to BOOT's */
            g_ctl_on = 1;
            g_ctl_dst[0] = 172; g_ctl_dst[1] = 16; g_ctl_dst[2] = 5; g_ctl_dst[3] = 5;
            g_force_src[0] = 1; g_force_src[1] = 1; g_force_src[2] = 1; g_force_src[3] = 1;
            CHECK(do_send(p, "z", 1, dstw) == 1);
            llen = sizeof(loc); memset(loc, 0xaa, sizeof(loc));
            CHECK(do_recv_local(w, b2, sizeof(b2), loc, &llen) == 1 && llen == 16 && loc[4] == 172 && loc[5] == 16 && loc[6] == 5 && loc[7] == 5);
            g_ctl_dst[0] = g_ctl_dst[1] = g_ctl_dst[2] = g_ctl_dst[3] = 0;
            CHECK(do_send(p, "z", 1, dstw) == 1);
            llen = sizeof(loc); memset(loc, 0xaa, sizeof(loc));
            CHECK(do_recv_local(w, b2, sizeof(b2), loc, &llen) == 1 && llen == 16 && loc[4] == 192 && loc[5] == 168 && loc[6] == 7 && loc[7] == 9);
            g_force_src[0] = 0; g_ctl_on = 0;
            CHECK(g_mbufs_live == 0);
        }
        CHECK(do_close(w) == 0 && do_close(p) == 0);
    }
    {
        unsigned long again = mksock(LX_AF_INET, LX_SOCK_DGRAM);

        CHECK(again != 0 && do_close(again) == 0);
    }
    CHECK(lkl_net_fini() == 0);
#if LKL_TARGET_NET_ICMP
    test_icmp();
#endif
    test_irq_pump_halt();
    for (i = 0; i < 20 && lkl_host_fini() != 0; i++)
        sleep_ms(10);
    CHECK(i < 20);
    {
        struct lkl_host_stats hs;

        lkl_host_stats(&hs);
        CHECK(hs.nkthread == 0);
    }
    {
        struct lkl_ctl_test_net_args na;

        memset(&na, 0, sizeof(na));
        na.size = sizeof(na);
        CHECK(lkl_net_selftest(&na) == 0);                      /* the in-kernel selftest, run against the fake socket layer */
        if (na.failures || na.init_err || na.fini_err)
            fprintf(stderr, "net selftest: checks=%u fail=%u line=%u phase=%u init=%x fini=%x\n", na.checks, na.failures,
                    na.first_fail_line, na.phase, na.init_err, na.fini_err);
        CHECK(na.failures == 0 && na.init_err == 0 && na.fini_err == 0 && na.phase == 4 && na.checks > 50 &&
              na.fds_open_after == 0 && na.bytes_echoed == 16 * 2 * 4096);
        CHECK(fds_live == 0 && fsocks_live == 0);
    }
    (void)live_before;
    printf("{\"test\":\"core_net_host\",\"checks\":%d,\"failures\":%d,\"exit\":%d}\n", g_checks, g_fail, g_fail ? 1 : 0);
    fflush(stdout);
    _exit(g_fail ? 1 : 0);
}
