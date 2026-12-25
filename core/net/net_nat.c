/*
 * net_nat.c - the gateway behind the guest's virtual network card.  See lkl_net.h for what it does and net_nat.h for the card.
 *
 * Threads.  Up to NAT_WORKERS kthreads, each the only one to touch its flows: a flow belongs to the worker its ports hash to, so flows need no lock and
 * a native call that sleeps (creating a socket when the host has no memory) holds up only the flows of one worker.  Work reaches a worker three ways:
 * frames the guest sent (tx list, appended on the guest's thread), sockets whose state changed (the ready stack, pushed by socket upcalls), and room for
 * frames to the guest.  Every producer moves the worker's word before it wakes it.
 *
 * Wakes.  Each one is a context switch in the guest's round trip, tens of times what the work itself takes when it ends a CPU's idle sleep.  A worker
 * that is about to sleep therefore takes the guest's interrupt itself (dev_net_irq(1)), for everything it handed over since the last one: frames,
 * acknowledgements and used transmit requests.  Only a worker with more to do wakes the interrupt thread, and both go on side by side.
 *
 * Memory.  The flow table is allocated once.  Data to the guest stays in the mbufs the host's stack received it in: the worker takes them out of the
 * socket (soreceive with an mbuf pointer), copies them into the guest's buffers, and frees them when the guest has acknowledged the bytes.  It takes no
 * more than the guest's window allows, so a slow guest leaves the data in the socket and closes the peer's window.  Data from the guest is copied once,
 * by sosend, out of the frame; the window told to the guest is the room in the socket's send buffer.
 *
 * Nothing here prints.
 */
#include <stddef.h>
#include "lkl_net.h"
#include "net_nat.h"
#include "dev_internal.h"
#include "dev_net_nic.h"
#include "lkl_kimports.h"
#include "lkl_kabi.h"
#include "lkl_host.h"
#include "lkl_mw.h"
#include "fd_acct.h"

extern struct lkl_kimports lkl_core_imports __attribute__((visibility("hidden")));
extern struct lkl_kabi lkl_core_kabi __attribute__((visibility("hidden")));

#define KI (&lkl_core_imports)
#define KB (&lkl_core_kabi)
#define OPS (&lkl_core_host_ops)

/* FreeBSD's numbers, the same on 11, 14 and the PS5. */
#define FB_AF_INET 2
#define FB_AF_INET6 28
#define FB_SOCK_STREAM 1
#define FB_SOCK_DGRAM 2
#define FB_SOCK_RAW 3
#define FB_SOCK_NONBLOCK 0x20000000
#define FB_MSG_DONTWAIT 0x80
#define FB_MSG_NOSIGNAL 0x20000
#define FB_SOL_SOCKET 0xffff
#define FB_SO_REUSEADDR 0x4
#define FB_SO_KEEPALIVE 0x8
#define FB_SO_BROADCAST 0x20
#define FB_SO_LINGER 0x80
#define FB_SO_REUSEPORT 0x200
#define FB_SO_SNDBUF 0x1001
#define FB_SO_RCVBUF 0x1002
#define FB_SO_ERROR 0x1007
#define FB_IPPROTO_IP 0
#define FB_IP_TOS 3
#define FB_IP_TTL 4
#define FB_IP_RECVDSTADDR 7
#define FB_IP_MULTICAST_LOOP 11
#define FB_IP_ADD_MEMBERSHIP 12
#define FB_IP_DROP_MEMBERSHIP 13
#define FB_IPPROTO_IPV6 41
#define FB_IPV6_V6ONLY 27
#define FB_IPV6_UNICAST_HOPS 4
#define FB_IPPROTO_TCP 6
#define FB_TCP_NODELAY 1
#define FB_TCP_KEEPIDLE 256
#define FB_TCP_KEEPINTVL 512
#define FB_TCP_KEEPCNT 1024
#define FB_FIONSPACE 0x40046676UL
#define FB_EWOULDBLOCK 35
#define FB_EINPROGRESS 36
#define FB_EMSGSIZE 40
#define FB_EADDRINUSE 48
#define FB_ENETDOWN 50
#define FB_ENETUNREACH 51
#define FB_EHOSTDOWN 64
#define FB_EHOSTUNREACH 65
#define FB_AT_FDCWD (-100)
#define FB_SS_ISCONNECTED 0x2u
#define UIOSEG_SYS 1
#define UIO_RD 0
#define UIO_WR 1

#define P_ICMP 1u
#define P_IGMP 2u
#define P_TCP 6u
#define P_UDP 17u
#define P_FRAG6 44u
#define P_ICMP6 58u

#define NAT_FLOWS LKL_NET_FLOWS
#define NAT_BUCKETS 1024u                        /* of one worker's flow hash */
#define NAT_WORKERS 4u
#define NAT_IOV 192u                             /* pieces of one datagram the guest sent (45 fragments of a few descriptors each) */
#define NAT_HEAD 192u                            /* the headers of a frame, read ahead of its payload */
#define NAT_FRAGS 4u                             /* datagrams being put together at a time */
#define NAT_FRAG_NS 1000000000ull
#define NAT_GROUPS 32u                           /* multicast groups the guest has joined */
#define NAT_HOLD (512u << 10)                    /* bytes of one connection sent to the guest and not acknowledged */
#define NAT_HOLD_TIGHT (64u << 10)               /* ... once all of them together hold NAT_HOLD_ALL */
#define NAT_HOLD_ALL (16ull << 20)
#define NAT_TURN (256u << 10)                    /* bytes one connection may move before the next one's turn */
#define NAT_UDP_TURN 32u
#define NAT_UDP_BUF 212992                       /* Linux's net.core.rmem_default */
#define NAT_UDP_WIDE 64u                         /* sockets that may have the wide receive buffer */
#define NAT_UDP_WIDE_BUF (1 << 20)
#define NAT_MSS4 1460u
#define NAT_MSS6 1440u
#define NAT_GSO 65000u                           /* payload of one frame to the guest */
#define NAT_WSCALE 7u
#define SEC 1000000000ull
#define NAT_RTO_NS 200000000ull
#define NAT_RTO_MAX_NS (10 * SEC)
#define NAT_PROBE_NS 25000000ull                 /* first wait before data goes into a shut window, doubled each time up to NAT_PERSIST_NS */
#define NAT_PERSIST_NS (5 * SEC)
#define NAT_TRIES 10u                            /* unanswered retransmissions, or probes, before a connection is given up */
#define NAT_IDLE_NS (600 * SEC)                  /* a silent connection's guest side is asked whether it still exists */
#define NAT_UDP_ONEWAY_NS (30 * SEC)
#define NAT_UDP_NS (180 * SEC)
#define NAT_UDP_DNS_NS (10 * SEC)
#define NAT_PORT_RETRY_NS (5 * SEC)              /* a port the host refused is asked for again this often */
#define NAT_RAW_RETRY_NS (30 * SEC)
#define NAT_V6_CHECK_NS (60 * SEC)
#define NAT_RA_NS (300 * SEC)
#define NAT_ECHOES 64u
#define NAT_ECHO_NS (10 * SEC)
#define NAT_FOREVER 0xffffffffu

struct fb_iovec { void *base; unsigned long len; };
_Static_assert(sizeof(struct fb_iovec) == sizeof(struct dev_iovec), "one iovec layout");

enum { F_FREE, F_TCP, F_UDP, F_LISTEN, F_RAW };
enum { T_CONNECTING,                             /* the guest's SYN is here, the host is connecting */
       T_SYN_RCVD,                               /* our SYN-ACK is with the guest */
       T_SYN_SENT,                               /* an accepted connection: our SYN is with the guest */
       T_OPEN };

#define EV_RCV 1u
#define EV_SND 2u
#define EV_NEW 4u                                /* handed over by another thread */
#define EV_QUEUED 8u                             /* on the ready stack */

struct nat_flow {
    /* read by the upcalls */
    lkl_u32 events;
    lkl_u16 ready_next;                          /* 1-based, as every link here */
    lkl_u8 kind, worker;
    lkl_u32 want_snd;                            /* TCP: the guest's window waits for room in the send buffer */
    /* the owner's alone */
    lkl_u16 hash_next, touch_next;
    lkl_u8 v6, state, dead, touched;
    lkl_u8 armed;                                /* upcalls set: 1 a socket's two, 2 a listener's */
    lkl_u8 ga[16], ra[16];                       /* the guest's and the remote address as the guest sees them; IPv4 in the first four bytes */
    lkl_u16 gp, rp;                              /* host order */
    int fd;
    void *fp, *so;
    lkl_u64 due, last;
    union {
        struct {
            void *chain, *tail, *cur;            /* mbufs from snd_una on; the one the next byte to send is in (NULL: none) */
            lkl_u32 chain_off, cur_off, held;
            lkl_u32 snd_una, snd_nxt, snd_max, snd_wnd;
            lkl_u32 rcv_nxt, rcv_adv;            /* rcv_adv: the end of the window the guest was told */
            lkl_u16 mss;
            lkl_u8 guest_scale, scaled, tries, dups, tos;
            lkl_u8 need_ack, eof, fin_sent, fin_acked, guest_fin, probe;
        } t;
        struct {
            lkl_u32 joined;                      /* bit per N.group this socket is a member of */
            lkl_u16 host_port;
            lkl_u8 mirror;                       /* the guest listens on the port: kept, and bound to the same port of the host */
            lkl_u8 replied, ttl, tos, dns;
        } u;
    };
};

struct nat_pkt {
    struct dev_vreq *req;
    lkl_u8 h[NAT_HEAD];                          /* the frame from its Ethernet header on */
    lkl_u32 hn, l3, l4, end;                     /* end: of the transport header in h, where the payload starts */
    lkl_u32 len;                                 /* payload bytes */
    lkl_u8 v6, proto, ttl, tos;
    const lkl_u8 *src, *dst;
    lkl_u32 iovcnt;
};

struct nat_worker {
    /* the producers' side */
    lkl_u32 word, asleep, ports_dirty, groups_dirty;
    lkl_u32 starved;                             /* bytes of guest buffers the next frame waits for */
    lkl_u32 ready;
    void *lock;                                  /* the tx list */
    struct dev_vreq *tx_head, *tx_tail;
    lkl_u32 busy;                                /* requests taken off the list and not given back yet */
    lkl_thread_t tid;
    /* the thread's own */
    lkl_u32 index;
    int irq;                                     /* the guest is owed an interrupt */
    lkl_u64 now, due;
    lkl_u16 bucket[NAT_BUCKETS];
    lkl_u16 touch_head, touch_tail;
    lkl_u16 ip_id;
    struct nat_rx rx;
    struct nat_pkt pkt;
    struct dev_iovec iov[NAT_IOV];
    lkl_u8 small[1600];                          /* a frame built whole: ARP, DHCP, ICMP */
    lkl_u8 whole[1600];                          /* worker 0: such a frame from the guest */
};

struct nat_frag {
    struct dev_vreq *head, *tail;                /* linked through req->priv; NULL: free */
    lkl_u8 key[32];
    lkl_u32 id, end, count;
    lkl_u8 v6, proto;
    lkl_u64 due;
};

struct nat_echo { lkl_u8 used, dst[4], ga[4], idseq[4]; lkl_u64 due; };

static struct {
    lkl_u32 up, stop, nworkers, active;
    lkl_u32 upcalls;                             /* armed socket upcalls (the unload gate) */
    int merge;                                   /* the guest's unanswered loopback connections reach the host's loopback */
    struct nat_flow *flow;                       /* [NAT_FLOWS] */
    void *lock;                                  /* the free list and the groups */
    lkl_u16 free;
    lkl_u64 held;                                /* bytes in every connection's chain */
    void *frag_lock;
    lkl_u32 frags;
    struct nat_frag frag[NAT_FRAGS];
    lkl_u64 want[2][1024], have[2][1024];        /* ports the guest listens on, and the ones the host does for it: TCP, UDP */
    struct { lkl_u8 addr[4]; lkl_u32 wanted, users; } group[NAT_GROUPS];
    struct lkl_nic_cfg nic;                      /* worker 0's, but for v6_up */
    lkl_u8 guest6[16];                           /* the guest's global IPv6 address, learned from what it sends */
    lkl_u32 guest6_known;
    /* worker 0's */
    lkl_u16 raw;                                 /* the raw ICMP socket's flow */
    lkl_u64 raw_retry, v6_due, ra_due;
    lkl_u32 ra_sent;
    struct nat_echo echo[NAT_ECHOES];
    struct lkl_net_stats st;
    struct nat_worker w[NAT_WORKERS];
} N;

#define LD(p) __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define ST(p, v) __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
#define STAT(f, n) __atomic_add_fetch(&N.st.f, (n), __ATOMIC_RELAXED)
#define SB_LD(p) __atomic_load_n((const lkl_u32 *)(p), __ATOMIC_RELAXED)

/* ---- bytes ------------------------------------------------------------------------------------------- */

static inline void
bytes_copy(void *d, const void *s, unsigned long n)
{
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
}

static inline void
bytes_zero(void *d, unsigned long n)
{
    __asm__ volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(0) : "memory");
}

static int
same(const void *a, const void *b, unsigned long n)
{
    const lkl_u8 *x = a, *y = b;

    while (n--)
        if (*x++ != *y++)
            return 0;
    return 1;
}

static lkl_u32 get16(const lkl_u8 *p) { return (lkl_u32)p[0] << 8 | p[1]; }
static lkl_u32 get32(const lkl_u8 *p) { return (lkl_u32)p[0] << 24 | (lkl_u32)p[1] << 16 | (lkl_u32)p[2] << 8 | p[3]; }
static void put16(lkl_u8 *p, lkl_u32 v) { p[0] = (lkl_u8)(v >> 8); p[1] = (lkl_u8)v; }
static void put32(lkl_u8 *p, lkl_u32 v) { p[0] = (lkl_u8)(v >> 24); p[1] = (lkl_u8)(v >> 16); p[2] = (lkl_u8)(v >> 8); p[3] = (lkl_u8)v; }
static lkl_u32 min32(lkl_u32 a, lkl_u32 b) { return a < b ? a : b; }

/* ---- wakes ------------------------------------------------------------------------------------------- */

/* Dekker with nat_main: the word moves, then `asleep` is read; the worker sets `asleep`, then its wait reads the word. */
static void
kick(struct nat_worker *w)
{
    __atomic_add_fetch(&w->word, 1, __ATOMIC_SEQ_CST);
    if (LD(&w->asleep))
        lkl_host_wake(&w->word);
}

static lkl_u16
flow_index(const struct nat_flow *f)
{
    return (lkl_u16)(f - N.flow + 1);
}

static struct nat_flow *
flow_at(lkl_u16 index)
{
    return index != 0 ? &N.flow[index - 1u] : NULL;
}

/* Any thread, a socket's lock may be held: never sleeps. */
static void
flow_event(struct nat_flow *f, lkl_u32 bits)
{
    struct nat_worker *w = &N.w[f->worker];
    lkl_u32 head;

    if (__atomic_fetch_or(&f->events, bits | EV_QUEUED, __ATOMIC_SEQ_CST) & EV_QUEUED)
        return;
    head = __atomic_load_n(&w->ready, __ATOMIC_RELAXED);
    do
        f->ready_next = (lkl_u16)head;
    while (!__atomic_compare_exchange_n(&w->ready, &head, (lkl_u32)flow_index(f), 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
    kick(w);
}

/* Readiness upcall: the socket buffer's lock is held. */
static int
nat_upcall(void *so, void *arg, int waitflag)
{
    struct nat_flow *f = (struct nat_flow *)((unsigned long)arg & ~1ul);

    (void)so;
    (void)waitflag;
    if (((unsigned long)arg & 1) == 0)
        flow_event(f, EV_RCV);
    else if (LD(&f->want_snd))
        flow_event(f, EV_SND);
    return 0;
}

/* ---- host sockets -------------------------------------------------------------------------------------- */

static void *
cur_td(void)
{
    return lkl_host_curthread();
}

static int
sock_setint(struct nat_flow *f, int level, int name, int value)
{
    return KI->so_setsockopt(f->so, level, name, &value, sizeof(value), cur_td());
}

static void
sock_arm(struct nat_flow *f)
{
    KI->soupcall_set(f->so, KB->k_SO_RCV, nat_upcall, f);
    KI->soupcall_set(f->so, KB->k_SO_SND, nat_upcall, (char *)f + 1);
    __atomic_add_fetch(&N.upcalls, 2, __ATOMIC_RELAXED);
    f->armed = 1;
}

/* A new socket for `f`, no upcalls yet.  0 or a FreeBSD errno. */
static int
sock_open(struct nat_flow *f, int type, int protocol)
{
    void *td = cur_td();
    int e = KI->kern_socket(td, f->v6 ? FB_AF_INET6 : FB_AF_INET, type | FB_SOCK_NONBLOCK, protocol);

    if (e != 0)
        return e;
    f->fd = (int)*(volatile long *)((char *)td + KB->thread_td_retval);
    lkl_fd_acct_open(LKL_FA_SOCK);
    f->fp = NULL;
    e = KI->fget(td, f->fd, NULL, &f->fp);
    if (e != 0) {
        (void)KI->kern_close(td, f->fd);
        lkl_fd_acct_close(LKL_FA_SOCK);
        f->fd = -1;
        return e;
    }
    f->so = *(void **)((char *)f->fp + KB->file_f_data);
    if (f->v6)
        (void)sock_setint(f, FB_IPPROTO_IPV6, FB_IPV6_V6ONLY, 1);
    STAT(created, 1);
    STAT(sockets_live, 1);
    return 0;
}

static void
sock_close(struct nat_flow *f, int abort)
{
    void *td = cur_td();

    if (f->fd < 0)
        return;
    if (f->armed == 2) {
        KI->solisten_upcall_set(f->so, NULL, NULL);
        __atomic_sub_fetch(&N.upcalls, 1, __ATOMIC_RELAXED);
    } else if (f->armed == 1) {
        KI->soupcall_clear(f->so, KB->k_SO_RCV);
        KI->soupcall_clear(f->so, KB->k_SO_SND);
        __atomic_sub_fetch(&N.upcalls, 2, __ATOMIC_RELAXED);
    }
    f->armed = 0;
    if (abort) {
        int linger[2] = { 1, 0 };                /* close with a reset */

        (void)KI->so_setsockopt(f->so, FB_SOL_SOCKET, FB_SO_LINGER, linger, sizeof(linger), td);
    }
    (void)KI->kern_close(td, f->fd);
    lkl_fd_acct_close(LKL_FA_SOCK);
    KI->fdrop(f->fp, td);
    f->fd = -1;
    f->fp = f->so = NULL;
    STAT(closed, 1);
    __atomic_sub_fetch(&N.st.sockets_live, 1, __ATOMIC_RELAXED);
}

static int
have_sockbuf(void)
{
    return KB->sockbuf_sb_lowat != LKL_KABI_ABSENT;
}

/* Bytes a send would take now. */
static lkl_u32
sock_space(struct nat_flow *f)
{
    const char *sb = (const char *)f->so + KB->socket_so_snd;
    int space = 0, mbspace;

    if (!have_sockbuf())
        return KI->kern_ioctl(cur_td(), f->fd, FB_FIONSPACE, &space) == 0 && space > 0 ? (lkl_u32)space : 0;
    space = (int)(SB_LD(sb + KB->sockbuf_sb_hiwat) - SB_LD(sb + KB->sockbuf_sb_ccc));
    mbspace = (int)(SB_LD(sb + KB->sockbuf_sb_mbmax) - SB_LD(sb + KB->sockbuf_sb_mbcnt));
    if (mbspace < space)
        space = mbspace;
    return space > 0 ? (lkl_u32)space : 0;
}

/* The pending socket error, consumed. */
static int
sock_error(struct nat_flow *f)
{
    int e = 0;
    unsigned len = sizeof(e);

    return KI->so_getsockopt(f->so, FB_SOL_SOCKET, FB_SO_ERROR, &e, &len, cur_td()) == 0 ? e : FB_ENETDOWN;
}

static int
sock_connected(struct nat_flow *f)
{
    void *sa = NULL;

    if (KB->socket_so_state != LKL_KABI_ABSENT)
        return (__atomic_load_n((const lkl_u16 *)((const char *)f->so + KB->socket_so_state), __ATOMIC_ACQUIRE) & FB_SS_ISCONNECTED) != 0;
    if (KI->so_sockaddr(f->so, 1, &sa) != 0 || sa == NULL)
        return 0;
    KI->free_soname(sa);
    return 1;
}

static void
uio_set(lkl_u8 uio[160], struct fb_iovec *iov, lkl_u32 iovcnt, unsigned long resid, int rw)
{
    bytes_zero(uio, 160);
    *(void **)(uio + KB->uio_uio_iov) = iov;
    *(int *)(uio + KB->uio_uio_iovcnt) = (int)iovcnt;
    *(long *)(uio + KB->uio_uio_resid) = (long)resid;
    *(int *)(uio + KB->uio_uio_segflg) = UIOSEG_SYS;
    *(int *)(uio + KB->uio_uio_rw) = rw;
    *(void **)(uio + KB->uio_uio_td) = cur_td();
}

/* Up to `want` queued bytes (a whole datagram on a datagram socket) as the mbufs they are in: the caller's to free.  0 or a FreeBSD errno. */
static int
sock_take(struct nat_flow *f, lkl_u32 want, void **chain, lkl_u32 *got, void **from, void **control)
{
    lkl_u8 uio[160] __attribute__((aligned(8)));
    struct fb_iovec none = { NULL, 0 };
    int flags = FB_MSG_DONTWAIT, e;

    *chain = NULL;
    uio_set(uio, &none, 1, want, UIO_RD);
    e = KI->soreceive(f->so, from, uio, chain, control, &flags);
    *got = want - (lkl_u32)*(long *)(uio + KB->uio_uio_resid);
    if (e != 0 && *chain != NULL) {
        KI->m_freem(*chain);
        *chain = NULL;
    }
    return e;
}

/* The iovec list may be changed.  *sent: what the socket took. */
static int
sock_send(struct nat_flow *f, void *to, struct dev_iovec *iov, lkl_u32 iovcnt, lkl_u32 len, lkl_u32 *sent)
{
    lkl_u8 uio[160] __attribute__((aligned(8)));
    int e;

    uio_set(uio, (struct fb_iovec *)iov, iovcnt, len, UIO_WR);
    e = KI->sosend(f->so, to, uio, NULL, NULL, FB_MSG_DONTWAIT | FB_MSG_NOSIGNAL, cur_td());
    *sent = len - (lkl_u32)*(long *)(uio + KB->uio_uio_resid);
    if (*sent != 0)
        STAT(sent_bytes, *sent);
    return e;
}

#define MB_NEXT(m) (*(void **)((char *)(m) + KB->mbuf_m_next))
#define MB_DATA(m) (*(lkl_u8 **)((char *)(m) + KB->mbuf_m_data))
#define MB_LEN(m) (*(lkl_u32 *)((char *)(m) + KB->mbuf_m_len))

/* ---- frames to the guest ----------------------------------------------------------------------------------- */

struct frame_out { struct nat_rx *rx; lkl_u32 req, buf, off; };

static void
frame_put(struct frame_out *o, const void *data, lkl_u32 n)
{
    const lkl_u8 *s = data;

    while (n != 0) {
        struct dev_vreq *r = o->rx->req[o->req];
        lkl_u32 take;

        if (o->buf == r->buf_count) {
            o->req++;
            o->buf = o->off = 0;
            continue;
        }
        take = min32(n, (lkl_u32)r->buf[o->buf].iov_len - o->off);
        bytes_copy((char *)r->buf[o->buf].iov_base + o->off, s, take);
        s += take;
        n -= take;
        o->off += take;
        if (o->off == r->buf[o->buf].iov_len) {
            o->buf++;
            o->off = 0;
        }
    }
}

/* Room for one frame of `bytes` (virtio header included), or the worker is told when the guest posts more. */
static int
frame_begin(struct nat_worker *w, struct frame_out *o, lkl_u32 bytes)
{
    if (!dev_net_rx_get(&w->rx, bytes)) {
        ST(&w->starved, bytes);
        if (!dev_net_rx_get(&w->rx, bytes))      /* posted between the first look and the flag */
            return 0;
        ST(&w->starved, 0);
    }
    o->rx = &w->rx;
    o->req = o->buf = o->off = 0;
    return 1;
}

static lkl_u32
sum_bytes(const lkl_u8 *p, lkl_u32 n, lkl_u32 sum)
{
    for (; n > 1; p += 2, n -= 2)
        sum += get16(p);
    return n != 0 ? sum + ((lkl_u32)p[0] << 8) : sum;
}

static lkl_u32
sum_fold(lkl_u32 sum)
{
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return sum;
}

static lkl_u32
sum_pseudo(const lkl_u8 *src, const lkl_u8 *dst, int v6, lkl_u32 proto, lkl_u32 len)
{
    lkl_u32 n = v6 ? 16 : 4;

    return sum_fold(sum_bytes(src, n, sum_bytes(dst, n, proto + (len >> 16) + (len & 0xffff))));
}

/* The virtio, Ethernet and IP headers of a frame to the guest with `len` bytes of transport header and payload.  Returns the offset of the transport
 * header; its checksum field takes sum_pseudo() and the guest's stack does the rest. */
static lkl_u32
frame_head(struct nat_worker *w, lkl_u8 *h, int v6, const lkl_u8 *src, const lkl_u8 *dst, lkl_u32 proto, lkl_u32 ttl, lkl_u32 tos, lkl_u32 len, int whole)
{
    lkl_u8 *ip = h + NAT_VNET_HDR + 14;
    lkl_u32 l4 = NAT_VNET_HDR + 14 + (v6 ? 40u : 20u);

    bytes_zero(h, l4);
    h[0] = 1;                                    /* VIRTIO_NET_HDR_F_NEEDS_CSUM */
    *(lkl_u16 *)(h + 6) = (lkl_u16)(l4 - NAT_VNET_HDR);
    *(lkl_u16 *)(h + 8) = proto == P_TCP ? 16 : 6;
    *(lkl_u16 *)(h + 10) = (lkl_u16)w->rx.n;
    if (!v6 && dst[0] >= 224) {
        if (dst[0] == 255) {
            put32(h + NAT_VNET_HDR, 0xffffffff);
            put16(h + NAT_VNET_HDR + 4, 0xffff);
        } else {
            put32(h + NAT_VNET_HDR, 0x01005e00u | (dst[1] & 0x7f));
            put16(h + NAT_VNET_HDR + 4, get16(dst + 2));
        }
    } else {
        bytes_copy(h + NAT_VNET_HDR, dev_net_mac(), 6);
    }
    bytes_copy(h + NAT_VNET_HDR + 6, N.nic.gw_mac, 6);
    put16(h + NAT_VNET_HDR + 12, v6 ? 0x86dd : 0x0800);
    if (v6) {
        put32(ip, 0x60000000u | tos << 20);
        put16(ip + 4, len);
        ip[6] = (lkl_u8)proto;
        ip[7] = (lkl_u8)ttl;
        bytes_copy(ip + 8, src, 16);
        bytes_copy(ip + 24, dst, 16);
        return l4;
    }
    ip[0] = 0x45;
    ip[1] = (lkl_u8)tos;
    put16(ip + 2, 20 + len);
    if (whole) {
        put16(ip + 6, 0x4000);                   /* DF */
    } else {                                     /* larger than the link's MTU: a guest that forwards it may cut it up */
        put16(ip + 4, ++w->ip_id);
    }
    ip[8] = (lkl_u8)ttl;
    ip[9] = (lkl_u8)proto;
    bytes_copy(ip + 12, src, 4);
    bytes_copy(ip + 16, dst, 4);
    put16(ip + 10, ~sum_fold(sum_bytes(ip, 20, 0)));
    return l4;
}

/* A frame built whole in w->small (Ethernet header first), its checksums done.  Dropped when the guest has no buffer: whoever asked asks again. */
static void
frame_small(struct nat_worker *w, const lkl_u8 *frame, lkl_u32 len)
{
    lkl_u8 h[NAT_VNET_HDR] = { 0 };
    struct frame_out o;

    if (len == 0 || !dev_net_rx_get(&w->rx, NAT_VNET_HDR + len))
        return;
    o = (struct frame_out){ &w->rx, 0, 0, 0 };
    *(lkl_u16 *)(h + 10) = (lkl_u16)w->rx.n;
    frame_put(&o, h, sizeof(h));
    frame_put(&o, frame, len);
    w->irq |= dev_net_rx_put(&w->rx, NAT_VNET_HDR + len);
}

/* ---- the flow table ------------------------------------------------------------------------------------------ */

static lkl_u32
worker_of(lkl_u32 proto, lkl_u32 gp, lkl_u32 rp)
{
    lkl_u32 x = proto == P_TCP ? gp ^ rp : gp;

    return (x ^ x >> 8) % N.nworkers;
}

static lkl_u32
bucket_of(lkl_u32 kind, lkl_u32 gp, lkl_u32 rp)
{
    return (gp * 31u + rp * 7u + (rp >> 8) + kind) & (NAT_BUCKETS - 1u);
}

/* The remote end is part of a TCP flow's key only: every datagram from one guest port leaves from one host port, whoever it goes to. */
static struct nat_flow *
flow_find(struct nat_worker *w, lkl_u32 kind, int v6, const lkl_u8 *ga, lkl_u32 gp, const lkl_u8 *ra, lkl_u32 rp)
{
    lkl_u32 n = v6 ? 16 : 4;
    struct nat_flow *f;

    if (kind != F_TCP)
        rp = 0;
    for (f = flow_at(w->bucket[bucket_of(kind, gp, rp)]); f != NULL; f = flow_at(f->hash_next))
        if (f->kind == kind && f->gp == gp && f->rp == rp && f->v6 == v6 && same(f->ga, ga, n) && (kind != F_TCP || same(f->ra, ra, n)))
            return f;
    return NULL;
}

static struct nat_flow *
flow_alloc(lkl_u32 kind, lkl_u32 worker, int v6)
{
    struct nat_flow *f;

    lkl_host_hlock_lock(N.lock);
    f = flow_at(N.free);
    if (f != NULL)
        N.free = f->hash_next;
    lkl_host_hlock_unlock(N.lock);
    if (f == NULL)
        return NULL;
    bytes_zero(f, sizeof(*f));
    f->fd = -1;
    f->v6 = (lkl_u8)(v6 != 0);
    f->worker = (lkl_u8)worker;
    f->due = ~0ull;
    __atomic_store_n(&f->kind, (lkl_u8)kind, __ATOMIC_RELEASE);
    return f;
}

static void
flow_put(struct nat_flow *f)
{
    __atomic_store_n(&f->kind, F_FREE, __ATOMIC_RELEASE);
    lkl_host_hlock_lock(N.lock);
    f->hash_next = N.free;
    N.free = flow_index(f);
    lkl_host_hlock_unlock(N.lock);
}

static void
flow_link(struct nat_worker *w, struct nat_flow *f)
{
    lkl_u32 b = bucket_of(f->kind, f->gp, f->rp);

    f->hash_next = w->bucket[b];
    w->bucket[b] = flow_index(f);
}

static void
flow_due(struct nat_worker *w, struct nat_flow *f, lkl_u64 at)
{
    f->due = at;
    if (at < w->due)
        w->due = at;
}

/* Output for this flow once the frames and events at hand are done. */
static void
flow_touch(struct nat_worker *w, struct nat_flow *f)
{
    if (f->touched)
        return;
    f->touched = 1;
    f->touch_next = 0;
    if (w->touch_tail != 0)
        flow_at(w->touch_tail)->touch_next = flow_index(f);
    else
        w->touch_head = flow_index(f);
    w->touch_tail = flow_index(f);
}

/* Close the socket and forget the flow; its slot is free once neither list names it. */
static void
flow_drop(struct nat_worker *w, struct nat_flow *f, int abort)
{
    lkl_u16 *link = &w->bucket[bucket_of(f->kind, f->gp, f->rp)];

    while (*link != 0 && *link != flow_index(f))
        link = &flow_at(*link)->hash_next;
    if (*link != 0)
        *link = f->hash_next;
    sock_close(f, abort);
    if (f->kind == F_TCP && f->t.chain != NULL) {
        KI->m_freem(f->t.chain);
        f->t.chain = NULL;
        __atomic_sub_fetch(&N.held, f->t.held, __ATOMIC_RELAXED);
    }
    if (f->kind == F_UDP && f->u.joined != 0) {
        lkl_u32 i;

        for (i = 0; i < NAT_GROUPS; i++)
            if (f->u.joined & 1u << i)
                __atomic_sub_fetch(&N.group[i].users, 1, __ATOMIC_RELEASE);
    }
    f->due = ~0ull;
    f->dead = 1;
    if (!f->touched && !(LD(&f->events) & EV_QUEUED))
        flow_put(f);
}

/* ---- addresses ------------------------------------------------------------------------------------------------- */

static int
in_guest_net(const lkl_u8 *a)
{
    return ((get32(a) ^ get32(N.nic.gw_ip)) & get32(N.nic.mask)) == 0;
}

/* The host's sockaddr for a destination the guest named, or 0 for one that is not the guest's to reach: above all the host's own loopback, which only
 * net.merge_loopback opens, through the two addresses the guest's kernel sends such a connection to (lkl_net.h). */
static int
host_address(int v6, const lkl_u8 *a, lkl_u32 port, int multicast, lkl_u8 sa[28])
{
    static const lkl_u8 mapped[12] = { [10] = 0xff, [11] = 0xff };

    bytes_zero(sa, 28);
    put16(sa + 2, port);
    if (v6) {
        if (same(a, N.nic.net6, 8) || a[0] == 0xff || (a[0] == 0xfe && (a[1] & 0xc0) == 0x80) || same(a, sa + 8, 12) || same(a, mapped, 12))
            return 0;                            /* our prefix, multicast, link-local, ::/96 (unspecified, loopback, IPv4-compatible), IPv4-mapped */
        sa[0] = 28;
        sa[1] = FB_AF_INET6;
        bytes_copy(sa + 8, a, 16);
        return 1;
    }
    sa[0] = 16;
    sa[1] = FB_AF_INET;
    if (N.merge && in_guest_net(a) && a[3] == LKL_NET_LOOPBACK4_HOST) {
        sa[4] = 127;
        sa[7] = 1;
        return 1;
    }
    if (N.merge && in_guest_net(a) && a[3] == LKL_NET_LOOPBACK6_HOST) {
        sa[0] = 28;
        sa[1] = FB_AF_INET6;
        sa[23] = 1;
        return 1;
    }
    if (multicast && in_guest_net(a) && a[3] == 255) {   /* the guest's own subnet's broadcast is the host's network's */
        put32(sa + 4, 0xffffffff);
        return 1;
    }
    if (a[0] == 0 || a[0] == 127 || in_guest_net(a) || (a[0] >= 224 && !(multicast && (a[0] < 240 || get32(a) == 0xffffffff))))
        return 0;
    bytes_copy(sa + 4, a, 4);
    return 1;
}

/* The address the guest sees a host-side peer as: its own, except that the host's loopback and anything in the guest's subnet show as the gateway. */
static void
guest_view(int v6, const lkl_u8 *sa, lkl_u8 a[16])
{
    static const lkl_u8 loop6[16] = { [15] = 1 };

    bytes_zero(a, 16);
    if (v6) {
        bytes_copy(a, sa + 8, 16);
        if (same(a, loop6, 16) || (a[0] == 0xfe && (a[1] & 0xc0) == 0x80) || same(a, N.nic.net6, 8))
            bytes_copy(a, N.nic.gw6, 16);
        return;
    }
    bytes_copy(a, sa + 4, 4);
    if (a[0] == 127 || a[0] == 0 || in_guest_net(a))
        bytes_copy(a, N.nic.gw_ip, 4);
}

/* ---- ports the guest listens on ------------------------------------------------------------------------------------ */

static int
port_bit(const lkl_u64 *map, lkl_u32 port)
{
    return (__atomic_load_n(&map[port / 64], __ATOMIC_ACQUIRE) >> (port % 64)) & 1;
}

static void
port_mark(lkl_u64 *map, lkl_u32 port, int on)
{
    if (on)
        __atomic_fetch_or(&map[port / 64], 1ull << (port % 64), __ATOMIC_ACQ_REL);
    else
        __atomic_fetch_and(&map[port / 64], ~(1ull << (port % 64)), __ATOMIC_ACQ_REL);
}

static int
sock_bind(struct nat_flow *f, lkl_u32 port)
{
    lkl_u8 sa[28] = { 0 };

    sa[0] = f->v6 ? 28 : 16;
    sa[1] = f->v6 ? FB_AF_INET6 : FB_AF_INET;
    put16(sa + 2, port);
    return KI->kern_bindat(cur_td(), FB_AT_FDCWD, f->fd, sa);
}

/* ---- frames from the guest --------------------------------------------------------------------------------------------- */

/* The first bytes of a request's frame, the virtio header left out. */
static lkl_u32
peek(struct dev_vreq *req, lkl_u8 *h, lkl_u32 room)
{
    lkl_u32 i, skip = NAT_VNET_HDR, got = 0;

    for (i = 0; i < req->buf_count && i < DEV_VIRTIO_REQ_MAX_BUFS && got < room; i++) {
        lkl_u32 len = (lkl_u32)req->buf[i].iov_len, take;

        if (req->buf_write[i])
            continue;
        if (len <= skip) {
            skip -= len;
            continue;
        }
        take = min32(len - skip, room - got);
        bytes_copy(h + got, (const char *)req->buf[i].iov_base + skip, take);
        skip = 0;
        got += take;
    }
    return got;
}

struct where { lkl_u32 l4, len, proto, frag, more, id; int v6; };

/* The IP header in h (n bytes read, of a frame `total` long): where the transport header is and how much follows.  0: not IP, or malformed. */
static int
parse_ip(const lkl_u8 *h, lkl_u32 n, lkl_u32 total, struct where *o)
{
    const lkl_u8 *ip = h + 14;
    lkl_u32 type, ihl, len;

    o->frag = o->more = o->id = 0;
    if (n < 34)
        return 0;
    type = get16(h + 12);
    if (type == 0x0800 && (ip[0] >> 4) == 4) {
        ihl = (ip[0] & 15u) * 4;
        len = get16(ip + 2);
        if (ihl < 20 || len < ihl || len > total - 14 || n < 14 + ihl)
            return 0;
        o->v6 = 0;
        o->proto = ip[9];
        o->l4 = 14 + ihl;
        o->len = len - ihl;
        o->frag = (get16(ip + 6) & 0x1fff) * 8;
        o->more = (ip[6] & 0x20) != 0;
        o->id = get16(ip + 4);
        return 1;
    }
    if (type == 0x86dd && (ip[0] >> 4) == 6 && n >= 54) {
        len = get16(ip + 4);
        if (len > total - 54)
            return 0;
        o->v6 = 1;
        o->proto = ip[6];
        o->l4 = 54;
        o->len = len;
        if (o->proto == P_FRAG6) {
            if (n < 62 || len < 8)
                return 0;
            o->proto = ip[40];
            o->frag = get16(ip + 42) & 0xfff8;
            o->more = ip[43] & 1;
            o->id = get32(ip + 44);
            o->l4 = 62;
            o->len = len - 8;
        }
        return 1;
    }
    return 0;
}

/* Requests nobody needs any more, linked through `next`: back to the guest.  May sleep, unlike the holder of frag_lock.  Returns whether an interrupt is owed. */
static int
tx_give_back(struct dev_vreq *r)
{
    struct dev_vreq *next;
    int irq = 0;

    for (; r != NULL; r = next) {
        next = r->next;
        irq |= dev_net_tx_done(r);
    }
    return irq;
}

/* frag_lock held: the fragments go to the list the caller gives back once it has let go of the lock. */
static void
frag_release(struct nat_frag *g, struct dev_vreq **drop)
{
    struct dev_vreq *r;

    for (r = g->head; r != NULL; r = r->priv) {
        r->next = *drop;
        *drop = r;
    }
    g->head = NULL;
    __atomic_sub_fetch(&N.frags, 1, __ATOMIC_RELAXED);
}

/* A fragment (frag_lock held): it waits in the card's own request until the datagram is whole.  The fragments of one datagram come in order from one
 * sender; anything else goes to `drop`.  Returns the first request of a complete datagram. */
static struct dev_vreq *
frag_add(struct dev_vreq *req, const lkl_u8 *h, const struct where *o, struct dev_vreq **drop)
{
    const lkl_u8 *key = h + 14 + (o->v6 ? 8 : 12);
    lkl_u32 i, klen = o->v6 ? 32 : 8;
    struct nat_frag *g = NULL, *old = &N.frag[0];

    for (i = 0; i < NAT_FRAGS; i++) {
        struct nat_frag *c = &N.frag[i];

        if (c->head != NULL && c->id == o->id && c->v6 == o->v6 && c->proto == o->proto && same(c->key, key, klen))
            g = c;
        if (c->head == NULL || (old->head != NULL && c->due < old->due))
            old = c;
    }
    if (o->frag == 0) {
        if (g == NULL)
            g = old;
        if (g->head != NULL)
            frag_release(g, drop);
        g->id = o->id;
        g->v6 = (lkl_u8)o->v6;
        g->proto = (lkl_u8)o->proto;
        bytes_copy(g->key, key, klen);
        g->head = g->tail = req;
        g->end = o->len;
        g->count = 1;
        g->due = OPS->time() + NAT_FRAG_NS;
        __atomic_add_fetch(&N.frags, 1, __ATOMIC_RELAXED);
        return NULL;
    }
    if (g == NULL || o->frag != g->end || g->end + o->len > 65535 || g->count >= 60) {
        if (g != NULL)
            frag_release(g, drop);
        req->next = *drop;
        *drop = req;
        return NULL;
    }
    g->tail->priv = req;
    g->tail = req;
    g->end += o->len;
    g->count++;
    if (o->more)
        return NULL;
    req = g->head;
    g->head = NULL;
    __atomic_sub_fetch(&N.frags, 1, __ATOMIC_RELAXED);
    return req;
}

static void
frag_expire(struct nat_worker *w)
{
    struct dev_vreq *drop = NULL;
    lkl_u32 i;

    lkl_host_hlock_lock(N.frag_lock);
    for (i = 0; i < NAT_FRAGS; i++)
        if (N.frag[i].head != NULL && N.frag[i].due <= w->now)
            frag_release(&N.frag[i], &drop);
    ST(&w->busy, drop != NULL);                  /* a reset of the driver waits for them */
    lkl_host_hlock_unlock(N.frag_lock);
    w->irq |= tx_give_back(drop);
    ST(&w->busy, 0);
}

static int
for_dhcp(const lkl_u8 *h, const struct where *o)
{
    return !o->v6 && get16(h + o->l4 + 2) == 67;
}

void
lkl_nat_tx(struct dev_vreq *req)
{
    lkl_u8 h[14 + 60 + 8];
    struct nat_worker *w = &N.w[0];
    struct where o;
    lkl_u32 n;

    req->next = NULL;
    req->priv = NULL;
    if (!LD(&N.up) || LD(&N.stop)) {
        if (dev_net_tx_done(req))
            dev_net_irq(0);
        return;
    }
    n = peek(req, h, sizeof(h));
    if (req->total_len > NAT_VNET_HDR && parse_ip(h, n, req->total_len - NAT_VNET_HDR, &o)) {
        if (o.frag != 0 || o.more) {
            struct dev_vreq *drop = NULL;

            lkl_host_hlock_lock(N.frag_lock);
            req = frag_add(req, h, &o, &drop);
            lkl_host_hlock_unlock(N.frag_lock);
            if (tx_give_back(drop))
                dev_net_irq(0);
            if (req == NULL) {
                if (o.frag == 0)
                    kick(w);                     /* worker 0 gives up what is never completed */
                return;
            }
            n = peek(req, h, sizeof(h));
            (void)parse_ip(h, n, req->total_len - NAT_VNET_HDR, &o);
        }
        if ((o.proto == P_TCP || (o.proto == P_UDP && !for_dhcp(h, &o))) && n >= o.l4 + 4)
            w = &N.w[worker_of(o.proto, get16(h + o.l4), get16(h + o.l4 + 2))];
    }
    lkl_host_hlock_lock(w->lock);
    if (w->tx_tail != NULL)
        w->tx_tail->next = req;
    else
        w->tx_head = req;
    w->tx_tail = req;
    lkl_host_hlock_unlock(w->lock);
    kick(w);
}

void
lkl_nat_rx_ready(void)
{
    lkl_u32 i, need;

    /* called for every buffer: a worker is woken once, when there are enough */
    for (i = 0; i < N.nworkers; i++)
        if ((need = LD(&N.w[i].starved)) != 0 && dev_net_rx_have(need) && __atomic_exchange_n(&N.w[i].starved, 0, __ATOMIC_SEQ_CST) != 0)
            kick(&N.w[i]);
}

/* The driver's rings are about to go: forget the frames nobody has looked at, and wait for the workers to be done with the ones they hold.  They
 * finish within one non-blocking native call, and wake nobody for it. */
void
lkl_nat_reset(void)
{
    lkl_u32 i;

    if (N.frag_lock == NULL)
        return;
    lkl_host_hlock_lock(N.frag_lock);
    for (i = 0; i < NAT_FRAGS; i++)
        N.frag[i].head = NULL;
    ST(&N.frags, 0);
    lkl_host_hlock_unlock(N.frag_lock);
    for (i = 0; i < N.nworkers; i++) {
        struct nat_worker *w = &N.w[i];
        lkl_u32 busy;

        lkl_host_hlock_lock(w->lock);
        w->tx_head = w->tx_tail = NULL;
        lkl_host_hlock_unlock(w->lock);
        while ((busy = LD(&w->busy)) != 0 && LD(&N.active) != 0)
            (void)lkl_host_wait_ms_teardown(&w->busy, busy, 1);
    }
}

/* Headers into w->pkt, payload into w->iov.  0: nothing for the transport code. */
static int
pkt_load(struct nat_worker *w, struct dev_vreq *req, struct where *o)
{
    struct nat_pkt *p = &w->pkt;
    struct dev_vreq *r;
    lkl_u32 first = 1;

    p->req = req;
    p->hn = peek(req, p->h, sizeof(p->h));
    p->iovcnt = 0;
    p->len = 0;
    if (!parse_ip(p->h, p->hn, req->total_len - NAT_VNET_HDR, o))
        return 0;
    p->v6 = (lkl_u8)o->v6;
    p->proto = (lkl_u8)o->proto;
    p->l3 = 14;
    p->l4 = o->l4;
    p->src = p->h + 14 + (o->v6 ? 8 : 12);
    p->dst = p->src + (o->v6 ? 16 : 4);
    p->ttl = p->h[14 + (o->v6 ? 7 : 8)];
    p->tos = o->v6 ? (lkl_u8)(get16(p->h + 14) >> 4) : p->h[15];
    if (o->proto == P_TCP) {
        if (o->len < 20 || p->hn < o->l4 + 20)
            return 0;
        p->end = (p->h[o->l4 + 12] >> 4) * 4u;
        if (p->end < 20 || p->end > o->len || p->hn < o->l4 + p->end)
            return 0;
    } else if (o->proto == P_UDP) {
        if (o->len < 8 || p->hn < o->l4 + 8)
            return 0;
        p->end = 8;
    } else {
        return 1;
    }
    p->end += o->l4;
    for (r = req; r != NULL; r = r->priv) {
        lkl_u32 skip, left, n, i, at = p->iovcnt;
        struct where q = *o;

        if (first) {
            skip = NAT_VNET_HDR + p->end;
            left = o->len - (p->end - o->l4);
        } else {                                 /* a later fragment: everything after its IP header */
            lkl_u8 h[14 + 60];

            if (!parse_ip(h, peek(r, h, sizeof(h)), r->total_len - NAT_VNET_HDR, &q))
                return 0;
            skip = NAT_VNET_HDR + q.l4;
            left = q.len;
        }
        first = 0;
        if (r->buf_count > NAT_IOV - at)
            return 0;
        n = dev_virtio_req_chain(r, w->iov + at, NULL, NAT_IOV - at);
        for (i = at; i < at + n && left != 0; i++) {
            struct dev_iovec v = w->iov[i];

            if (v.iov_len <= skip) {
                skip -= (lkl_u32)v.iov_len;
                continue;
            }
            v.iov_base = (char *)v.iov_base + skip;
            v.iov_len -= skip;
            skip = 0;
            if (v.iov_len > left)
                v.iov_len = left;
            left -= (lkl_u32)v.iov_len;
            p->len += (lkl_u32)v.iov_len;
            w->iov[p->iovcnt++] = v;
        }
        if (left != 0)
            return 0;
    }
    return 1;
}

static void icmp_error(struct nat_worker *w, const struct nat_pkt *p, lkl_u32 type, lkl_u32 code);
static void icmp_unreachable(struct nat_worker *w, struct nat_flow *f, lkl_u32 code);
static void guest6_learn(const lkl_u8 *a);

#include "net_nat_tcp.inc"
#include "net_nat_udp.inc"
#include "net_nat_icmp.inc"

/* Bring the host's ports in line with the guest's: listeners on worker 0, a datagram port on the worker its flow belongs to. */
static void
ports_sync(struct nat_worker *w)
{
    lkl_u32 udp, i, retry = 0;

    for (udp = w->index == 0 ? 0 : 1; udp < 2; udp++)
        for (i = 0; i < 1024; i++) {
            lkl_u64 diff = __atomic_load_n(&N.want[udp][i], __ATOMIC_ACQUIRE) ^ __atomic_load_n(&N.have[udp][i], __ATOMIC_ACQUIRE);

            for (; diff != 0; diff &= diff - 1) {
                lkl_u32 port = i * 64 + (lkl_u32)__builtin_ctzll(diff);
                int on = port_bit(N.want[udp], port);

                if (udp && worker_of(P_UDP, port, 0) != w->index)
                    continue;
                if (!(udp ? udp_mirror(w, port, on) : tcp_mirror(w, port, on)))
                    retry = 1;
            }
        }
    if (retry && w->now + NAT_PORT_RETRY_NS < w->due)
        w->due = w->now + NAT_PORT_RETRY_NS;
    if (retry)
        ST(&w->ports_dirty, 2);                  /* looked at again when the time comes, not at every pass */
}

static void
pkt_input(struct nat_worker *w, struct dev_vreq *req)
{
    struct dev_vreq *next;
    struct where o;

    if (!pkt_load(w, req, &o))
        o.proto = 0;
    if (o.proto == P_TCP)
        tcp_input(w, &w->pkt);
    else if (o.proto == P_UDP && !for_dhcp(w->pkt.h, &o))
        udp_input(w, &w->pkt);
    else if (w->index == 0)
        router_input(w, req);
    for (; req != NULL; req = next) {
        next = req->priv;
        w->irq |= dev_net_tx_done(req);
    }
}

/* ---- the workers ----------------------------------------------------------------------------------------------------------- */

static void
flow_timer(struct nat_worker *w, struct nat_flow *f)
{
    if (f->kind == F_TCP)
        tcp_timer(w, f);
    else if (f->kind == F_UDP)
        udp_timer(w, f);
    else
        f->due = ~0ull;
}

static void
run_timers(struct nat_worker *w)
{
    lkl_u32 b;

    w->due = ~0ull;
    for (b = 0; b < NAT_BUCKETS; b++) {
        struct nat_flow *f, *next;

        for (f = flow_at(w->bucket[b]); f != NULL; f = next) {
            next = flow_at(f->hash_next);
            if (f->due <= w->now)
                flow_timer(w, f);                /* may drop f, never another flow */
            else if (f->due < w->due)
                w->due = f->due;
        }
    }
    if (LD(&w->ports_dirty) == 2)
        ST(&w->ports_dirty, 1);
    if (w->index == 0)
        router_timer(w);
}

/* There is more to do first: the interrupt the guest is owed goes to the interrupt thread. */
static void
irq_hand_over(struct nat_worker *w)
{
    if (w->irq) {
        w->irq = 0;
        dev_net_irq(0);
    }
}

/* Everything at hand, once.  Returns whether there was anything. */
static int
worker_pass(struct nat_worker *w)
{
    struct dev_vreq *req, *next;
    lkl_u32 ready, work = 0, n = 0;
    lkl_u16 last;

    w->now = OPS->time();
    lkl_host_hlock_lock(w->lock);
    req = w->tx_head;
    w->tx_head = w->tx_tail = NULL;
    for (next = req; next != NULL; next = next->next)
        n++;
    ST(&w->busy, n);
    lkl_host_hlock_unlock(w->lock);
    if (req != NULL) {
        work = 1;
        for (; req != NULL; req = next) {
            next = req->next;
            pkt_input(w, req);
            if (next != NULL)
                irq_hand_over(w);
        }
        ST(&w->busy, 0);
    }
    ready = __atomic_exchange_n(&w->ready, 0, __ATOMIC_ACQ_REL);
    while (ready != 0) {
        struct nat_flow *f = flow_at((lkl_u16)ready);
        lkl_u32 ev;

        work = 1;
        ready = f->ready_next;
        ev = __atomic_exchange_n(&f->events, 0, __ATOMIC_SEQ_CST);
        if (f->dead) {
            if (!f->touched)
                flow_put(f);
            continue;
        }
        if (ev & EV_NEW)
            flow_link(w, f);
        if (f->kind == F_TCP)
            tcp_event(w, f, ev);
        else if (f->kind == F_LISTEN)
            tcp_accept(w, f);
        else
            flow_touch(w, f);
    }
    if (LD(&w->ports_dirty) == 1) {
        ST(&w->ports_dirty, 0);
        irq_hand_over(w);
        ports_sync(w);
        work = 1;
    }
    if (LD(&w->groups_dirty) && __atomic_exchange_n(&w->groups_dirty, 0, __ATOMIC_ACQ_REL))
        groups_sync(w);
    if (w->now >= w->due)
        run_timers(w);
    /* one turn for each flow that has something to say; the ones that want another go to the end */
    last = w->touch_tail;
    while (w->touch_head != 0 && !LD(&w->starved)) {
        struct nat_flow *f = flow_at(w->touch_head);
        int more = 0;

        if (work > 1)
            irq_hand_over(w);
        work = 2;
        w->touch_head = f->touch_next;
        if (w->touch_head == 0)
            w->touch_tail = 0;
        f->touched = 0;
        if (f->dead) {
            if (!(LD(&f->events) & EV_QUEUED))
                flow_put(f);
        } else if (f->kind == F_TCP) {
            more = tcp_output(w, f);
        } else if (f->kind == F_UDP) {
            more = udp_output(w, f);
        } else if (f->kind == F_RAW) {
            more = raw_output(w, f);
        }
        if (more)
            flow_touch(w, f);
        if (flow_index(f) == last)
            break;
    }
    return (int)work;
}

static void
nat_main(void *arg)
{
    struct nat_worker *w = arg;
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("nat.worker"));
    lkl_u32 b;

    while (!lkl_host_is_dead() && !LD(&N.stop)) {
        lkl_u32 seen = LD(&w->word), ms = NAT_FOREVER;
        int work = worker_pass(w);

        if (w->index == 0 && !work && LD(&N.frags) != 0)
            frag_expire(w);
        if (w->irq) {
            w->irq = 0;
            dev_net_irq(LD(&w->word) == seen && (w->touch_head == 0 || LD(&w->starved) != 0));
            continue;
        }
        if (work)
            continue;
        if (w->due != ~0ull) {
            lkl_u64 now = OPS->time();

            ms = w->due <= now ? 0 : (w->due - now) / 1000000u >= NAT_FOREVER ? NAT_FOREVER - 1 : (lkl_u32)((w->due - now) / 1000000u) + 1;
            if (ms == 0)
                continue;
        }
        if (w->index == 0 && LD(&N.frags) != 0)
            ms = min32(ms, 1000);
        ST(&w->asleep, 1);
        (void)lkl_mw_wait_ms(&mw, &w->word, seen, ms);
        ST(&w->asleep, 0);
    }
    ST(&w->busy, 0);
    for (b = 0; b < NAT_BUCKETS; b++)
        while (w->bucket[b] != 0)
            flow_drop(w, flow_at(w->bucket[b]), 0);
    /* what another thread handed over and nobody looked at */
    for (b = __atomic_exchange_n(&w->ready, 0, __ATOMIC_ACQ_REL); b != 0; ) {
        struct nat_flow *f = flow_at((lkl_u16)b);

        b = f->ready_next;
        if (!f->dead)
            sock_close(f, 0);
    }
    __atomic_sub_fetch(&N.active, 1, __ATOMIC_ACQ_REL);
    lkl_host_wake(&N.active);
}

/* ---- life cycle and the guest kernel's door --------------------------------------------------------------------------------------- */

int
lkl_net_port(int udp, unsigned port, int open)
{
    lkl_u32 i;

    if (port == 0 || port > 65535 || !LD(&N.up) || LD(&N.stop))
        return 0;
    if (udp && (port == 67 || port == 68 || port == 546 || port == 547))
        return 0;                                /* DHCP: the guest's lease comes from this router, the host has its own */
    port_mark(N.want[udp != 0], port, open);
    i = udp ? worker_of(P_UDP, port, 0) : 0;
    ST(&N.w[i].ports_dirty, 1);
    kick(&N.w[i]);
    return 0;
}

/* A flow accepted by worker 0 after its owner left is closed by nobody else: the owners leave in any order. */
static void
net_sweep(void)
{
    lkl_u32 i;

    for (i = 0; i < NAT_FLOWS; i++)
        if (N.flow[i].kind != F_FREE && !N.flow[i].dead && N.flow[i].fd >= 0)
            sock_close(&N.flow[i], 0);
}

static void
net_free(void)
{
    lkl_u32 i;

    for (i = 0; i < NAT_WORKERS; i++)
        if (N.w[i].lock != NULL)
            lkl_host_hlock_free(N.w[i].lock);
    if (N.frag_lock != NULL)
        lkl_host_hlock_free(N.frag_lock);
    if (N.lock != NULL)
        lkl_host_hlock_free(N.lock);
    if (N.flow != NULL)
        dev_blk_free(N.flow);
    bytes_zero(&N, sizeof(N));
}

int
lkl_net_init(const lkl_u8 guest_ipv4[4], int merge_loopback)
{
    lkl_u32 i;

    if (LD(&N.up))
        return LKL_EALREADY;
    if (KB->sizeof_iovec != 16 || KB->sizeof_uio > 160 || KB->mbuf_m_next == LKL_KABI_ABSENT || KB->mbuf_m_data == LKL_KABI_ABSENT ||
        KB->mbuf_m_len == LKL_KABI_ABSENT || !KI->kern_socket || !KI->kern_bindat || !KI->kern_connectat || !KI->kern_listen || !KI->kern_accept ||
        !KI->kern_close || !KI->kern_ioctl || !KI->fget || !KI->fdrop || !KI->sosend || !KI->soreceive || !KI->m_freem || !KI->soupcall_set ||
        !KI->soupcall_clear || !KI->solisten_upcall_set || !KI->so_setsockopt || !KI->so_getsockopt || !KI->so_shutdown || !KI->so_sockaddr ||
        !KI->free_soname)
        return LKL_ENOSYS;
    bytes_zero(&N, sizeof(N));
    lkl_nic_cfg_default(&N.nic, guest_ipv4);
    N.merge = merge_loopback;
    N.nic.loopback_arp = (lkl_u32)(merge_loopback != 0);
    if (merge_loopback)
        for (i = 0; i < 2; i++) {
            lkl_u8 *a = (lkl_u8 *)&OPS->net_loopback[i];

            bytes_copy(a, N.nic.gw_ip, 4);
            a[3] = i == 0 ? LKL_NET_LOOPBACK4_HOST : LKL_NET_LOOPBACK6_HOST;
        }
    N.nworkers = lkl_host_irq_pump_count();
    if (N.nworkers == 0)
        N.nworkers = 1;
    if (N.nworkers > NAT_WORKERS)
        N.nworkers = NAT_WORKERS;
    N.flow = dev_blk_alloc(sizeof(*N.flow) * NAT_FLOWS);     /* zeroed; donated memory, not VM domain 0, while there is some */
    N.lock = lkl_host_hlock_alloc();
    N.frag_lock = lkl_host_hlock_alloc();
    if (N.flow == NULL || N.lock == NULL || N.frag_lock == NULL)
        goto nomem;
    for (i = NAT_FLOWS; i-- != 0; ) {
        N.flow[i].hash_next = N.free;
        N.free = (lkl_u16)(i + 1);
    }
    for (i = 0; i < N.nworkers; i++) {
        N.w[i].index = i;
        N.w[i].due = i == 0 ? 0 : ~0ull;         /* worker 0 looks for IPv6 at once */
        N.w[i].lock = lkl_host_hlock_alloc();
        if (N.w[i].lock == NULL)
            goto nomem;
    }
    ST(&N.active, N.nworkers);
    for (i = 0; i < N.nworkers; i++) {
        N.w[i].tid = lkl_host_device_thread_create(nat_main, &N.w[i]);
        if (N.w[i].tid == 0) {
            __atomic_sub_fetch(&N.active, N.nworkers - i, __ATOMIC_ACQ_REL);
            ST(&N.up, 1);                        /* the ones that run still own the table: fini joins them */
            return lkl_net_fini() == 0 ? LKL_ENOMEM : LKL_EBUSY;
        }
    }
    ST(&N.up, 1);
    return 0;
nomem:
    net_free();
    return LKL_ENOMEM;
}

int
lkl_net_halt_prepare(void)
{
    lkl_u32 i;

    if (!LD(&N.up))
        return 0;
    ST(&N.stop, 1);
    for (i = 0; i < N.nworkers; i++) {
        kick(&N.w[i]);
        lkl_host_wake(&N.w[i].word);
    }
    for (i = 0; i < N.nworkers; i++)
        if (N.w[i].tid != 0) {
            if (lkl_host_thread_join_bounded(N.w[i].tid, 100) != 0)
                return LKL_EBUSY;
            N.w[i].tid = 0;
        }
    net_sweep();
    return LD(&N.upcalls) == 0 ? 0 : LKL_EBUSY;
}

int
lkl_net_fini(void)
{
    int e = lkl_net_halt_prepare();

    if (e == 0 && N.up)
        net_free();
    return e;
}

void
lkl_net_stats(struct lkl_net_stats *out)
{
    bytes_copy(out, &N.st, sizeof(*out));
    out->upcalls_armed = LD(&N.upcalls);
}
