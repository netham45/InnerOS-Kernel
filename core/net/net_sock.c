/*
 * net_sock.c - in-kernel host sockets.  See lkl_net.h for the design.
 *
 * Calls that need the socket's descriptor (create, close, bind, connect, listen,
 * accept, a listener's poll) execute on a pool of kthreads in one process (and
 * one descriptor table); everything else runs on the caller's thread from the
 * socket pointer.  A send, a receive, a poll and an option call on one socket
 * run at the same time; a call whose part of the socket is taken answers
 * LKL_HOST_SOCKET_BUSY and nobody ever waits behind another call.
 * Nothing here prints.
 */
#include <stddef.h>
#include "lkl_net.h"
#include "net_xlate.h"
#include "lkl_kimports.h"
#include "lkl_kabi.h"
#include "lkl_host.h"
#include "lkl_ft.h"
#include "lkl_mw.h"
#include "lkl_pf.h"
#include "lkl_target.h"
#include "net_icmp.h"
#include "fd_acct.h"

extern int lkl_printf(const char *fmt, ...);     /* the core log ring (host_log.c): the ICMP proxy's periodic counters line */

extern struct lkl_kimports lkl_core_imports __attribute__((visibility("hidden")));
extern struct lkl_kabi lkl_core_kabi __attribute__((visibility("hidden")));
int lkl_trigger_irq(int irq);                    /* LKL kernel: takes the lease itself */

#define KI (&lkl_core_imports)
#define KB (&lkl_core_kabi)
#define OPS (&lkl_core_host_ops)

#define SOCK_LIMIT LKL_HOST_SOCKET_SLOTS
#define SOCK_CHUNK 64u                            /* one ready word / worker-owned slot bitmap */
#define SOCK_CHUNKS (SOCK_LIMIT / SOCK_CHUNK)
_Static_assert(SOCK_LIMIT == 64u * SOCK_CHUNK, "socket summary bitmap width");
#define SB_RCV (KB->k_SO_RCV)                    /* soupcall_set `which`: 11.4 1/2, 14.4 enum 0/1 (kabi consts) */
#define SB_SND (KB->k_SO_SND)
#define UIOSEG_SYS 1                             /* UIO_SYSSPACE */
#define UIO_RD 0
#define UIO_WR 1
/* Ancillary data of a received datagram (<netinet/in.h>, identical on 11.4/14.4/PS5-derived stacks): cmsghdr = { u32 cmsg_len;
 * int cmsg_level; int cmsg_type }, data at CMSG_ALIGN(12) = 16, each message padded to 8. */
#define FB_IPPROTO_IP      0
#define FB_IPPROTO_IPV6    41
#define FB_IP_RECVDSTADDR  7
#define FB_IP_RECVTTL      65
#define FB_IPV6_HOPLIMIT   47
#define FB_IPV6_PKTINFO    46                    /* in6_pktinfo { in6_addr ipi6_addr; u_int ipi6_ifindex } */
#define FB_IP_RECVTOS      68                    /* netinet/in.h, identical on 11.0, 11.4 and 14.4: delivers the TOS byte (u_char) */
#define FB_IPV6_TCLASS     61                    /* netinet6/in6.h: IPV6_RECVTCLASS delivers the traffic class (int) as this message */
#define FB_IPV6_V6ONLY     27
#define DISCARD_PAGE 4096u
#define DISCARD_PAGES 16u                        /* 64 KiB: the largest datagram a MSG_TRUNC receive measures beyond the caller's buffer */
#define DGRAM_DEFAULT_BUF 212992                 /* Linux net.core.{r,w}mem_default: the guest's UDP sockets get what it reports */
#define SOCKET_BUDGET (64ull << 20)              /* bytes queued in all guest sockets above which new sockets get small fixed buffers */
#define BUDGET_BUF 32768
#define BUDGET_DGRAM_SEND 65536                  /* the largest datagram still has to fit */
#define STREAM_BYTES (64u << 10)                 /* a stream socket that received this much within one window is streaming */
#define STREAM_WINDOW_NS 4000000ull
#define IRQ_BATCH_NS 200000ull                   /* the longest a streaming socket's arrival waits for more before the guest is interrupted */
#define PEND_MAX 16u                             /* connections a listener pre-accepts to answer READABLE */
#define FB_EINPROGRESS 36
#define FB_ETIMEDOUT 60
#define FB_TCP_INFO 32
#define FB_TCP_MAXUNACKTIME 68
#define FB_TCPS_ESTABLISHED 4
#define FB_TCPS_TIME_WAIT 10
#define LX_TCP_USER_TIMEOUT 18
#define FB_ENOBUFS 55
#define FB_ECONNRESET 54
#define FB_SO_SNDBUF 0x1001
#define FB_SO_RCVBUF 0x1002
#define TIMEOUT_POLL_MS 20u
#define NS_PER_MS 1000000ull
#define BOUND_BUCKETS 256u                        /* guest-bound / native-bound port hash (rewrite_dest / rewrite_source) */
#define HOT_STRIPES 16u

/* Per-call counters: one cache line per stripe, the stripe picked from the calling thread, so concurrent callers do not write one shared line.  Summed by the readers. */
struct net_hot {
    lkl_u64 calls, errors, sent_bytes, received_bytes, irq_raises, irq_skips;
    lkl_u64 pad[2];
};

struct net_sock {
    lkl_u32 live, gen;
    unsigned slot;
    int family, type, protocol;                  /* guest values */
    int fd;
    void *fp, *so;
    int listening;                               /* 14.4: so_rcv/so_snd alias the solisten fields */
    int connecting;                              /* connect() returned EINPROGRESS and no outcome seen yet */
    int sticky_err;                              /* a native so_error already read (reading consumes it): GET_ERROR returns it */
    int shut_wr;                                 /* the guest shut down the write side */
    int user_timeout_ms;                         /* Linux's original value, regardless of host units */
    int timeout_software;
    lkl_u64 timeout_pending, timeout_progress;
    int timeout_active;
    lkl_u32 npend;                               /* listener: accepted-but-not-yet-handed-out connections */
    struct { int fd; void *fp; } pend[PEND_MAX];
    lkl_u8 guest_bound[128];
    lkl_u32 guest_bound_len;
    struct { int level, name, val; } kept[16];    /* values of accepted-and-dropped options (NET_OPT_KEEP / NET_OPT_MTU): what a getsockopt reads back */
    lkl_u32 nkept;
    lkl_u8 peer_nat[128] __attribute__((aligned(8)));         /* datagram socket: the native sockaddr it is connected to (0 length: not connected) */
    lkl_u32 peer_len;
    lkl_u8 native_bound[128] __attribute__((aligned(8)));     /* native sockaddr bytes (sa_len at 0) */
    lkl_u32 native_bound_len;
    /* Hash links of the guest-bound / native-bound lookups (table_lock): 1-based slot of the next socket in the bucket, 0 = end of chain. */
    lkl_u16 guest_next, native_next, guest_bucket, native_bucket;
    lkl_u32 tracked;                              /* bit 0: in the guest chain, bit 1: in the native chain */
    lkl_u32 charge[2];                            /* bytes of mbufs queued per direction (rcv, snd), part of N.buffered */
    lkl_u32 rx_bytes, streaming;                  /* received in the current window; streaming: the last window moved STREAM_BYTES */
    lkl_u64 rx_mark;                              /* the current window's start (RCV holder) */
    /* Written by every direct caller: kept off the line the upcalls read (slot, type, listening). */
    lkl_u32 pad_strand[12];
    lkl_u32 strand;                               /* ST_*: who is inside the socket (CAS, no lock) */
    lkl_u32 pad_end[13];
};

/* One record per native caller, held by TLS until the guest has stopped.
 * The worker never points into a caller's stack: DEAD may unwind that stack
 * while a queued call is still visible to the worker. */
struct net_call {
    struct net_call *next, *all_next;
    struct net_sock *owner;                       /* stable chunk address, even if its handle goes stale */
    struct net_sock *direct_owner;                /* released by TLS teardown if DEAD unwinds a native call */
    struct lkl_host_socket_request req;
    lkl_u8 address[128], option[256], local_address[128];
    lkl_u32 address_cap, option_cap, local_address_cap;
    lkl_u32 direct_mask;                          /* the ST_* bits `direct_owner` holds */
    struct net_call *free_next;                   /* records of exited threads, for the next new one */
    struct lkl_sem *done;
    lkl_u64 queued_ns;
    lkl_u64 enq_ns;                               /* OPS->time() at enqueue: the age of the oldest queued call (lkl_net_io_line) */
    lkl_u32 active, abandoned;
    int op, result;
};

static struct {
    struct net_sock *chunks[SOCK_CHUNKS];         /* lazy, type-stable until fini; only the census reads concurrently */
    lkl_u64 free_chunks, free_slots[SOCK_CHUNKS]; /* lowest available slot, including chunks not allocated yet */
    lkl_u16 guest_head[BOUND_BUCKETS], native_head[BOUND_BUCKETS]; /* 1-based slot heads of the port hash chains, table_lock */
    lkl_u32 nbound;                              /* sockets in the chains (atomic read: a lookup with none skips the lock) */
    lkl_u8 guest_ipv4[4];                        /* BOOT netdev_ipv4: the guest's eth0 address (0.0.0.0 = unknown) */
    lkl_u64 timeout_slots[SOCK_CHUNKS];         /* software timeouts, per-socket updates guarded by the strand */
    lkl_u64 timeout_check;
    unsigned timeout_count;
    void *timeout_lock;                         /* bitmap/check timestamp, never held over native calls */
    int irq;                                     /* registered guest irq (atomic) */
    struct lkl_host_socket_ready *ready;          /* guest-owned, published at IRQ registration */
    int src;                                     /* lkl-irq source id */
    void *qlock;                                 /* lkl_host_hlock: a few instructions, never unwinds the lkl-net thread under DEAD */
    void *table_lock;                            /* slot and bound-address summaries */
    struct net_call *qhead, *qtail;
    struct net_call *call_records, *call_free;
    struct lkl_tls_key *call_tls;
    lkl_u32 kick;                                /* moved before every enqueue */
    lkl_u32 timer_kick;                          /* worker 0's word when it has one of its own (deadlines, the ICMP proxy) */
    lkl_u32 irq_now;                             /* an arrival that must not wait for a batch claimed an arm bit since the last interrupt */
    lkl_u64 buffered;                            /* bytes queued in all guest sockets (SOCKET_BUDGET) */
    lkl_thread_t tids[64];
    unsigned nworkers;
    lkl_u32 active_workers;
    lkl_u32 up, stop, cancel_unstarted;
#ifdef LKL_HOST_TEST
    lkl_u64 dead_seen;                           /* bit per worker: DEAD cleanup reached */
#endif
    struct lkl_net_stats st;
    struct net_hot hot[HOT_STRIPES];
    struct {                                     /* stall diagnostics, counters only (printed by lkl_net_dump on SNAPF_THREADS) */
        lkl_u64 irq_fn, irq_skip, trigger, trigger_err;
        int last_trigger_err;
    } dbg;
    lkl_u32 hist[16][128];                       /* failed calls by op and Linux errno (diagnostic, emitted once at fini) */
#if LKL_TARGET_NET_ICMP
    struct net_icmp *icmp;                       /* the ICMP echo proxy (net_icmp.inc), NULL when its block could not be allocated */
    int icmp_src;                                /* its irq source id */
#endif
} N;

/* Census readers pin all published chunks until fini. Outside N so zero(&N) cannot reset a live pin. */
static lkl_u32 net_dump_refs;
/* Generation survives zero(&N): a caller admitted before a completed teardown
 * cannot join a later incarnation if its admission CAS loses the race. Bit 0
 * admits calls; bits 1..31 count calls; the upper half identifies the lifetime. */
static lkl_u64 net_call_admission;

#define ST_ADD(f, n) __atomic_add_fetch(&N.st.f, (n), __ATOMIC_RELAXED)
#define ST_SUB(f, n) __atomic_sub_fetch(&N.st.f, (n), __ATOMIC_RELAXED)

static struct net_hot *
hot_stripe(void)
{
    uintptr_t x = (uintptr_t)lkl_host_curthread();

    x ^= x >> 13;
    x *= 0x9E3779B1u;
    return &N.hot[(x >> 24) & (HOT_STRIPES - 1u)];
}

#define HOT_ADD(f, n) __atomic_add_fetch(&hot_stripe()->f, (n), __ATOMIC_RELAXED)

static lkl_u64
hot_sum(size_t off)
{
    lkl_u64 total = 0;
    unsigned i;

    for (i = 0; i < HOT_STRIPES; i++)
        total += __atomic_load_n((lkl_u64 *)((char *)&N.hot[i] + off), __ATOMIC_RELAXED);
    return total;
}
#define HOT_SUM(f) hot_sum(offsetof(struct net_hot, f))

/* Fields of the native socket that change under its sockbuf / socket lock and are read here without it (readiness): explicit relaxed loads. */
#define SOCK_LD16(p) __atomic_load_n((const lkl_u16 *)(p), __ATOMIC_RELAXED)
#define SOCK_LD32(p) __atomic_load_n((const lkl_u32 *)(p), __ATOMIC_RELAXED)
#define SOCK_LD64(p) __atomic_load_n((const lkl_u64 *)(p), __ATOMIC_RELAXED)

static void
zero(void *d, unsigned long n)
{
    unsigned char *p = d;

    while (n--)
        *p++ = 0;
}

static void
copy(void *d, const void *s, unsigned long n)
{
    unsigned char *dd = d;
    const unsigned char *ss = s;

    while (n--)
        *dd++ = *ss++;
}

static int
nerr(int fb_errno)
{
    return fb_errno == 0 ? 0 : -lkl_net_errno_to_linux(fb_errno);
}

static void *
cur_td(void)
{
    return lkl_host_curthread();
}

static long
td_rv0(void *td)
{
    return *(volatile long *)((char *)td + KB->thread_td_retval);
}

/* ---- table ----------------------------------------------------------------------- */

static unsigned long
make_handle(lkl_u32 idx, lkl_u32 gen)
{
    return ((unsigned long)gen << 32) | (unsigned long)(idx + 1u);
}

static struct net_sock *
lookup(unsigned long handle)
{
    lkl_u32 idx, gen;
    struct net_sock *chunk, *s;

    if ((lkl_u32)handle == 0)
        return NULL;
    idx = (lkl_u32)handle - 1u;
    gen = (lkl_u32)(handle >> 32);
    if (idx >= SOCK_LIMIT)
        return NULL;
    chunk = __atomic_load_n(&N.chunks[idx / SOCK_CHUNK], __ATOMIC_ACQUIRE);
    if (chunk == NULL)
        return NULL;
    s = &chunk[idx % SOCK_CHUNK];
    return __atomic_load_n(&s->live, __ATOMIC_ACQUIRE) == 1 && s->gen == gen ? s : NULL;
}

static int
slot_alloc(int family, int type, int protocol, unsigned long *handle, struct net_sock **out)
{
    unsigned word, bit;
    struct net_sock *chunk, *s, *spare = NULL;
    lkl_u32 live;

    /* table_lock is a mutex nobody may sleep under (the allocator sleeps; a waiter on a sleeping owner panics the host): allocate the block outside it and
     * publish it under it. */
    for (;;) {
        lkl_host_hlock_lock(N.table_lock);
        if (N.free_chunks == 0) {
            ST_ADD(slots_full, 1);
            lkl_host_hlock_unlock(N.table_lock);
            if (spare != NULL)
                OPS->mem_free(spare);
            return -LX_EMFILE;
        }
        word = __builtin_ctzll(N.free_chunks);
        chunk = N.chunks[word];
        if (chunk != NULL)
            break;
        if (spare != NULL) {
            chunk = spare;
            spare = NULL;
            N.free_slots[word] = ~0ull;
            __atomic_store_n(&N.chunks[word], chunk, __ATOMIC_RELEASE);
            break;
        }
        lkl_host_hlock_unlock(N.table_lock);
        spare = OPS->mem_alloc(sizeof(*spare) * SOCK_CHUNK);
        if (spare == NULL)
            return -LX_ENOMEM;
        zero(spare, sizeof(*spare) * SOCK_CHUNK);
    }
    bit = __builtin_ctzll(N.free_slots[word]);
    N.free_slots[word] &= ~(1ull << bit);
    if (N.free_slots[word] == 0)
        N.free_chunks &= ~(1ull << word);
    s = &chunk[bit];
    s->slot = word * SOCK_CHUNK + bit;
    s->gen++;
    if (s->gen == 0)
        s->gen = 1;
    s->family = family;
    s->type = type;
    s->protocol = protocol;
    s->guest_bound_len = 0;
    s->native_bound_len = 0;
    s->nkept = 0;       /* keep no options from the previous lifetime */
    s->peer_len = 0;
    s->fd = -1;
    s->fp = s->so = NULL;
    s->listening = 0;
    s->connecting = s->sticky_err = s->shut_wr = 0;
    s->user_timeout_ms = s->timeout_software = 0;
    s->timeout_active = 0;
    s->npend = 0;
    s->rx_bytes = s->streaming = 0;
    s->rx_mark = 0;
    *handle = make_handle(s->slot, s->gen);
    *out = s;
    __atomic_store_n(&s->live, 1, __ATOMIC_RELEASE);
    live = ST_ADD(sockets_live, 1);
    if (live > __atomic_load_n(&N.st.sockets_peak, __ATOMIC_RELAXED))
        __atomic_store_n(&N.st.sockets_peak, live, __ATOMIC_RELAXED);
    lkl_host_hlock_unlock(N.table_lock);
    if (spare != NULL)
        OPS->mem_free(spare);
    return 0;
}

/* Guest socket memory: each direction's queued mbuf bytes, as last seen under its sockbuf lock or after a call that moved data. */
static void
net_charge(struct net_sock *s, int snd, lkl_u32 bytes)
{
    lkl_u32 old = __atomic_exchange_n(&s->charge[snd], bytes, __ATOMIC_RELAXED);

    if (old != bytes)
        __atomic_add_fetch(&N.buffered, (lkl_u64)bytes - (lkl_u64)old, __ATOMIC_RELAXED);
}

static void
net_charge_so(struct net_sock *s, int snd)
{
    if (KB->sockbuf_sb_lowat != LKL_KABI_ABSENT && s->so != NULL && !s->listening)
        net_charge(s, snd, SOCK_LD32((const char *)s->so + (snd ? KB->socket_so_snd : KB->socket_so_rcv) + KB->sockbuf_sb_mbcnt));
}

/* The consumed pending socket error: send, receive and poll run at the same time and each error is handed out once. */
static int
take_sticky(struct net_sock *s)
{
    return __atomic_exchange_n(&s->sticky_err, 0, __ATOMIC_ACQ_REL);
}

static int
peek_sticky(const struct net_sock *s)
{
    return __atomic_load_n(&s->sticky_err, __ATOMIC_ACQUIRE);
}

static void
park_sticky(struct net_sock *s, int e)
{
    __atomic_store_n(&s->sticky_err, e, __ATOMIC_RELEASE);
}

static void
timeout_disarm(struct net_sock *s)
{
    unsigned word = s->slot / SOCK_CHUNK;

    lkl_host_hlock_lock(N.timeout_lock);
    if (s->timeout_active) {
        N.timeout_slots[word] &= ~(1ull << (s->slot % SOCK_CHUNK));
        s->timeout_active = 0;
        N.timeout_count--;
    }
    lkl_host_hlock_unlock(N.timeout_lock);
}

/* ---- slot strands and the bound-address hash ---------------------------------------------------------------- */

#define ST_SND     1u                            /* a send */
#define ST_RCV     2u                            /* a receive */
#define ST_CTL     4u                            /* options, shutdown, names, ioctl */
#define ST_EXCL    8u                            /* alone: close, bind, connect, listen, accept, a listener's poll */
#define ST_RETIRED 16u                           /* closed: the slot waits for its holder */
#define ST_WANT    32u                           /* an exclusive call was told BUSY: nothing new enters until it got in */
#define ST_READER  0x100u                        /* one of any number of polls */

/* Take the parts of the socket `mask` names (ST_READER: one more reader), lock-free.  0: taken by someone else; the caller never waits for it.
 * A refused ST_EXCL leaves ST_WANT behind, so steady polls and reads cannot starve a close or connect: its caller must come back (BUSY says so). */
static int
strand_claim(struct net_sock *s, lkl_u32 mask)
{
    lkl_u32 old = __atomic_load_n(&s->strand, __ATOMIC_RELAXED), new;

    for (;;) {
        if (mask == ST_EXCL) {
            if ((old & ~ST_WANT) != 0) {
                if (!(old & (ST_WANT | ST_RETIRED)) &&
                    !__atomic_compare_exchange_n(&s->strand, &old, old | ST_WANT, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
                    continue;
                return 0;
            }
            new = ST_EXCL;
        } else {
            if (old & (ST_EXCL | ST_WANT | ST_RETIRED | (mask == ST_READER ? 0 : mask)))
                return 0;
            new = mask == ST_READER ? old + ST_READER : old | mask;
        }
        if (__atomic_compare_exchange_n(&s->strand, &old, new, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
            return 1;
    }
}

static struct net_sock *
sock_at(unsigned idx)                                 /* zero-based slot of an allocated chunk */
{
    return &N.chunks[idx / SOCK_CHUNK][idx % SOCK_CHUNK];
}

static unsigned
bound_bucket(lkl_u8 hi, lkl_u8 lo)                    /* a port, as its two network-order bytes */
{
    return ((unsigned)lo ^ ((unsigned)hi * 7u)) & (BOUND_BUCKETS - 1u);
}

static void
chain_unlink(lkl_u16 *head, int native, struct net_sock *s)
{
    lkl_u16 *link = &head[native ? s->native_bucket : s->guest_bucket];

    while (*link != 0) {
        struct net_sock *c = sock_at(*link - 1u);

        if (c == s) {
            *link = native ? s->native_next : s->guest_next;
            return;
        }
        link = native ? &c->native_next : &c->guest_next;
    }
}

static void
untrack_binding(struct net_sock *s)                   /* table_lock held */
{
    if (s->tracked == 0)
        return;
    if (s->tracked & 1u)
        chain_unlink(N.guest_head, 0, s);
    if (s->tracked & 2u)
        chain_unlink(N.native_head, 1, s);
    s->tracked = 0;
    __atomic_store_n(&N.nbound, N.nbound - 1u, __ATOMIC_RELEASE);
}

static void
track_binding(struct net_sock *s)                     /* table_lock held; idempotent, re-keys after a second bind */
{
    untrack_binding(s);
    if (s->guest_bound_len < 4)
        return;
    s->guest_bucket = (lkl_u16)bound_bucket(s->guest_bound[2], s->guest_bound[3]);
    s->guest_next = N.guest_head[s->guest_bucket];
    N.guest_head[s->guest_bucket] = (lkl_u16)(s->slot + 1u);
    s->tracked = 1u;
    if (s->native_bound_len >= 4) {
        s->native_bucket = (lkl_u16)bound_bucket(s->native_bound[2], s->native_bound[3]);
        s->native_next = N.native_head[s->native_bucket];
        N.native_head[s->native_bucket] = (lkl_u16)(s->slot + 1u);
        s->tracked |= 2u;
    }
    __atomic_store_n(&N.nbound, N.nbound + 1u, __ATOMIC_RELEASE);
}

/* A retired slot returns to the free list once nothing runs on it and no queued call names it; exactly one caller wins the CAS. */
static void
slot_release(struct net_sock *s)
{
    unsigned word = s->slot / SOCK_CHUNK;
    lkl_u32 expect = ST_RETIRED;

    /* A call refused while the closing one held the socket left ST_WANT: its retry finds the handle gone. */
    while (!__atomic_compare_exchange_n(&s->strand, &expect, 0, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
        if ((expect & ~ST_WANT) != ST_RETIRED)
            return;
    lkl_host_hlock_lock(N.table_lock);
    N.free_slots[word] |= 1ull << (s->slot % SOCK_CHUNK);
    N.free_chunks |= 1ull << word;
    lkl_host_hlock_unlock(N.table_lock);
}

static void
strand_release(struct net_sock *s, lkl_u32 mask)
{
    lkl_u32 new = mask == ST_READER ? __atomic_sub_fetch(&s->strand, ST_READER, __ATOMIC_SEQ_CST)
                                    : __atomic_and_fetch(&s->strand, ~mask, __ATOMIC_SEQ_CST);

    if ((new & ~ST_WANT) == ST_RETIRED)
        slot_release(s);
}

static void
slot_free(struct net_sock *s)
{
    timeout_disarm(s);
    net_charge(s, 0, 0);
    net_charge(s, 1, 0);
    lkl_host_hlock_lock(N.table_lock);
    __atomic_store_n(&s->live, 0, __ATOMIC_RELEASE);
    untrack_binding(s);
    s->guest_bound_len = s->native_bound_len = 0;
    lkl_host_hlock_unlock(N.table_lock);
    ST_SUB(sockets_live, 1);
    /* The caller usually holds the socket (close): the slot is then freed by its strand_release. */
    if (__atomic_fetch_or(&s->strand, ST_RETIRED, __ATOMIC_SEQ_CST) == 0)
        slot_release(s);
}

static void
free_chunks(void)
{
    unsigned i;

    for (i = 0; i < SOCK_CHUNKS; i++)
        if (N.chunks[i] != NULL)
            OPS->mem_free(N.chunks[i]);
}

/* Count native admission failures separately from registry exhaustion. */
static void
note_fd_pressure(int error)
{
    if (error == 24 /* EMFILE */ || error == 23 /* ENFILE */)
        ST_ADD(native_fd_full, 1);
}

/*
 * Called with this direction's sockbuf lock held. Follow native
 * soreadable/sowriteable's sbavail/sbspace checks, including both send-space
 * limits and SB_STOP. Exceptional states need the native poll's side effects
 * (SO_ERROR, FIN, urgent data), so advertise their bits but require a probe.
 */
static lkl_u32
net_sockbuf_mask(void *so, const struct net_sock *s, int snd)
{
    char *sock = so;
    /* A boot-time sopoll displacement mismatch disables every exact upcall
     * read.  Re-probe through the native socket operations; never dereference
     * an absent field. */
    if (KB->sockbuf_sb_lowat == LKL_KABI_ABSENT)
        return LKL_HOST_SOCKET_READY_UNKNOWN;
    char *sb = sock + (snd ? KB->socket_so_snd : KB->socket_so_rcv);
    lkl_u16 state = SOCK_LD16(sb + KB->sockbuf_sb_state);
    lkl_u16 flags = SOCK_LD16(sb + KB->sockbuf_sb_flags);
    lkl_u16 error = SOCK_LD16(sock + KB->socket_so_error);
    lkl_u32 mask = 0;

    if (KB->socket_so_rerror != LKL_KABI_ABSENT &&
        SOCK_LD32(sock + KB->socket_so_rerror))
        error = 1;
    if (!snd) {
        lkl_u32 available = SOCK_LD32(sb + KB->sockbuf_sb_acc);
        lkl_u32 lowat = SOCK_LD32(sb + KB->sockbuf_sb_lowat);

        if (available >= lowat || (state & 0x20) || error ||
            (s->type == LX_SOCK_DGRAM && SOCK_LD32(sb + KB->sockbuf_sb_mbcnt) != 0))   /* a zero-length datagram has no bytes but a record */
            mask |= LKL_HOST_SOCKET_READABLE;
        if (state & 0x20)
            mask |= 0x2000; /* EPOLLRDHUP: let native poll classify HUP */
        if (flags & 0x4000) /* FreeBSD 14 SB_SPLICED */
            mask |= LKL_HOST_SOCKET_READY_UNKNOWN;
        if ((state & 0x40) || /* SBS_RCVATMARK */
            SOCK_LD64(sock + KB->socket_so_oobmark))
            mask |= LKL_HOST_SOCKET_READY_UNKNOWN;
    } else {
        lkl_u32 hiwat = SOCK_LD32(sb + KB->sockbuf_sb_hiwat);
        lkl_u32 claimed = SOCK_LD32(sb + KB->sockbuf_sb_ccc);
        lkl_u32 mbmax = SOCK_LD32(sb + KB->sockbuf_sb_mbmax);
        lkl_u32 mbcnt = SOCK_LD32(sb + KB->sockbuf_sb_mbcnt);
        lkl_u32 lowat = SOCK_LD32(sb + KB->sockbuf_sb_lowat);
        lkl_u16 so_state = SOCK_LD16(sock + KB->socket_so_state);
        int space = (int)(hiwat - claimed);
        int mbspace = (int)(mbmax - mbcnt);

        if (space > mbspace)
            space = mbspace;
        if (((flags & 0x1000) == 0 && space >= (int)lowat &&
             (s->type == LX_SOCK_DGRAM || (so_state & 0x2))) ||
            (state & 0x10) || error)
            mask |= LKL_HOST_SOCKET_WRITABLE;
    }
    if (error)
        mask |= LKL_HOST_SOCKET_ERROR;
    if (error || (state & (snd ? 0x10 : 0x20)))
        mask |= LKL_HOST_SOCKET_READY_UNKNOWN;
    return mask;
}

/*
 * One direction's state after a SENDMSG/RECVMSG, for the guest's ready cache (request.post_mask).  Read without the sockbuf lock: every later change reaches the
 * guest as an upcall that advances that direction's generation, and the guest applies the word only while the generation is the one it sampled before the call.
 * 0 (no information) for everything net_sockbuf_mask cannot answer exactly, and for sockets whose poll result depends on bridge state (connecting, a parked error).
 */
static lkl_u32
net_post_mask(const struct net_sock *s, int snd)
{
    lkl_u32 m;

    if (KB->sockbuf_sb_lowat == LKL_KABI_ABSENT || __atomic_load_n(&N.ready, __ATOMIC_ACQUIRE) == NULL ||
        s->listening || s->so == NULL || s->fd < 0 || s->connecting || peek_sticky(s) != 0)
        return 0;
    m = net_sockbuf_mask(s->so, s, snd);
    if (m & (LKL_HOST_SOCKET_READY_UNKNOWN | LKL_HOST_SOCKET_ERROR | 0x2000 /* FB_EPOLLRDHUP */))
        return 0;
    return LKL_HOST_SOCKET_POST_VALID | (m & (LKL_HOST_SOCKET_READABLE | LKL_HOST_SOCKET_WRITABLE));
}

/*
 * readiness upcall: sockbuf lock held, never sleeps, never takes the lease.  The generation always advances (the guest's cache and the post-call masks
 * depend on it).  The guest interrupt is raised only for a direction whose one-shot arm bit it can clear: the guest arms a direction when it has seen
 * it not ready, then re-reads the generation.  Dekker pair: here generation++ ; full barrier ; read arm.  Guest: set arm ; full barrier ; read generation.
 * Either the guest sees the new generation or this upcall sees the arm bit.
 */
static int
net_upcall(void *so, void *arg, int waitflag)
{
    struct lkl_host_socket_ready *ready = __atomic_load_n(&N.ready, __ATOMIC_ACQUIRE);
    uintptr_t tagged = (uintptr_t)arg;
    struct net_sock *s = (struct net_sock *)(tagged & ~(uintptr_t)1);
    unsigned slot = s->slot;
    unsigned word = slot / SOCK_CHUNK;
    lkl_u64 bit = 1ull << (slot % SOCK_CHUNK);
    int snd = (int)(tagged & 1);
    lkl_u32 generation = 0, mask = 0;
    int raise = 0;

    (void)waitflag;
    if (ready != NULL) {
        unsigned long long *arm = snd ? ready->snd_arm : ready->rcv_arm;

        mask = s->listening || so == NULL ? LKL_HOST_SOCKET_READY_UNKNOWN :
               net_sockbuf_mask(so, s, snd);
        if (so != NULL)
            net_charge_so(s, snd);
        if (snd) {
            __atomic_store_n(&ready->snd_mask[slot], mask, __ATOMIC_RELEASE);
            generation = __atomic_add_fetch(&ready->snd_gen[slot], 1, __ATOMIC_SEQ_CST);
        } else {
            __atomic_store_n(&ready->rcv_mask[slot], mask, __ATOMIC_RELEASE);
            generation = __atomic_add_fetch(&ready->rcv_gen[slot], 1, __ATOMIC_SEQ_CST);
        }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        /* The one-shot bit is claimed only by a change that satisfies the arming side: an ACK that leaves the send buffer below its low-water mark,
         * or data below the receive one, would consume it and leave the waiter with nothing to raise the next interrupt. */
        if ((mask & (snd ? LKL_HOST_SOCKET_WRITABLE | LKL_HOST_SOCKET_ERROR | LKL_HOST_SOCKET_READY_UNKNOWN :
                     LKL_HOST_SOCKET_READABLE | LKL_HOST_SOCKET_ERROR | LKL_HOST_SOCKET_READY_UNKNOWN | 0x2000 /* RDHUP */)) &&
            (__atomic_load_n(&arm[word], __ATOMIC_SEQ_CST) & bit) &&
            (__atomic_fetch_and(&arm[word], ~bit, __ATOMIC_SEQ_CST) & bit)) {
            if (snd || !__atomic_load_n(&s->streaming, __ATOMIC_RELAXED) ||
                (mask & (LKL_HOST_SOCKET_ERROR | LKL_HOST_SOCKET_READY_UNKNOWN)))
                __atomic_store_n(&N.irq_now, 1, __ATOMIC_RELEASE);
            __atomic_fetch_or(&ready->slots[word], bit, __ATOMIC_RELEASE);
            /* If a drain took the slot bit early, the new summary bit can be
             * empty. If it missed the slot, this OR schedules the next drain. */
            if (__atomic_fetch_or(&ready->words, 1ull << word, __ATOMIC_ACQ_REL) == 0) {
                HOT_ADD(irq_raises, 1);
                raise = 1;
                lkl_host_irq_raise(__atomic_load_n(&N.src, __ATOMIC_RELAXED));
            }
        } else {
            HOT_ADD(irq_skips, 1);
        }
    }
    if (lkl_pf_active()) {
        lkl_u64 now = lkl_pf_now_ns();

        if (lkl_pf_on(now))
            lkl_pf_rec(0x705, lkl_pf_btid(), now, now, slot, snd,
                       (lkl_u64)(raise != 0) | ((lkl_u64)generation << 1));
    }
    return 0;
}

static void
net_irq_fn(void *unused)                        /* lkl-irq kthread */
{
    int irq = __atomic_load_n(&N.irq, __ATOMIC_ACQUIRE);
    int e;
    lkl_u64 ft0;

    (void)unused;
    __atomic_add_fetch(&N.dbg.irq_fn, 1, __ATOMIC_RELAXED);
    if (irq <= 0) {
        __atomic_add_fetch(&N.dbg.irq_skip, 1, __ATOMIC_RELAXED);
        return;
    }
    __atomic_add_fetch(&N.dbg.trigger, 1, __ATOMIC_RELAXED);
    /* Only streaming sockets' arrivals so far: give the stream IRQ_BATCH_NS to queue more, so one interrupt and one receive take them all.  The source's
     * words stay set meanwhile, so nothing raises again; anything else that arrives waits at most that long. */
    if (!__atomic_exchange_n(&N.irq_now, 0, __ATOMIC_ACQ_REL))
        (void)KI->pause_sbt("lklnirq", (lkl_s64)((IRQ_BATCH_NS << 32) / 1000000000ull), 0, 0);
    ft0 = lkl_ft_tsc();
    e = lkl_trigger_irq(irq);
    LKL_FT_END("irq.sock", ft0);                 /* function timers: the lkl-irq thread running the guest's host-socket interrupt (lease + handler) */
    if (e != 0) {
        __atomic_add_fetch(&N.dbg.trigger_err, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&N.dbg.last_trigger_err, e, __ATOMIC_RELAXED);
    }
}

/* Bind the descriptor's socket to this slot and arm the upcalls. */
static int
attach(struct net_sock *s, int fd, void *fp)
{
    void *td = cur_td();
    int e;

    if (fp == NULL) {
        e = KI->fget(td, fd, NULL, &fp);
        if (e != 0)
            return e;
    }
    s->fd = fd;
    s->fp = fp;
    s->so = *(void **)((char *)fp + KB->file_f_data);
    KI->soupcall_set(s->so, SB_RCV, net_upcall, s);
    KI->soupcall_set(s->so, SB_SND, net_upcall, (char *)s + 1);
    ST_ADD(upcalls_armed, 2);
    return 0;
}

static int
detach_close(struct net_sock *s)
{
    void *td = cur_td();
    int e;

    if (s->listening) {
        KI->solisten_upcall_set(s->so, NULL, NULL);          /* never soupcall_clear on a listener */
        ST_SUB(upcalls_armed, 1);
        while (s->npend != 0) {                              /* connections accepted for READABLE but never handed out */
            s->npend--;
            (void)KI->kern_close(td, s->pend[s->npend].fd);
            lkl_fd_acct_close(LKL_FA_SOCK);
            KI->fdrop(s->pend[s->npend].fp, td);
        }
    } else {
        KI->soupcall_clear(s->so, SB_RCV);
        KI->soupcall_clear(s->so, SB_SND);
        ST_SUB(upcalls_armed, 2);
    }
    e = KI->kern_close(td, s->fd);
    lkl_fd_acct_close(LKL_FA_SOCK);
    KI->fdrop(s->fp, td);
    s->fd = -1;
    s->fp = s->so = NULL;
    return e;
}

/* ---- address rewriting (socket_passthrough.c rules) ---------------------------------- */

static int
guest_match(const struct net_sock *s, const lkl_u8 *addr, lkl_u32 len)
{
    unsigned short fam_b, fam;
    static const lkl_u8 zero16[16];

    if (s->guest_bound_len < 4 || len < 4)
        return 0;
    copy(&fam_b, s->guest_bound, 2);
    copy(&fam, addr, 2);
    if (fam_b != fam || s->guest_bound[2] != addr[2] || s->guest_bound[3] != addr[3])
        return 0;
    if (fam == LX_AF_INET && s->guest_bound_len >= 8) {
        const lkl_u8 *b = s->guest_bound + 4;

        return (b[0] | b[1] | b[2] | b[3]) == 0 || (b[0] == addr[4] && b[1] == addr[5] && b[2] == addr[6] && b[3] == addr[7]);
    }
    if (fam == LX_AF_INET6 && s->guest_bound_len >= 24) {
        unsigned i;

        for (i = 0; i < 16; i++)
            if (s->guest_bound[8 + i] != zero16[i])
                break;
        if (i == 16)
            return 1;
        for (i = 0; i < 16; i++)
            if (s->guest_bound[8 + i] != addr[8 + i])
                return 0;
        return 1;
    }
    return 0;
}

static int
same_native(const lkl_u8 *a, lkl_u32 al, const lkl_u8 *b, lkl_u32 bl)
{
    lkl_u32 i, n;

    if (al != bl || a[1] != b[1])
        return 0;
    n = a[1] == FB_AF_INET ? 8 : a[1] == FB_AF_INET6 ? 28 : 0;
    if (n == 0)
        return 0;
    for (i = 2; i < n; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

/* Rewrite a guest destination (already converted to native) to the native
 * endpoint of a guest socket bound to it; wildcards become loopback.  The
 * candidates are the sockets bound to the destination's port (hash chain);
 * the lowest slot wins, as the old walk over every bound socket did. */
static void
rewrite_dest(int type, const void *guest, lkl_u32 glen, lkl_u8 *fb, lkl_u32 *fblen)
{
    if (glen >= 4 && __atomic_load_n(&N.nbound, __ATOMIC_ACQUIRE) != 0) {
        const lkl_u8 *g = guest;
        const struct net_sock *best = NULL;
        unsigned idx;

        lkl_host_hlock_lock(N.table_lock);
        for (idx = N.guest_head[bound_bucket(g[2], g[3])]; idx != 0; ) {
            const struct net_sock *c = sock_at(idx - 1u);

            if (c->type == type && c->native_bound_len != 0 && guest_match(c, guest, glen) &&
                (best == NULL || c->slot < best->slot))
                best = c;
            idx = c->guest_next;
        }
        if (best != NULL) {
            copy(fb, best->native_bound, best->native_bound_len);
            *fblen = best->native_bound_len;
            if (fb[1] == FB_AF_INET) {
                if ((fb[4] | fb[5] | fb[6] | fb[7]) == 0) {
                    fb[4] = 127; fb[5] = 0; fb[6] = 0; fb[7] = 1;
                }
            } else if (fb[1] == FB_AF_INET6) {
                lkl_u32 j;

                for (j = 8; j < 24 && fb[j] == 0; j++)
                    ;
                if (j == 24) {
                    zero(fb + 8, 16);
                    fb[23] = 1;
                }
            }
            lkl_host_hlock_unlock(N.table_lock);
            return;
        }
        lkl_host_hlock_unlock(N.table_lock);
    }
    if (fb[1] == FB_AF_INET && fb[4] == 127) {   /* guest loopback aliases need not exist natively */
        fb[5] = 0; fb[6] = 0; fb[7] = 1;
    }
}

static void
rewrite_source(int type, const lkl_u8 *fb, lkl_u32 fblen, void *guest, lkl_u32 *glen)
{
    if (fblen >= 4 && __atomic_load_n(&N.nbound, __ATOMIC_ACQUIRE) != 0) {
        const struct net_sock *best = NULL;
        unsigned idx;

        lkl_host_hlock_lock(N.table_lock);
        for (idx = N.native_head[bound_bucket(fb[2], fb[3])]; idx != 0; ) {
            const struct net_sock *c = sock_at(idx - 1u);

            if (c->type == type && same_native(c->native_bound, c->native_bound_len, fb, fblen) &&
                (best == NULL || c->slot < best->slot))
                best = c;
            idx = c->native_next;
        }
        if (best != NULL) {
            lkl_u32 n = best->guest_bound_len < *glen ? best->guest_bound_len : *glen;

            copy(guest, best->guest_bound, n);
            *glen = best->guest_bound_len;
            lkl_host_hlock_unlock(N.table_lock);
            return;
        }
        lkl_host_hlock_unlock(N.table_lock);
    }
    (void)lkl_net_sockaddr_to_linux(fb, fblen, guest, glen);
}

/* ---- operations --------------------------------------------------------------------------- */

/* ::ffff:a.b.c.d (16 address bytes) */
static int
v4mapped(const lkl_u8 *a)
{
    lkl_u32 i;

    for (i = 0; i < 10; i++)
        if (a[i] != 0)
            return 0;
    return a[10] == 0xff && a[11] == 0xff;
}

static int
memeq(const void *a, const void *b, unsigned long n)
{
    const lkl_u8 *x = a, *y = b;

    while (n-- != 0)
        if (*x++ != *y++)
            return 0;
    return 1;
}

#define FB_TCP_NODELAY 1
#define FB_EPOLLRDHUP 0x2000
#define FB_EPOLLPRI 0x2

static int timeout_set(struct net_sock *s, int ms);
static void timeout_sent(struct net_sock *s, unsigned sent);
static void net_kick(void);
static void net_kick_all(void);
static void net_kick_timer(void);

static int
so_setopt(struct net_sock *s, int level, int name, const void *val, unsigned len)
{
    return KI->so_setsockopt(s->so, level, name, val, len, cur_td());
}

/* SO_SNDBUF / SO_RCVBUF: a size the host refuses (FreeBSD's sbreserve answers ENOBUFS above its limits) is retried halved, so the socket gets the largest it takes. */
static int
set_buffer(struct net_sock *s, int name, int value)
{
    int e;

    for (;;) {
        e = so_setopt(s, FB_SOL_SOCKET, name, &value, sizeof(value));
        if (e != FB_ENOBUFS || value <= 4096)
            return e;
        value /= 2;
    }
}

/* A new socket: datagrams get Linux's default buffers (FreeBSD's are 9 KiB to send and 42 KiB to receive); once guest sockets hold SOCKET_BUDGET bytes, new ones get small fixed buffers. */
static void
size_buffers(struct net_sock *s)
{
    int over = __atomic_load_n(&N.buffered, __ATOMIC_RELAXED) > SOCKET_BUDGET;

    if (s->type == LX_SOCK_DGRAM) {
        (void)set_buffer(s, FB_SO_SNDBUF, over ? BUDGET_DGRAM_SEND : DGRAM_DEFAULT_BUF);
        (void)set_buffer(s, FB_SO_RCVBUF, over ? BUDGET_BUF : DGRAM_DEFAULT_BUF);
    } else if (over) {
        (void)set_buffer(s, FB_SO_SNDBUF, BUDGET_BUF);
        (void)set_buffer(s, FB_SO_RCVBUF, BUDGET_BUF);
    }
}

/*
 * Every TCP socket the core owns runs with TCP_NODELAY.  Linux's receiver ACKs as soon as the application has read the data (quickack / ICSK_ACK_PUSHED), which hides
 * Nagle's wait for an ACK; FreeBSD's receiver sits on the delayed-ACK timer instead, so one-way small writes (LTP send02: 1000 x send(16)) ran at 25 segments/s on loopback
 * (39.6 ms each).  The guest still sees TCP_NODELAY as it set it (default off): kept_set/kept_get in op_setopt/op_getopt.  The global net.inet.tcp.delayed_ack is the host's.
 */
static void
tcp_nodelay_on(int fd)
{
    int one = 1;

    (void)KI->kern_setsockopt(cur_td(), fd, FB_IPPROTO_TCP, FB_TCP_NODELAY, &one, UIOSEG_SYS, sizeof(one));
}

static int
op_create(struct lkl_host_socket_request *r)
{
    void *td = cur_td();
    int fam = lkl_net_family_to_native(r->family), type = lkl_net_type_to_native(r->type), e;
    struct net_sock *s;

    if (fam < 0 || type < 0)
        return -LX_EPROTONOSUPPORT;
    if ((fam == FB_AF_INET || fam == FB_AF_INET6) && r->protocol == 132)  /* IPPROTO_SCTP (the same number on both): FreeBSD 11.4 has SCTP built in, 14.4 does not, and none of the Linux
                                                                           * SCTP interface (sctp_sndrcvinfo / SCTP_* cmsgs, one-to-many sockets, sockaddr arrays) is translated: Linux without SCTP says EPROTONOSUPPORT, so
                                                                           * every tier does (python's test_socket skips its SCTP tests; on 11.4 only the data path failed) */
        return -LX_EPROTONOSUPPORT;
    e = KI->kern_socket(td, fam, type | FB_SOCK_NONBLOCK, r->protocol);
    if (e != 0) {
        note_fd_pressure(e);
        return nerr(e);
    }
    {
        int fd = (int)td_rv0(td);

        lkl_fd_acct_open(LKL_FA_SOCK);
        if (type == FB_SOCK_STREAM && (fam == FB_AF_INET || fam == FB_AF_INET6))
            tcp_nodelay_on(fd);
        if (fam == FB_AF_INET6) {
            /* Linux's default is IPV6_V6ONLY = 0 (net.ipv6.bindv6only): an AF_INET6 socket also speaks IPv4, a connect to ::ffff:a.b.c.d goes out as IPv4,
             * a [::] listener accepts IPv4 clients (Java and many daemons rely on it).  FreeBSD's default is 1 (net.inet6.ip6.v6only) and it answers a v4-mapped
             * connect/sendto with EINVAL.  Set the Linux default here; a guest IPV6_V6ONLY setsockopt later still overrides it (op_setopt). */
            int off = 0;

            (void)KI->kern_setsockopt(td, fd, FB_IPPROTO_IPV6, FB_IPV6_V6ONLY, &off, UIOSEG_SYS, sizeof(off));
        }

        e = slot_alloc(r->family, r->type, r->protocol, &r->result_handle, &s);
        if (e != 0) {
            (void)KI->kern_close(td, fd);
            lkl_fd_acct_close(LKL_FA_SOCK);
            return e;
        }
        e = attach(s, fd, NULL);
        if (e != 0) {
            slot_free(s);
            (void)KI->kern_close(td, fd);
            lkl_fd_acct_close(LKL_FA_SOCK);
            return nerr(e);
        }
        size_buffers(s);
    }
    ST_ADD(created, 1);
    return 0;
}

static int
op_close(struct net_sock *s)
{
    int e = s->fd >= 0 ? detach_close(s) : 0;

    slot_free(s);
    ST_ADD(closed, 1);
    return nerr(e);
}

/* The local (peer 0) or remote name, from the socket: any thread.  *len: the sockaddr's sa_len. */
static int
so_name(struct net_sock *s, int peer, void **sa, unsigned *len)
{
    int e = KI->so_sockaddr(s->so, peer, sa);

    if (e == 0 && *sa == NULL)
        e = FB_ENOTCONN;
    if (e == 0)
        *len = *(const lkl_u8 *)*sa;
    return e;
}

static int
save_native_name(struct net_sock *s)
{
    void *sa = NULL;
    unsigned len;
    int e = so_name(s, 0, &sa, &len);

    if (e != 0)
        return e;
    if (len > sizeof(s->native_bound))
        len = sizeof(s->native_bound);
    copy(s->native_bound, sa, len);
    s->native_bound_len = len;
    KI->free_soname(sa);
    return 0;
}

static int
op_bind(struct net_sock *s, struct lkl_host_socket_request *r)
{
    void *td = cur_td();
    lkl_u8 nat[128] __attribute__((aligned(8)));
    unsigned natlen = 0;
    unsigned guest_port;
    int e, loop;

    if (r->address_length > sizeof(s->guest_bound))
        return -LX_EINVAL;
    e = lkl_net_sockaddr_to_native(r->address, r->address_length, nat, &natlen);
    if (e != 0)
        return e;
    guest_port = (unsigned)nat[2] << 8 | nat[3];
    if (nat[1] == FB_AF_INET) {
        /* Guest loopback aliases share native loopback; eth0 lives behind NAT. */
        loop = nat[4] == 127;

        nat[4] = loop ? 127 : 0;
        nat[5] = nat[6] = 0;
        nat[7] = loop;
    } else if (v4mapped(nat + 8)) {
        loop = nat[20] == 127;

        nat[20] = loop ? 127 : 0;
        nat[21] = nat[22] = 0;
        nat[23] = loop;
        zero(nat + 24, 4);
    } else {
        lkl_u32 i;
        int unspec = 1;

        loop = 1;

        for (i = 8; i < 24; i++) {
            if (nat[i]) unspec = 0;
            if (nat[i] != (i == 23)) loop = 0;
        }
        if (!unspec && !loop) {
            zero(nat + 8, 16);
            zero(nat + 24, 4);
        }
    }
    /* Preserve the loopback address bridge: different guest aliases (e.g.
     * resolved's 127.0.0.53 and .54) share one native address, not one port.
     * Wildcard and external binds never fall back to an unrelated port. */
    if (loop && guest_port < 1024)
        nat[2] = nat[3] = 0;
    e = KI->kern_bindat(td, FB_AT_FDCWD, s->fd, nat);
    if (loop && guest_port >= 1024 && (e == 48 /* EADDRINUSE */ || e == 13 /* EACCES */)) {
        nat[2] = nat[3] = 0;
        e = KI->kern_bindat(td, FB_AT_FDCWD, s->fd, nat);
    }
    if (e != 0)
        return nerr(e);
    e = save_native_name(s);
    if (e != 0)
        return nerr(e);
    s->guest_bound_len = r->address_length;
    copy(s->guest_bound, r->address, r->address_length);
    if (!guest_port) {
        s->guest_bound[2] = s->native_bound[2];
        s->guest_bound[3] = s->native_bound[3];
    }
    lkl_host_hlock_lock(N.table_lock);
    track_binding(s);
    lkl_host_hlock_unlock(N.table_lock);
    return 0;
}

/* A listener's buffers are a union with the solisten fields on 14.4: drop the
 * buffer upcalls before listen() and arm the listener upcall afterwards. */
static int
op_listen(struct net_sock *s, struct lkl_host_socket_request *r)
{
    void *td = cur_td();
    int e;

    if (s->listening)
        return nerr(KI->kern_listen(td, s->fd, r->backlog));
    KI->soupcall_clear(s->so, SB_RCV);
    KI->soupcall_clear(s->so, SB_SND);
    ST_SUB(upcalls_armed, 2);
    e = KI->kern_listen(td, s->fd, r->backlog);
    if (e != 0) {                                            /* still a plain socket: re-arm */
        KI->soupcall_set(s->so, SB_RCV, net_upcall, s);
        KI->soupcall_set(s->so, SB_SND, net_upcall, (char *)s + 1);
        ST_ADD(upcalls_armed, 2);
        return nerr(e);
    }
    KI->solisten_upcall_set(s->so, net_upcall, s);
    s->listening = 1;
    ST_ADD(upcalls_armed, 1);
    return 0;
}

static int
op_connect(struct net_sock *s, struct lkl_host_socket_request *r)
{
    lkl_u8 nat[128] __attribute__((aligned(8)));
    unsigned natlen = 0;
    int e;

    if (s->type == LX_SOCK_DGRAM && r->address != NULL && r->address_length >= 2 && ((const lkl_u8 *)r->address)[0] == 0 &&
        ((const lkl_u8 *)r->address)[1] == 0) {
        /* connect(AF_UNSPEC) dissolves a datagram socket's association (Linux: inet_dgram_connect -> disconnect, returns 0; node's dgram disconnect()).  FreeBSD does the same
         * for an AF_UNSPEC address and answers EAFNOSUPPORT "harmlessly" (connect(2)): the answer is dropped. */
        zero(nat, sizeof(nat));
        nat[0] = 16;                                       /* sa_len; sa_family 0 = AF_UNSPEC */
        (void)KI->kern_connectat(cur_td(), FB_AT_FDCWD, s->fd, nat);
        s->peer_len = 0;
        return 0;
    }
    e = lkl_net_sockaddr_to_native(r->address, r->address_length, nat, &natlen);

    if (e != 0)
        return e;
    rewrite_dest(s->type, r->address, r->address_length, nat, &natlen);
    e = KI->kern_connectat(cur_td(), FB_AT_FDCWD, s->fd, nat);
    if (e == 0 && s->type == LX_SOCK_DGRAM && natlen <= sizeof(s->peer_nat)) {
        copy(s->peer_nat, nat, natlen);
        s->peer_len = natlen;
    }
    if (e == FB_EINPROGRESS)
        s->connecting = 1;
    if (e == 22 /* EINVAL */ && natlen >= 24 && nat[1] == FB_AF_INET6 && v4mapped(nat + 8))
        return -LX_ENETUNREACH;                              /* IPV6_V6ONLY socket, v4-mapped destination: Linux says ENETUNREACH, FreeBSD EINVAL */
    return nerr(e);
}

/* One native accept: 0 with fd and fp set, else a FreeBSD errno. */
static int
accept_native(struct net_sock *l, int *fd, void **fp)
{
    void *td = cur_td();
    int e;

    *fp = NULL;
    e = KI->kern_accept(td, l->fd, NULL, NULL, fp);
    if (e == 0) {
        *fd = (int)td_rv0(td);
        lkl_fd_acct_open(LKL_FA_SOCK);
    } else {
        note_fd_pressure(e);
    }
    return e;
}

static int
op_accept(struct net_sock *l, struct lkl_host_socket_request *r)
{
    void *td = cur_td();
    void *fp = NULL;
    struct net_sock *s;
    int e, fd = -1;

    if (l->npend != 0) {                                     /* a connection READABLE already pulled out of the listener */
        l->npend--;
        fd = l->pend[l->npend].fd;
        fp = l->pend[l->npend].fp;
        e = 0;
    } else {
        e = accept_native(l, &fd, &fp);
    }
    if (e != 0)
        return nerr(e);
    e = slot_alloc(l->family, l->type, l->protocol, &r->result_handle, &s);
    if (e != 0) {
        (void)KI->kern_close(td, fd);
        lkl_fd_acct_close(LKL_FA_SOCK);
        KI->fdrop(fp, td);
        return e;
    }
    s->guest_bound_len = l->guest_bound_len;
    copy(s->guest_bound, l->guest_bound, l->guest_bound_len);
    s->native_bound_len = l->native_bound_len;
    copy(s->native_bound, l->native_bound, l->native_bound_len);
    s->nkept = l->nkept;                                     /* an accepted socket inherits the listener's options (TCP_NODELAY, ...) */
    copy(s->kept, l->kept, sizeof(s->kept));
    tcp_nodelay_on(fd);
    e = attach(s, fd, fp);
    if (e != 0) {
        slot_free(s);
        (void)KI->kern_close(td, fd);
        lkl_fd_acct_close(LKL_FA_SOCK);
        KI->fdrop(fp, td);
        return nerr(e);
    }
    size_buffers(s);
    if (l->user_timeout_ms != 0 && (e = timeout_set(s, l->user_timeout_ms)) != 0) {
        (void)detach_close(s);
        slot_free(s);
        return e;
    }
    lkl_host_hlock_lock(N.table_lock);
    track_binding(s);
    lkl_host_hlock_unlock(N.table_lock);
    ST_ADD(accepted, 1);
    return 0;
}

static int
op_name(struct net_sock *s, struct lkl_host_socket_request *r, int peer)
{
    void *sa = NULL;
    unsigned len = 0;
    int e;

    if (!peer && s->guest_bound_len != 0) {
        lkl_u32 n = s->guest_bound_len < r->address_length ? s->guest_bound_len : r->address_length;

        copy(r->address, s->guest_bound, n);
        r->address_length = s->guest_bound_len;
        return 0;
    }
    e = so_name(s, peer, &sa, &len);
    if (e != 0)
        return nerr(e);
    if (peer) {
        rewrite_source(s->type, sa, len, r->address, &r->address_length);
        e = 0;
    } else {
        e = lkl_net_sockaddr_to_linux(sa, len, r->address, &r->address_length);
    }
    KI->free_soname(sa);
    return e;
}

struct fb_iovec { void *base; unsigned long len; };
struct fb_msghdr {
    void *name;
    unsigned namelen, pad0;
    struct fb_iovec *iov;
    int iovlen, pad1;
    void *control;
    unsigned controllen;
    int flags;
};
_Static_assert(sizeof(struct fb_msghdr) == 48 && sizeof(struct fb_iovec) == 16, "amd64 msghdr/iovec");

/* The uio copy walks the list until `length` bytes have moved and never looks at iovcnt: a list shorter than that would make the kernel read or write past it. */
static int
iov_refused(const struct lkl_host_socket_request *r)
{
    static int logged;
    const struct fb_iovec *iov = (const struct fb_iovec *)r->iov;
    unsigned long sum = 0;
    lkl_u32 i;

    if (iov == NULL)
        return 0;
    if (r->iovcnt != 0 && r->iovcnt <= 1024) {
        for (i = 0; i < r->iovcnt; i++)
            sum += iov[i].len;
        if (sum >= r->length)
            return 0;
    }
    if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        lkl_printf("lkl: host socket request refused: %u iovecs hold %lu of %lu bytes\n", (unsigned)r->iovcnt, sum, (unsigned long)r->length);
    return 1;
}

/* One non-blocking sosend of the request's buffers to `to`.  s->fp holds the socket independent of the caller's native fd table: a kernel-space uio lets
 * the guest caller execute this without a worker. */
static int
send_uio(struct net_sock *s, void *to, struct lkl_host_socket_request *r)
{
    void *td = cur_td();
    lkl_u8 uiob[160] __attribute__((aligned(8)));
    struct fb_iovec iov = { r->buffer, r->length };
    int e, sent;

    zero(uiob, sizeof(uiob));
    *(void **)(uiob + KB->uio_uio_iov) = r->iov != NULL ? (void *)r->iov : (void *)&iov;
    *(int *)(uiob + KB->uio_uio_iovcnt) = r->iov != NULL ? (int)r->iovcnt : 1;
    *(long long *)(uiob + KB->uio_uio_offset) = 0;
    *(long *)(uiob + KB->uio_uio_resid) = (long)r->length;
    *(int *)(uiob + KB->uio_uio_segflg) = UIOSEG_SYS;
    *(int *)(uiob + KB->uio_uio_rw) = UIO_WR;
    *(void **)(uiob + KB->uio_uio_td) = td;
    e = KI->sosend(s->so, to, uiob, NULL, NULL,
                   lkl_net_msgflags_to_native(r->flags) | FB_MSG_DONTWAIT | FB_MSG_NOSIGNAL, td);
    sent = (int)(r->length - *(long *)(uiob + KB->uio_uio_resid));
    if (e == LKL_SOSEND_NOMBUF)
        return LKL_HOST_SOCKET_NOBUFS;
    if (sent > 0 && e != 0) {
        /* Bytes went out: Linux reports their count and keeps the socket error for the next call (sosend consumed so_error). */
        if (e != FB_EWOULDBLOCK && e != FB_EINTR && e != FB_ERESTART && e != FB_EPIPE)
            park_sticky(s, e);
        e = 0;
    }
    return e != 0 ? nerr(e) : sent;
}

static int
op_send(struct net_sock *s, struct lkl_host_socket_request *r)
{
    void *td = cur_td();
    lkl_u8 nat[128] __attribute__((aligned(8)));
    unsigned natlen = 0;
    void *to = NULL;
    int e, sent, reconnect = 0;

    e = take_sticky(s);                                    /* Linux sock_error(): a pending socket error fails the next send once */
    if (e != 0)
        return -lkl_net_errno_to_linux(e);
    if (iov_refused(r))
        return -LX_EINVAL;
    if (r->address != NULL && r->address_length != 0) {
        e = lkl_net_sockaddr_to_native(r->address, r->address_length, nat, &natlen);
        if (e != 0)
            return e;
        rewrite_dest(s->type, r->address, r->address_length, nat, &natlen);
        to = nat;
        if (s->type == LX_SOCK_DGRAM && s->peer_len != 0) {
            /* Linux lets a connected datagram socket send to an explicit destination (sendto/sendmsg with msg_name); FreeBSD answers EISCONN.  The peer itself:
             * send as connected.  Another destination: reconnect to it (connect on a connected datagram socket disconnects first), send, reconnect to the peer.
             * Window: while connected to the other destination, datagrams from the peer are filtered out and the new destination's accepted (Linux filters on the
             * peer only); the peer is restored before this op returns. */
            to = NULL;
            if (natlen != s->peer_len || !memeq(nat, s->peer_nat, natlen)) {
                e = KI->kern_connectat(td, FB_AT_FDCWD, s->fd, nat);
                if (e != 0) {
                    (void)KI->kern_connectat(td, FB_AT_FDCWD, s->fd, s->peer_nat);   /* the failed connect dissolved the association */
                    return nerr(e);
                }
                reconnect = 1;
            }
        }
    }
    sent = send_uio(s, to, r);
    if (reconnect)
        (void)KI->kern_connectat(td, FB_AT_FDCWD, s->fd, s->peer_nat);
    if (sent < 0)
        return sent;
    if (s->timeout_software && sent > 0)
        timeout_sent(s, (unsigned)sent);
    HOT_ADD(sent_bytes, (lkl_u64)sent);
    net_charge_so(s, 1);
    r->post_mask = net_post_mask(s, 1);
    return sent;
}

/* Ancillary data returned by soreceive (struct mbuf chain, one message per mbuf).  Only IPv4/IPv6 messages the guest enabled
 * through its own setsockopt (net_xlate maps IP_PKTINFO -> IP_RECVDSTADDR, IP_RECVTTL, IPV6_RECVHOPLIMIT) are present. */
struct recv_ctl {
    lkl_u8  dst[4];             /* IP_RECVDSTADDR: the address the datagram was sent to */
    int     have_dst;
    lkl_u8  dst6[16];           /* IPV6_PKTINFO: the IPv6 address the datagram was sent to */
    int     have_dst6;
    int     hoplimit;           /* IP_RECVTTL / IPV6_HOPLIMIT, -1 when absent */
    int     tos;                /* IP_RECVTOS, -1 when absent */
    int     tclass;             /* IPV6_RECVTCLASS (message IPV6_TCLASS), -1 when absent */
};

static int
ctl_available(void)
{
    return KI->m_freem != NULL && KB->mbuf_m_next != LKL_KABI_ABSENT && KB->mbuf_m_data != LKL_KABI_ABSENT &&
           KB->mbuf_m_len != LKL_KABI_ABSENT;
}

/* Walk and free the control mbuf chain (the caller owns it after soreceive). */
static void
ctl_parse_free(void *control, struct recv_ctl *out)
{
    void *m, *next;

    out->have_dst = 0;
    out->have_dst6 = 0;
    out->hoplimit = -1;
    out->tos = -1;
    out->tclass = -1;
    for (m = control; m != NULL; m = next) {
        const lkl_u8 *d = *(const lkl_u8 *const *)((const lkl_u8 *)m + KB->mbuf_m_data);
        long len = *(const int *)((const lkl_u8 *)m + KB->mbuf_m_len);
        long off = 0;

        next = *(void *const *)((const lkl_u8 *)m + KB->mbuf_m_next);
        while (d != NULL && off + 12 <= len) {
            lkl_u32 clen;
            int level, type;

            copy(&clen, d + off, 4);
            copy(&level, d + off + 4, 4);
            copy(&type, d + off + 8, 4);
            if (clen < 12 || (long)clen > len - off)
                break;                                              /* malformed: ignore the rest of this mbuf */
            if (level == FB_IPPROTO_IP && type == FB_IP_RECVDSTADDR && clen >= 16 + 4) {
                copy(out->dst, d + off + 16, 4);
                out->have_dst = 1;
            } else if (level == FB_IPPROTO_IP && type == FB_IP_RECVTTL && clen >= 16 + 1) {
                out->hoplimit = d[off + 16];                /* netinet/ip_input.c ip_savecontrol: the TTL is a u_char (it was read as an int and ignored) */
            } else if (level == FB_IPPROTO_IPV6 && type == FB_IPV6_HOPLIMIT && clen >= 16 + 4) {
                copy(&out->hoplimit, d + off + 16, 4);
            } else if (level == FB_IPPROTO_IPV6 && type == FB_IPV6_PKTINFO && clen >= 16 + 20) {
                copy(out->dst6, d + off + 16, 16);
                out->have_dst6 = 1;
            } else if (level == FB_IPPROTO_IP && type == FB_IP_RECVTOS && clen >= 16 + 1) {
                out->tos = d[off + 16];
            } else if (level == FB_IPPROTO_IPV6 && type == FB_IPV6_TCLASS && clen >= 16 + 4) {
                copy(&out->tclass, d + off + 16, 4);
            }
            off += (long)((clen + 7u) & ~7u);
        }
    }
    if (control != NULL)
        KI->m_freem(control);
}

/* The guest's IP_PKTINFO answer (request->local_address, a Linux sockaddr_in): the address a datagram was received on.  The
 * guest needs it to reply from the right source (systemd-resolved's stub on 127.0.0.53 drops datagrams without it: "Got packet on
 * unexpected (i.e. non-localhost) IP range").  Order, the rules of host/freebsd/socket_passthrough.c recv_message_locked:
 *   1. a socket bound by the guest to a specific address reports exactly that address (the native socket may be bound elsewhere);
 *   2. otherwise the real destination of the datagram from the FreeBSD socket (IP_RECVDSTADDR in the soreceive control data):
 *      loopback is the guest's loopback (127.0.0.1: guest loopback aliases are native loopback), any other host address is
 *      reported as is, as the old host did;
 *   3. no host address (control data unavailable - no m_freem / mbuf offsets, the option not enabled, or an unspecified
 *      destination): 127.0.0.1 for a loopback sender, else the guest's eth0 address from BOOT (netdev_ipv4) - nothing (length 0)
 *      when BOOT gave none, never a literal.
 * The port is the one the guest bound.  IPv6: see below (the host's IPV6_PKTINFO destination, the guest-bound address wins, scope 0). */
static void
fill_local_address(const struct net_sock *s, const lkl_u8 *psa, const struct recv_ctl *ctl, struct lkl_host_socket_request *r)
{
    lkl_u8 *o = r->local_address;

    if (s->family == LX_AF_INET6) {
        /* IPv6: the host's IPV6_PKTINFO destination (the guest-bound address wins, like IPv4), with the port the guest bound; scope 0: the guest maps the
         * address to its own interface. */
        static const lkl_u8 unspec[16];
        const lkl_u8 *addr = NULL;
        int i;

        if (r->local_address_length < 28) {
            r->local_address_length = 0;
            return;
        }
        if (s->guest_bound_len >= 28 && s->guest_bound[0] == LX_AF_INET6) {
            for (i = 8; i < 24; i++)
                if (s->guest_bound[i] != 0) {
                    addr = s->guest_bound + 8;
                    break;
                }
        }
        if (addr == NULL && ctl != NULL && ctl->have_dst6) {
            for (i = 0; i < 16; i++)
                if (ctl->dst6[i] != unspec[i]) {
                    addr = ctl->dst6;
                    break;
                }
        }
        if (addr == NULL) {
            r->local_address_length = 0;
            return;
        }
        zero(o, 28);
        o[0] = LX_AF_INET6;
        if (s->guest_bound_len >= 4 && s->guest_bound[0] == LX_AF_INET6) {
            o[2] = s->guest_bound[2]; o[3] = s->guest_bound[3];
        }
        copy(o + 8, addr, 16);
        r->local_address_length = 28;
        return;
    }
    if (s->family != LX_AF_INET || r->local_address_length < 16) {
        r->local_address_length = 0;
        return;
    }
    zero(o, 16);
    o[0] = LX_AF_INET;
    if (s->guest_bound_len >= 8 && s->guest_bound[0] == LX_AF_INET) {
        o[2] = s->guest_bound[2]; o[3] = s->guest_bound[3];                 /* the port the guest bound */
        if ((s->guest_bound[4] | s->guest_bound[5] | s->guest_bound[6] | s->guest_bound[7]) != 0) {
            copy(o + 4, s->guest_bound + 4, 4);
            r->local_address_length = 16;
            return;
        }
    }
    if (ctl != NULL && ctl->have_dst && (ctl->dst[0] | ctl->dst[1] | ctl->dst[2] | ctl->dst[3]) != 0) {
        if (ctl->dst[0] == 127) {
            o[4] = 127; o[7] = 1;
        } else {
            copy(o + 4, ctl->dst, 4);
        }
    } else if (psa != NULL && psa[1] == FB_AF_INET && psa[4] == 127) {
        o[4] = 127; o[7] = 1;
    } else if ((N.guest_ipv4[0] | N.guest_ipv4[1] | N.guest_ipv4[2] | N.guest_ipv4[3]) != 0) {
        copy(o + 4, N.guest_ipv4, 4);
    } else {
        r->local_address_length = 0;                 /* the core does not know the guest's address */
        return;
    }
    r->local_address_length = 16;
}

/* Bytes a MSG_TRUNC receive measures but does not return land here; shared by every socket, never read. */
static lkl_u8 net_discard[DISCARD_PAGE];

/* A stream that received STREAM_BYTES within one window has its interrupts batched (net_irq_fn). */
static void
net_note_received(struct net_sock *s, lkl_u32 got)
{
    lkl_u64 now = OPS->time();

    if (now - s->rx_mark > STREAM_WINDOW_NS) {
        __atomic_store_n(&s->streaming, now - s->rx_mark <= 2 * STREAM_WINDOW_NS && s->rx_bytes >= STREAM_BYTES, __ATOMIC_RELAXED);
        s->rx_mark = now;
        s->rx_bytes = 0;
    }
    s->rx_bytes += got;
    if (s->rx_bytes >= STREAM_BYTES)
        __atomic_store_n(&s->streaming, 1, __ATOMIC_RELAXED);
}

static int
op_recv(struct net_sock *s, struct lkl_host_socket_request *r)
{
    void *td = cur_td();
    lkl_u8 uiob[160] __attribute__((aligned(8)));
    struct fb_iovec iov, parts[1 + DISCARD_PAGES];
    void *psa = NULL, *control = NULL;
    struct recv_ctl ctl;
    int flags = lkl_net_msgflags_to_native(r->flags) | FB_MSG_DONTWAIT, e, trunc, iovcnt = 1;
    long resid, got;
    unsigned long cap;
    /* FreeBSD 14.4's soreceive WAITALL loop can call sbwait even with
     * MSG_DONTWAIT: a split write must never park the caller.  The guest
     * implements stream WAITALL across calls. */
    flags &= ~FB_MSG_WAITALL;

    trunc = s->type == LX_SOCK_DGRAM && (r->flags & LX_MSG_TRUNC) != 0;
    if (iov_refused(r) || (r->iov != NULL && trunc))
        return -LX_EINVAL;
    iov.base = r->buffer;
    iov.len = r->length;
    cap = r->length;
    if (trunc) {
        /* The full datagram length comes from the residual count: the caller's buffer, then the discard page often enough to hold any datagram. */
        parts[0] = iov;
        for (iovcnt = 1; iovcnt <= (int)DISCARD_PAGES; iovcnt++) {
            parts[iovcnt].base = net_discard;
            parts[iovcnt].len = DISCARD_PAGE;
        }
        cap += (unsigned long)DISCARD_PAGES * DISCARD_PAGE;
        flags &= ~FB_MSG_TRUNC;
    }
    zero(uiob, sizeof(uiob));
    *(void **)(uiob + KB->uio_uio_iov) = r->iov != NULL ? (void *)r->iov : trunc ? (void *)parts : (void *)&iov;
    *(int *)(uiob + KB->uio_uio_iovcnt) = r->iov != NULL ? (int)r->iovcnt : iovcnt;
    *(long long *)(uiob + KB->uio_uio_offset) = 0;
    *(long *)(uiob + KB->uio_uio_resid) = (long)cap;
    *(int *)(uiob + KB->uio_uio_segflg) = UIOSEG_SYS;
    *(int *)(uiob + KB->uio_uio_rw) = UIO_RD;
    *(void **)(uiob + KB->uio_uio_td) = td;
    if (r->flags & LX_MSG_ERRQUEUE) {
        /* No error queue exists behind a FreeBSD socket: report it empty and drain the parked error, otherwise POLL keeps
         * reporting ERROR and a guest that reads the queue on POLLERR spins on EAGAIN forever. */
        (void)take_sticky(s);
        return -LX_EAGAIN;
    }
    ctl.have_dst = 0;
    ctl.have_dst6 = 0;
    ctl.hoplimit = -1;
    ctl.tos = -1;
    ctl.tclass = -1;
    e = KI->soreceive(s->so, &psa, uiob, NULL, ctl_available() ? &control : NULL, &flags);
    if (control != NULL)                                    /* the control mbufs are ours whatever the result */
        ctl_parse_free(control, &ctl);
    if (e == FB_EWOULDBLOCK) {
        /* The error POLL already pulled out of the socket (reading so_error consumes it): Linux's sock_error() returns it to the
         * next recv exactly once.  Leaving it parked made POLL report READABLE|ERROR for ever while recv said EAGAIN. */
        int sticky = take_sticky(s);

        if (sticky != 0)
            return -lkl_net_errno_to_linux(sticky);
    }
    if (e != 0)
        return nerr(e);
    resid = *(long *)(uiob + KB->uio_uio_resid);
    got = (long)cap - resid;
    if (got == 0 && cap != 0 && (e = take_sticky(s)) != 0) {
        /* Linux tcp_recvmsg()/udp: with nothing to copy a pending socket error beats the end-of-file.  POLL (readable|RDHUP) had already read the
         * RST's so_error out of the socket, so soreceive answered a clean EOF: hand the parked ECONNRESET out once instead (Steam's CEF websocket). */
        if (psa != NULL)
            KI->free_soname(psa);
        return -lkl_net_errno_to_linux(e);
    }
    if (r->address != NULL && psa != NULL)
        rewrite_source(s->type, psa, ((lkl_u8 *)psa)[0], r->address, &r->address_length);
    else
        r->address_length = 0;
    if (ctl.hoplimit >= 0)
        r->hoplimit = ctl.hoplimit;
    if (ctl.tos >= 0)
        r->tos = ctl.tos;
    if (ctl.tclass >= 0)
        r->traffic_class = ctl.tclass;
    if (r->local_address != NULL)
        fill_local_address(s, psa, &ctl, r);
    if (psa != NULL)
        KI->free_soname(psa);
    r->result_flags = lkl_net_msgflags_to_linux(flags) |
        ((trunc && (unsigned long)got > r->length) ? LX_MSG_TRUNC : 0);
    HOT_ADD(received_bytes, (lkl_u64)got);
    if (s->type == LX_SOCK_STREAM && got > 0)
        net_note_received(s, (lkl_u32)got);
    net_charge_so(s, 0);
    r->post_mask = net_post_mask(s, 0);
    return (int)got;
}

/*
 * Readiness is derived from the socket calls themselves, NOT from sopoll()/fo_poll(): their not-ready path runs
 * selrecord() on the calling thread's td_sel, which only syscall threads have (a kthread would fault).  Everything
 * used here is a plain kern_xxx/so_xxx call that works for any thread, on 11.4 and 14.4:
 *   listener   READABLE  = a connection can be accepted; one is pulled out (kern_accept, nonblocking) and kept in
 *                          the slot's pend[] until ACCEPT hands it out
 *   WRITABLE             = FIONSPACE > 0 (room in the send buffer), once a connecting socket is connected
 *   READABLE             = soreceive(MSG_PEEK|MSG_DONTWAIT) of 1 byte does not fail with EWOULDBLOCK (data, EOF or a
 *                          zero-length datagram)
 *   ERROR/HANGUP         = a pending so_error (reading it consumes it, so it is parked in sticky_err for GET_ERROR)
 */
static int
read_so_error(struct net_sock *s)
{
    int v = 0;
    unsigned len = sizeof(v);

    if (peek_sticky(s) == 0 && KI->so_getsockopt(s->so, FB_SOL_SOCKET, FB_SO_ERROR, &v, &len, cur_td()) == 0 &&
        v != 0)
        park_sticky(s, v);
    return peek_sticky(s);
}

/*
 * 1: readable (data, EOF or error), 0: nothing yet.  *notconn: a stream socket that has not started connecting (FreeBSD's soreceive answers ENOTCONN, not EWOULDBLOCK, for it): that is
 * no readiness and NOT an error.  Treating it as one parked ENOTCONN in sticky_err, so a socket polled (select / poll / epoll_ctl ADD) before its connect() reported ERROR|HUP at once
 * and its SO_ERROR read 107 whatever the connect did: Steam's "ConnectFailed('Connection Failed':6b)" (0x6b = 107) on every connection.  Linux's tcp_poll() on an unconnected TCP
 * socket is POLLOUT|POLLHUP with SO_ERROR 0.
 */
static int
peek_readable(struct net_sock *s, int *eof, int *notconn)
{
    void *td = cur_td();
    lkl_u8 uiob[160] __attribute__((aligned(8)));
    lkl_u8 one;
    struct fb_iovec iov = { &one, 1 };
    int flags = FB_MSG_PEEK | FB_MSG_DONTWAIT, e;
    void *psa = NULL;

    zero(uiob, sizeof(uiob));
    *(void **)(uiob + KB->uio_uio_iov) = &iov;
    *(int *)(uiob + KB->uio_uio_iovcnt) = 1;
    *(long long *)(uiob + KB->uio_uio_offset) = 0;
    *(long *)(uiob + KB->uio_uio_resid) = 1;
    *(int *)(uiob + KB->uio_uio_segflg) = UIOSEG_SYS;
    *(int *)(uiob + KB->uio_uio_rw) = UIO_RD;
    *(void **)(uiob + KB->uio_uio_td) = td;
    e = KI->soreceive(s->so, &psa, uiob, NULL, NULL, &flags);
    if (psa != NULL)
        KI->free_soname(psa);
    if (e == FB_EWOULDBLOCK)
        return 0;
    if (e == FB_ENOTCONN && s->type == LX_SOCK_STREAM) {
        *notconn = 1;
        return 0;
    }
    if (e != 0) {
        park_sticky(s, e);                                   /* soreceive consumed so_error: keep it for the guest */
        return 1;
    }
    *eof = *(long *)(uiob + KB->uio_uio_resid) == 1 && s->type == LX_SOCK_STREAM;
    return 1;
}

/* TCP urgent data waiting (Linux POLLPRI, select()'s exceptfds): a PEEK of the out-of-band byte (tcp_usr_rcvoob does not consume it under MSG_PEEK; EWOULDBLOCK when there is none, EINVAL
 * with SO_OOBINLINE: the byte is in the stream then and Linux's POLLPRI for it ends when it is read past, which the stream read does). */
static int
urgent_pending(struct net_sock *s)
{
    void *td = cur_td();
    lkl_u8 uiob[160] __attribute__((aligned(8)));
    lkl_u8 one;
    struct fb_iovec iov = { &one, 1 };
    int flags = FB_MSG_OOB | FB_MSG_PEEK | FB_MSG_DONTWAIT, e;
    void *psa = NULL;

    zero(uiob, sizeof(uiob));
    *(void **)(uiob + KB->uio_uio_iov) = &iov;
    *(int *)(uiob + KB->uio_uio_iovcnt) = 1;
    *(long long *)(uiob + KB->uio_uio_offset) = 0;
    *(long *)(uiob + KB->uio_uio_resid) = 1;
    *(int *)(uiob + KB->uio_uio_segflg) = UIOSEG_SYS;
    *(int *)(uiob + KB->uio_uio_rw) = UIO_RD;
    *(void **)(uiob + KB->uio_uio_td) = td;
    e = KI->soreceive(s->so, &psa, uiob, NULL, NULL, &flags);
    if (psa != NULL)
        KI->free_soname(psa);
    return e == 0;
}

static int
op_poll(struct net_sock *s, int events)
{
    void *td = cur_td();
    int rev = 0, n = 0, eof = 0, notconn = 0;

    if (s->listening) {
        if (events & LKL_HOST_SOCKET_READABLE) {
            if (s->npend == 0) {
                int fd = -1, e;
                void *fp = NULL;

                e = accept_native(s, &fd, &fp);
                if (e == 0) {
                    s->pend[0].fd = fd;
                    s->pend[0].fp = fp;
                    s->npend = 1;
                } else if (e != FB_EWOULDBLOCK) {
                    /* EMFILE and the like leave the connection queued and no further wake comes for it: report it, the program's accept gets the error. */
                    rev |= LKL_HOST_SOCKET_READABLE;
                }
            }
            if (s->npend != 0)
                rev |= LKL_HOST_SOCKET_READABLE;
        }
        return rev;
    }
    if (read_so_error(s) != 0) {
        s->connecting = 0;
        return (events & (LKL_HOST_SOCKET_READABLE | LKL_HOST_SOCKET_WRITABLE)) | LKL_HOST_SOCKET_ERROR |
               (s->type == LX_SOCK_STREAM ? LKL_HOST_SOCKET_HANGUP : 0);
    }
    if (s->connecting) {
        void *sa = NULL;
        unsigned len;

        if (so_name(s, 1, &sa, &len) != 0)
            return 0;                                        /* still connecting */
        KI->free_soname(sa);
        s->connecting = 0;
    }
    if ((events & LKL_HOST_SOCKET_WRITABLE) && KI->kern_ioctl(td, s->fd, FB_FIONSPACE, &n) == 0 && n > 0)
        rev |= LKL_HOST_SOCKET_WRITABLE;
    if ((events & LKL_HOST_SOCKET_READABLE) && peek_readable(s, &eof, &notconn)) {
        rev |= LKL_HOST_SOCKET_READABLE;
        if (peek_sticky(s) != 0)
            rev |= LKL_HOST_SOCKET_ERROR | (s->type == LX_SOCK_STREAM ? LKL_HOST_SOCKET_HANGUP : 0);
        else if (eof && s->shut_wr)
            rev |= LKL_HOST_SOCKET_HANGUP;
        if (eof)
            rev |= FB_EPOLLRDHUP;                            /* the peer's FIN: Linux's POLLRDHUP (tcp_poll RCV_SHUTDOWN) */
    }
    if (notconn)
        rev |= LKL_HOST_SOCKET_HANGUP;                       /* tcp_poll() on TCP_CLOSE: POLLHUP (POLLOUT is the writable test above) */
    if ((events & FB_EPOLLPRI) && s->type == LX_SOCK_STREAM && urgent_pending(s))
        rev |= FB_EPOLLPRI;
    return rev;
}

/* ---- readiness from the socket pointer ------------------------------------------------------------------------------------------------------------
 * The POLL that runs on the calling guest thread: it needs no descriptor table, so no queued round trip.  Same answers as op_poll above, read from the
 * socket's fields instead of getsockopt(SO_ERROR) / FIONSPACE / getpeername; the exact soreceive peek stays for the states the fields cannot classify. */
#define SS_CONNECTED_STATE 0x0402u                /* SS_ISCONNECTED | SS_ISCONFIRMING: what getpeername(2) demands */
#define SS_CONNECT_ANY 0x0406u                    /* ... | SS_ISCONNECTING: what soreceive demands before it answers ENOTCONN */
#define SB_STATE_CANTRCVMORE 0x20u
#define SB_STATE_RCVATMARK 0x40u
#define SB_FLAG_SPLICED 0x4000u

static int
poll_so_capable(void)
{
    return KB->sockbuf_sb_lowat != LKL_KABI_ABSENT && KB->socket_so_state != LKL_KABI_ABSENT;
}

static int
so_error_pending(const char *sock)
{
    return SOCK_LD16(sock + KB->socket_so_error) != 0 ||
           (KB->socket_so_rerror != LKL_KABI_ABSENT && SOCK_LD32(sock + KB->socket_so_rerror) != 0);
}

/* getsockopt(SO_ERROR) without a descriptor: read and clear (so_error first, then FreeBSD 14's deferred receive error), parked in sticky_err like read_so_error. */
static int
read_so_error_so(struct net_sock *s)
{
    char *sock = s->so;
    int v;

    v = peek_sticky(s);
    if (v != 0)
        return v;
    v = (int)__atomic_exchange_n((lkl_u16 *)(sock + KB->socket_so_error), 0, __ATOMIC_ACQ_REL);
    if (v == 0 && KB->socket_so_rerror != LKL_KABI_ABSENT)
        v = (int)__atomic_exchange_n((lkl_u32 *)(sock + KB->socket_so_rerror), 0, __ATOMIC_ACQ_REL);
    if (v != 0)
        park_sticky(s, v);
    return v;
}

/* FIONSPACE: sbspace(so_snd), 0 when the buffer is over its limits. */
static int
so_sndspace(const char *sock)
{
    const char *sb = sock + KB->socket_so_snd;
    lkl_u32 hiwat = SOCK_LD32(sb + KB->sockbuf_sb_hiwat);
    lkl_u32 ccc = SOCK_LD32(sb + KB->sockbuf_sb_ccc);
    lkl_u32 mbmax = SOCK_LD32(sb + KB->sockbuf_sb_mbmax);
    lkl_u32 mbcnt = SOCK_LD32(sb + KB->sockbuf_sb_mbcnt);
    int space, mbspace;

    if (hiwat < ccc || mbmax < mbcnt)
        return 0;
    space = (int)(hiwat - ccc);
    mbspace = (int)(mbmax - mbcnt);
    return space < mbspace ? space : mbspace;
}

/* What a send would get now: room up to the send low-water mark (as the upcall and sosend see it), or an error a send must return. */
static int
so_writable(const struct net_sock *s)
{
    const char *sock = s->so;
    const char *sb = sock + KB->socket_so_snd;
    lkl_u16 state = SOCK_LD16(sock + KB->socket_so_state);

    if (SOCK_LD16(sb + KB->sockbuf_sb_state) & 0x10)           /* SBS_CANTSENDMORE: shutdown(SHUT_WR) or a reset */
        return 1;
    if (s->type == LX_SOCK_STREAM && !(state & SS_CONNECT_ANY))
        return 1;                                              /* never connected: tcp_poll() on TCP_CLOSE says POLLOUT|POLLHUP */
    if (s->type == LX_SOCK_STREAM && !(state & SS_CONNECTED_STATE))
        return 0;
    return so_sndspace(sock) >= (int)SOCK_LD32(sb + KB->sockbuf_sb_lowat);
}

/* Out-of-band state exists: only then can the OOB peek find anything (tcp_usr_rcvoob answers EINVAL while so_oobmark is 0 and the socket is not at the mark). */
static int
urgent_possible(const char *sock)
{
    const char *sb = sock + KB->socket_so_rcv;

    return SOCK_LD64(sock + KB->socket_so_oobmark) != 0 ||
           (SOCK_LD16(sb + KB->sockbuf_sb_state) & SB_STATE_RCVATMARK) != 0;
}

/* peek_readable from the fields: bytes queued, a datagram record queued, the peer's FIN, or nothing; the soreceive peek decides everything exceptional.
 * A receive in progress holds the socket's receive lock, which the peek would read as "nothing": the fields answer then. */
static int
readable_so(struct net_sock *s, int *eof, int *notconn)
{
    const char *sock = s->so;
    const char *sb = sock + KB->socket_so_rcv;
    lkl_u16 state = SOCK_LD16(sb + KB->sockbuf_sb_state);
    lkl_u16 flags = SOCK_LD16(sb + KB->sockbuf_sb_flags);
    lkl_u32 acc = SOCK_LD32(sb + KB->sockbuf_sb_acc);
    lkl_u32 mbcnt = SOCK_LD32(sb + KB->sockbuf_sb_mbcnt);

    if (((s->type != LX_SOCK_STREAM && s->type != LX_SOCK_DGRAM) || so_error_pending(sock) || (flags & SB_FLAG_SPLICED) ||
         urgent_possible(sock)) && strand_claim(s, ST_RCV)) {
        int r = peek_readable(s, eof, notconn);

        strand_release(s, ST_RCV);
        if (s->type == LX_SOCK_STREAM && (state & SB_STATE_CANTRCVMORE))
            *eof = 1;                                        /* the FIN, though the peek found data ahead of it */
        return r;
    }
    if (s->type == LX_SOCK_DGRAM)
        return acc > 0 || mbcnt > 0;                         /* a zero-length datagram is a record without bytes */
    if (state & SB_STATE_CANTRCVMORE) {
        *eof = 1;                                            /* the peer's FIN is reported with unread data ahead of it (tcp_poll RCV_SHUTDOWN) */
        return 1;
    }
    if (acc > 0)
        return 1;
    if ((SOCK_LD16(sock + KB->socket_so_state) & SS_CONNECT_ANY) == 0)
        *notconn = 1;                                        /* soreceive: ENOTCONN, not EWOULDBLOCK */
    return 0;
}

static int
op_poll_so(struct net_sock *s, int events)
{
    const char *sock = s->so;
    int rev = 0, eof = 0, notconn = 0;

    if (read_so_error_so(s) != 0) {
        s->connecting = 0;
        return (events & (LKL_HOST_SOCKET_READABLE | LKL_HOST_SOCKET_WRITABLE)) | LKL_HOST_SOCKET_ERROR |
               (s->type == LX_SOCK_STREAM ? LKL_HOST_SOCKET_HANGUP : 0);
    }
    if (s->connecting) {
        if ((SOCK_LD16(sock + KB->socket_so_state) & SS_CONNECTED_STATE) == 0)
            return 0;                                        /* still connecting */
        s->connecting = 0;
    }
    if ((events & LKL_HOST_SOCKET_WRITABLE) && so_writable(s))
        rev |= LKL_HOST_SOCKET_WRITABLE;
    if ((events & LKL_HOST_SOCKET_READABLE) && readable_so(s, &eof, &notconn)) {
        rev |= LKL_HOST_SOCKET_READABLE;
        if (peek_sticky(s) != 0)
            rev |= LKL_HOST_SOCKET_ERROR | (s->type == LX_SOCK_STREAM ? LKL_HOST_SOCKET_HANGUP : 0);
        else if (eof && s->shut_wr)
            rev |= LKL_HOST_SOCKET_HANGUP;
        if (eof)
            rev |= FB_EPOLLRDHUP;                            /* the peer's FIN */
    }
    if (notconn)
        rev |= LKL_HOST_SOCKET_HANGUP;
    if ((events & FB_EPOLLPRI) && s->type == LX_SOCK_STREAM && urgent_possible(sock) && urgent_pending(s))
        rev |= FB_EPOLLPRI;
    return rev;
}

/* Values of options the host cannot implement but Linux accepts: remembered per socket and read back by getsockopt (what Linux does). */
static void
kept_set(struct net_sock *s, int level, int name, int val)
{
    lkl_u32 i;

    for (i = 0; i < s->nkept; i++)
        if (s->kept[i].level == level && s->kept[i].name == name) {
            s->kept[i].val = val;
            return;
        }
    if (s->nkept < sizeof(s->kept) / sizeof(s->kept[0])) {
        s->kept[s->nkept].level = level;
        s->kept[s->nkept].name = name;
        s->kept[s->nkept].val = val;
        s->nkept++;
    }
}

static int
kept_get(const struct net_sock *s, int level, int name, int *val)
{
    lkl_u32 i;

    for (i = 0; i < s->nkept; i++)
        if (s->kept[i].level == level && s->kept[i].name == name) {
            *val = s->kept[i].val;
            return 1;
        }
    return 0;
}

#define FB_EINVAL 22

/*
 * FreeBSD TCP_INFO starts with tcpi_state. FreeBSD 11 does not fill in
 * tcpi_unacked or provide snd_una. FIONWRITE counts both unacknowledged
 * and unsent bytes (including a zero receive window) in so_snd. On a
 * synchronized TCP connection, cumulative ACKs remove bytes from so_snd.
 */
static int
timeout_state(struct net_sock *s, lkl_u8 *state)
{
    unsigned len = sizeof(*state);
    int e = KI->so_getsockopt(s->so, FB_IPPROTO_TCP, FB_TCP_INFO, state, &len, cur_td());

    return e != 0 ? e : len == sizeof(*state) ? 0 : 42 /* ENOPROTOOPT */;
}

/* FIONWRITE: the send buffer's bytes, unsent and unacknowledged. */
static int
timeout_queue(struct net_sock *s, int *pending)
{
    if (poll_so_capable()) {
        *pending = (int)SOCK_LD32((const char *)s->so + KB->socket_so_snd + KB->sockbuf_sb_ccc);
        return 0;
    }
    return KI->kern_ioctl(cur_td(), s->fd, FB_FIONWRITE, pending);
}

static int
timeout_synchronized(lkl_u8 state)
{
    return state >= FB_TCPS_ESTABLISHED && state < FB_TCPS_TIME_WAIT;
}

static lkl_u64
timeout_deadline(const struct net_sock *s)
{
    return s->timeout_progress + (lkl_u64)s->user_timeout_ms * NS_PER_MS;
}

static void
timeout_arm(struct net_sock *s, unsigned pending, lkl_u64 now)
{
    lkl_u64 due = now + TIMEOUT_POLL_MS * NS_PER_MS;
    int earlier = 0;

    if (!s->timeout_active)
        s->timeout_progress = now;
    s->timeout_pending = pending;
    if (timeout_deadline(s) < due)
        due = timeout_deadline(s);
    lkl_host_hlock_lock(N.timeout_lock);
    if (!s->timeout_active) {
        N.timeout_slots[s->slot / SOCK_CHUNK] |= 1ull << (s->slot % SOCK_CHUNK);
        s->timeout_active = 1;
        N.timeout_count++;
    }
    if (N.timeout_check == 0 || due < N.timeout_check) {
        N.timeout_check = due;
        earlier = 1;
    }
    lkl_host_hlock_unlock(N.timeout_lock);
    if (earlier)
        net_kick_timer();                       /* worker 0 sleeps to a later deadline, or none */
}

static void
timeout_sent(struct net_sock *s, unsigned sent)
{
    if (!s->timeout_active)
        timeout_arm(s, sent, OPS->time());
    else
        s->timeout_pending += sent;      /* subtract actual ACK progress at the next sample */
}

static int
timeout_snapshot(struct net_sock *s, int *pending)
{
    lkl_u8 state;
    int e = timeout_state(s, &state);

    if (e == 0)
        e = timeout_queue(s, pending);
    if (e == 0 && !timeout_synchronized(state))
        *pending = 0;
    return e;
}

static int
timeout_set(struct net_sock *s, int ms)
{
    int secs = (int)(((unsigned)ms + 999u) / 1000u);
    int e, pending = 0, software = 0;

    if (s->fd >= 0) {
        software = (ms % 1000) != 0;
        if (software && !s->listening && (e = timeout_snapshot(s, &pending)) != 0)
            return nerr(e);
        /* Exact seconds use the host timer. For fractional seconds we also
         * enforce the millisecond deadline; round the host timer up. */
        e = so_setopt(s, FB_IPPROTO_TCP, FB_TCP_MAXUNACKTIME, &secs, sizeof(secs));
        if (e != 0 && e != 42 /* ENOPROTOOPT */ && e != 45 /* EOPNOTSUPP */)
            return nerr(e);
        if (ms != 0 && e != 0 && !software) {
            if (!s->listening && (e = timeout_snapshot(s, &pending)) != 0)
                return nerr(e);
            software = 1;
        }
    }
    s->user_timeout_ms = ms;
    s->timeout_software = software;
    if (pending > 0) {
        lkl_u64 now = OPS->time();

        if (s->timeout_active && (unsigned)pending < s->timeout_pending)
            s->timeout_progress = now;
        timeout_arm(s, (unsigned)pending, now);
    } else {
        timeout_disarm(s);
    }
    return 0;
}

static void
timeout_abort(struct net_sock *s)
{
    int linger[2] = { 1, 0 };           /* abort the native TCP connection, not a graceful FIN */

    if (s->guest_bound_len == 0) {
        struct lkl_host_socket_request r = {
            .address = s->guest_bound, .address_length = sizeof(s->guest_bound),
        };

        if (op_name(s, &r, 0) == 0)
            s->guest_bound_len = r.address_length;
    }
    lkl_host_hlock_lock(N.table_lock);
    untrack_binding(s);
    lkl_host_hlock_unlock(N.table_lock);
    (void)so_setopt(s, FB_SOL_SOCKET, FB_SO_LINGER, linger, sizeof(linger));
    (void)detach_close(s);
    park_sticky(s, FB_ETIMEDOUT);
    (void)net_upcall(NULL, s, 0);        /* wake epoll and blocking send/recv */
}

static unsigned
timeout_pump(unsigned wait_ms)
{
    lkl_u64 now = OPS->time(), due, remaining;
    unsigned active;

    lkl_host_hlock_lock(N.timeout_lock);
    active = N.timeout_count;
    if (active == 0) {
        N.timeout_check = 0;
        lkl_host_hlock_unlock(N.timeout_lock);
        return wait_ms;
    }
    due = N.timeout_check;
    if (now >= due) {
        N.timeout_check = now + TIMEOUT_POLL_MS * NS_PER_MS;
        lkl_host_hlock_unlock(N.timeout_lock);
        for (unsigned word = 0; word < SOCK_CHUNKS; word++) {
            lkl_u64 bits;

            lkl_host_hlock_lock(N.timeout_lock);
            bits = N.timeout_slots[word];
            lkl_host_hlock_unlock(N.timeout_lock);
            while (bits != 0) {
                unsigned bit = __builtin_ctzll(bits);
                struct net_sock *s = &N.chunks[word][bit];
                lkl_u8 state;
                int pending;

                bits &= bits - 1;
                lkl_u32 idle = 0;

                if (!__atomic_compare_exchange_n(&s->strand, &idle, ST_EXCL, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
                    continue;                       /* in use: the next tick */
                if (!s->timeout_active)
                    goto next_socket;
                if (timeout_queue(s, &pending) != 0 || pending <= 0) {
                    timeout_disarm(s);
                    goto next_socket;
                }
                if ((unsigned)pending < s->timeout_pending)
                    s->timeout_progress = now;
                s->timeout_pending = (unsigned)pending;
                if (now >= timeout_deadline(s)) {
                    /* Recheck ACK progress and connection state before aborting. */
                    if (timeout_state(s, &state) != 0 || !timeout_synchronized(state) ||
                        timeout_queue(s, &pending) != 0 || pending <= 0) {
                        timeout_disarm(s);
                        goto next_socket;
                    }
                    if ((unsigned)pending == s->timeout_pending) {
                        timeout_disarm(s);
                        timeout_abort(s);
                        goto next_socket;
                    }
                    s->timeout_progress = now;
                    s->timeout_pending = (unsigned)pending;
                }
                due = timeout_deadline(s);
                lkl_host_hlock_lock(N.timeout_lock);
                if (due < N.timeout_check)
                    N.timeout_check = due;
                lkl_host_hlock_unlock(N.timeout_lock);
next_socket:
                strand_release(s, ST_EXCL);
            }
        }
        lkl_host_hlock_lock(N.timeout_lock);
    }
    active = N.timeout_count;
    due = N.timeout_check;
    lkl_host_hlock_unlock(N.timeout_lock);
    if (!active)
        return wait_ms;
    remaining = due > now ? (due - now + NS_PER_MS - 1) / NS_PER_MS : 0;
    return remaining < wait_ms ? (unsigned)remaining : wait_ms;
}

/* Linux answers an option of a level the socket's family does not have like this (measured: fixtures/udp_sockopts.c on native Linux 6.6/6.8/7.0): an IPv6-level
 * option on an IPv4 socket is ENOPROTOOPT for setsockopt (EOPNOTSUPP for getsockopt); an IP-level option on an IPv6 socket is VALID there (v4-mapped traffic).
 * FreeBSD forwards it to the IPv4 code only when the IPv6 socket is dual-stack (the guest cleared IPV6_V6ONLY) and refuses it with EINVAL otherwise: then the
 * host cannot do it and it is accepted, remembered and dropped.  Wine's wineserver maps the errno (getsockopt(IPPROTO_IPV6, IPV6_V6ONLY) on an AF_INET socket). */
static int
op_setopt(struct net_sock *s, struct lkl_host_socket_request *r)
{
    int nl, nn, ign, e, v = 0, nv;

    if (r->level == LX_IPPROTO_IPV6 && s->family == LX_AF_INET)
        return -LX_ENOPROTOOPT;
    if (r->level == LX_IPPROTO_TCP && r->option_name == 1 && s->type == LX_SOCK_STREAM) {
        if (r->option == NULL || r->option_length < sizeof(v))
            return -LX_EINVAL;
        copy(&v, r->option, sizeof(v));
        kept_set(s, LX_IPPROTO_TCP, 1, v != 0);              /* the host socket stays TCP_NODELAY (tcp_nodelay_on); the guest sees its own value */
        return 0;
    }
    if (r->level == LX_IPPROTO_TCP && r->option_name == LX_TCP_USER_TIMEOUT && s->type == LX_SOCK_STREAM) {
        if (r->option == NULL || r->option_length < sizeof(v))
            return -LX_EINVAL;
        copy(&v, r->option, sizeof(v));
        return v < 0 ? -LX_EINVAL : timeout_set(s, v);
    }
    if (r->level == LX_SOL_SOCKET && r->option_name == 13) {
        /* SO_LINGER: only the zero linger (abortive close, RST) is done natively; N > 0 seconds would make the host's close sleep. */
        int lg[2] = { 0, 0 };

        if (r->option == NULL || r->option_length < sizeof(lg))
            return -LX_EINVAL;
        copy(lg, r->option, sizeof(lg));
        if (lg[0] != 0 && lg[1] == 0)
            return nerr(so_setopt(s, FB_SOL_SOCKET, FB_SO_LINGER, lg, sizeof(lg)));
        return 0;
    }
    e = lkl_net_sockopt_to_native(r->level, r->option_name, &nl, &nn, &ign);
    if (e != 0)
        return e;
    if (ign == NET_OPT_IGNORE)
        return 0;
    if (ign == NET_OPT_DST) {
        int other, on;

        if (r->option == NULL || r->option_length < sizeof(v))
            return -LX_EINVAL;
        copy(&v, r->option, sizeof(v));
        other = r->level == LX_IPPROTO_IP ? (r->option_name == 8 ? 20 : 8) : (r->option_name == 49 ? 74 : 49);
        if (!kept_get(s, r->level, other, &on))
            on = 0;
        nv = (v != 0) || on;                        /* the host's one switch: on while either Linux option is on */
        e = so_setopt(s, nl, nn, &nv, sizeof(nv));
        if (e == 0 || (e == FB_EINVAL && r->level == LX_IPPROTO_IP && s->family == LX_AF_INET6)) {
            kept_set(s, r->level, r->option_name, v != 0);      /* remembered only once the host accepted it (or, v6-only socket, cannot do it) */
            return 0;
        }
        return nerr(e);
    }
    if (ign != NET_OPT_NATIVE) {                    /* NET_OPT_KEEP / NET_OPT_MTU: the value is an int */
        if (r->option == NULL || r->option_length < sizeof(v))
            return -LX_EINVAL;
        copy(&v, r->option, sizeof(v));
        if (ign == NET_OPT_MTU) {
            if (v < 0 || v > 3)
                return -LX_EINVAL;
            nv = (v == 2 || v == 3);                /* IP_PMTUDISC_DO / PROBE: set the don't-fragment bit */
            e = so_setopt(s, nl, nn, &nv, sizeof(nv));
            if (e != 0 && !(e == FB_EINVAL && r->level == LX_IPPROTO_IP && s->family == LX_AF_INET6))
                return nerr(e);
        }
        kept_set(s, r->level, r->option_name, v);
        return 0;
    }
    if (nl == FB_SOL_SOCKET && (nn == FB_SO_SNDBUF || nn == FB_SO_RCVBUF) && r->option != NULL && r->option_length >= sizeof(v)) {
        copy(&v, r->option, sizeof(v));
        return nerr(set_buffer(s, nn, v));
    }
    e = so_setopt(s, nl, nn, r->option, r->option_length);
    if (e == FB_EINVAL && r->level == LX_IPPROTO_IP && s->family == LX_AF_INET6) {
        if (r->option != NULL && r->option_length >= sizeof(v))
            copy(&v, r->option, sizeof(v));
        kept_set(s, r->level, r->option_name, v);   /* host: IP-level option on a v6-only socket */
        return 0;
    }
    return nerr(e);
}

static int
op_getopt(struct net_sock *s, struct lkl_host_socket_request *r)
{
    int nl, nn, ign, e, synthetic, v;
    unsigned len = r->option_length;

    if (r->level == LX_SOL_SOCKET && (r->option_name == 38 || r->option_name == 39)) {
        if (r->option == NULL || r->option_length < sizeof(synthetic))
            return -LX_EINVAL;
        synthetic = r->option_name == 38 ? s->protocol : s->family;
        copy(r->option, &synthetic, sizeof(synthetic));
        r->option_length = sizeof(synthetic);
        return 0;
    }
    if (r->level == LX_SOL_SOCKET && r->option_name == 4 && r->option != NULL && r->option_length >= sizeof(int) &&
        (v = take_sticky(s)) != 0) {                         /* so_error already read by POLL: hand it out once */
        int err = lkl_net_errno_to_linux(v);

        copy(r->option, &err, sizeof(err));
        r->option_length = sizeof(err);
        return 0;
    }
    if (r->level == LX_IPPROTO_TCP && r->option_name == 1 && s->type == LX_SOCK_STREAM) {
        if (r->option == NULL || r->option_length < sizeof(int))
            return -LX_EINVAL;
        v = 0;
        (void)kept_get(s, LX_IPPROTO_TCP, 1, &v);
        copy(r->option, &v, sizeof(v));
        r->option_length = sizeof(v);
        return 0;
    }
    if (r->level == LX_IPPROTO_TCP && r->option_name == LX_TCP_USER_TIMEOUT && s->type == LX_SOCK_STREAM) {
        if (r->option_length > sizeof(s->user_timeout_ms))
            r->option_length = sizeof(s->user_timeout_ms);
        if (r->option_length != 0 && r->option == NULL)
            return -LX_EINVAL;
        copy(r->option, &s->user_timeout_ms, r->option_length);
        return 0;
    }
    /* Linux getsockopt on a level the socket's family does not have: EOPNOTSUPP (setsockopt: ENOPROTOOPT, see op_setopt). */
    if (r->level == LX_IPPROTO_IPV6 && s->family == LX_AF_INET)
        return -LX_EOPNOTSUPP;
    e = lkl_net_sockopt_to_native(r->level, r->option_name, &nl, &nn, &ign);
    if (e == -LX_ENOPROTOOPT && r->level != LX_SOL_SOCKET && r->level != LX_IPPROTO_IP && r->level != LX_IPPROTO_TCP &&
        r->level != LX_IPPROTO_IPV6 && r->level != 17 /* IPPROTO_UDP */)
        e = -LX_EOPNOTSUPP;                 /* Linux: getsockopt on a level the protocol does not know is EOPNOTSUPP */
    if (e != 0)
        return e;
    if (ign != NET_OPT_NATIVE) {
        if (r->option == NULL || r->option_length < sizeof(int))
            return -LX_EINVAL;
        v = 0;
        if (ign != NET_OPT_IGNORE)
            (void)kept_get(s, r->level, r->option_name, &v);
        copy(r->option, &v, sizeof(v));
        r->option_length = sizeof(v);
        return 0;
    }
    if (r->level == LX_IPPROTO_IP && s->family == LX_AF_INET6 && kept_get(s, r->level, r->option_name, &v)) {
        if (r->option == NULL || r->option_length < sizeof(v))
            return -LX_EINVAL;
        copy(r->option, &v, sizeof(v));         /* the host refused the option on this v6-only socket: the value that was accepted */
        r->option_length = sizeof(v);
        return 0;
    }
    e = KI->so_getsockopt(s->so, nl, nn, r->option, &len, cur_td());
    if (e == FB_EINVAL && r->level == LX_IPPROTO_IP && s->family == LX_AF_INET6) {
        v = (r->option_name == 2 /* IP_TTL */) ? 64 : 0;
        if (r->option == NULL || r->option_length < sizeof(v))
            return -LX_EINVAL;
        copy(r->option, &v, sizeof(v));         /* host: IP-level option on a v6-only socket: Linux's defaults */
        r->option_length = sizeof(v);
        return 0;
    }
    if (e != 0)
        return nerr(e);
    if (r->level == LX_SOL_SOCKET && r->option_name == 4 && len >= sizeof(int)) {
        int err;

        copy(&err, r->option, sizeof(err));
        err = lkl_net_errno_to_linux(err);
        copy(r->option, &err, sizeof(err));
    }
    r->option_length = len;
    return 0;
}

static int
op_ioctl(struct net_sock *s, struct lkl_host_socket_request *r)
{
    int n = 0, e;

    if (r->command != LX_SIOCINQ)
        return -LX_ENOTTY;
    if (poll_so_capable() && !s->listening) {
        n = (int)SOCK_LD32((const char *)s->so + KB->socket_so_rcv + KB->sockbuf_sb_acc);   /* FIONREAD: sbavail */
    } else {
        e = KI->kern_ioctl(cur_td(), s->fd, FB_FIONREAD, &n);
        if (e != 0)
            return nerr(e);
    }
    copy(r->option, &n, sizeof(n));
    return 0;
}

/* Keep the Linux handle alive after aborting its native connection. */
static int
timeout_closed(struct net_sock *s, int op, struct lkl_host_socket_request *r)
{
    int err;

    switch (op) {
    case LKL_HOST_SOCKET_POLL:
        return (r->events & (LKL_HOST_SOCKET_READABLE | LKL_HOST_SOCKET_WRITABLE | FB_EPOLLRDHUP)) |
               LKL_HOST_SOCKET_HANGUP | (peek_sticky(s) != 0 ? LKL_HOST_SOCKET_ERROR : 0);
    case LKL_HOST_SOCKET_SENDMSG:
    case LKL_HOST_SOCKET_RECVMSG:
        err = take_sticky(s);
        return err != 0 ? -LX_ETIMEDOUT : op == LKL_HOST_SOCKET_RECVMSG ? 0 : -LX_EPIPE;
    case LKL_HOST_SOCKET_GETSOCKOPT:
        if (r->level == LX_IPPROTO_TCP && r->option_name == LX_TCP_USER_TIMEOUT)
            return op_getopt(s, r);
        if (r->level != LX_SOL_SOCKET || r->option_name != 4)
            break;
        /* fall through */
    case LKL_HOST_SOCKET_GET_ERROR:
        if (r->option == NULL || r->option_length < sizeof(err))
            return -LX_EINVAL;
        err = lkl_net_errno_to_linux(take_sticky(s));
        copy(r->option, &err, sizeof(err));
        r->option_length = sizeof(err);
        return 0;
    case LKL_HOST_SOCKET_GETSOCKNAME:
        if (s->guest_bound_len != 0)
            return op_name(s, r, 0);
        break;
    case LKL_HOST_SOCKET_SETSOCKOPT:
        if (r->level == LX_IPPROTO_TCP && r->option_name == LX_TCP_USER_TIMEOUT)
            return op_setopt(s, r);
        break;
    default:
        break;
    }
    return -LX_ENOTCONN;
}

static int
net_exec(int op, struct lkl_host_socket_request *r)
{
    struct net_sock *s;
    int res;

    HOT_ADD(calls, 1);
    if (op == LKL_HOST_SOCKET_CREATE)
        return op_create(r);
    r->post_mask = 0;
    s = lookup(r->handle);
    if (s == NULL)
        return -LX_EBADF;
    if (s->fd < 0 && op != LKL_HOST_SOCKET_CLOSE)
        return timeout_closed(s, op, r);
    switch (op) {
    case LKL_HOST_SOCKET_CLOSE: res = op_close(s); break;
    case LKL_HOST_SOCKET_BIND: res = op_bind(s, r); break;
    case LKL_HOST_SOCKET_CONNECT: res = op_connect(s, r); break;
    case LKL_HOST_SOCKET_LISTEN: res = op_listen(s, r); break;
    case LKL_HOST_SOCKET_ACCEPT: res = op_accept(s, r); break;
    case LKL_HOST_SOCKET_GETSOCKNAME: res = op_name(s, r, 0); break;
    case LKL_HOST_SOCKET_GETPEERNAME: res = op_name(s, r, 1); break;
    case LKL_HOST_SOCKET_SENDMSG: res = op_send(s, r); break;
    case LKL_HOST_SOCKET_RECVMSG: res = op_recv(s, r); break;
    case LKL_HOST_SOCKET_SHUTDOWN: {
        int e = KI->so_shutdown(s->so, r->how, cur_td());

        if (e == FB_ECONNRESET)
            e = FB_ENOTCONN;                       /* a reset connection: Linux says it is not connected */
        res = nerr(e);
        if (res == 0 && (r->how == 1 || r->how == 2))
            s->shut_wr = 1;
        break;
    }
    case LKL_HOST_SOCKET_SETSOCKOPT: res = op_setopt(s, r); break;
    case LKL_HOST_SOCKET_GETSOCKOPT: res = op_getopt(s, r); break;
    case LKL_HOST_SOCKET_GET_ERROR:
        r->level = LX_SOL_SOCKET;
        r->option_name = 4;
        res = op_getopt(s, r);
        break;
    case LKL_HOST_SOCKET_POLL:
        /* A listener's pre-accept and a layout the fields cannot be trusted for need the descriptor table (worker only). */
        res = s->listening || !poll_so_capable() ? op_poll(s, r->events) : op_poll_so(s, r->events);
        break;
    case LKL_HOST_SOCKET_IOCTL: res = op_ioctl(s, r); break;
    default: res = -LX_EINVAL; break;
    }
    if (res < 0 && res != LKL_HOST_SOCKET_NOBUFS) {
        HOT_ADD(errors, 1);
        if (op >= 0 && op < 16)
            __atomic_add_fetch(&N.hist[op][(-res) & 127], 1, __ATOMIC_RELAXED);
    }
    return res;
}

/* ---- the lkl-net kthread and the request queue ----------------------------------------------- */

static void
close_all(void)
{
    unsigned i, j;

    for (i = 0; i < SOCK_CHUNKS && N.chunks[i] != NULL; i++)
        for (j = 0; j < SOCK_CHUNK; j++)
            if (N.chunks[i][j].live == 1)
                (void)op_close(&N.chunks[i][j]);
}
/* With more than one worker, worker 0 sleeps on its own word: its deadlines and the ICMP proxy wake it, queued calls wake the others. */
static lkl_u32 *
worker_word(unsigned worker)
{
    return worker == 0 && N.nworkers > 1 ? &N.timer_kick : &N.kick;
}

static struct net_call *
pop_call(const lkl_u32 *word, lkl_u32 *seen)
{
    struct net_call *c;

    /* The wake word is read BEFORE the scan: a producer that enqueues after the scan advances it. */
    *seen = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    lkl_host_hlock_lock(N.qlock);
    c = N.qhead;
    if (c != NULL) {
        N.qhead = c->next;
        if (N.qtail == c)
            N.qtail = NULL;
    }
    lkl_host_hlock_unlock(N.qlock);
    return c;
}

#ifdef LKL_HOST_TEST
/* tests/core_net_host.c: make the lkl-net thread leave WITHOUT closing (the leak lkl_net_fini must refuse), and drop the stuck state afterwards. */
int net_test_skip_close_all;
void net_test_abandon(void);
/* A test barrier between admission and queueing exercises teardown's race. */
void (*net_test_admission_hook)(void);
lkl_u32 net_test_inflight(void) { return (lkl_u32)((__atomic_load_n(&net_call_admission, __ATOMIC_ACQUIRE) & 0xfffffffeull) >> 1); }
static lkl_u32 net_test_direct[3];                /* send, recv, poll calls executed on the caller's thread */
lkl_u32 net_test_direct_count(int op)
{
    return __atomic_load_n(&net_test_direct[op == LKL_HOST_SOCKET_SENDMSG ? 0 : op == LKL_HOST_SOCKET_RECVMSG ? 1 : 2], __ATOMIC_RELAXED);
}
static lkl_u32 net_test_idle_wakes;               /* idle-wait returns of the workers */
lkl_u32 net_test_idle_wake_count(void) { return __atomic_load_n(&net_test_idle_wakes, __ATOMIC_RELAXED); }
lkl_u32 net_test_queued_calls(void)
{
    lkl_u32 count = 0;
    struct net_call *c;

    lkl_host_hlock_lock(N.qlock);
    for (c = N.qhead; c != NULL; c = c->next)
        count++;
    lkl_host_hlock_unlock(N.qlock);
    return count;
}
int net_test_dead_all_workers_seen(void)
{
    unsigned n = N.nworkers;
    lkl_u64 mask = n == 64 ? ~0ull : (1ull << n) - 1ull;

    return n != 0 && (__atomic_load_n(&N.dead_seen, __ATOMIC_ACQUIRE) & mask) == mask;
}
#endif

/* The word moves before its wake; only the worker needed for an ordinary
 * socket call is woken. Stop wakes all workers. */
static void
net_kick(void)
{
    __atomic_add_fetch(&N.kick, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake_one(&N.kick);
}

static void
net_kick_all(void)
{
    __atomic_add_fetch(&N.kick, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&N.kick);
    __atomic_add_fetch(&N.timer_kick, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&N.timer_kick);
}

/* Worker 0 only: an earlier deadline, or work for the ICMP proxy. */
static void
net_kick_timer(void)
{
    lkl_u32 *word = worker_word(0);

    __atomic_add_fetch(word, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(word);
}


/*
 * The lkl-net thread owns every native socket the guest opened: their descriptors live in ITS process (kproc lkl), so only it can close them.  HALT
 * with processes flags the core DEAD before lkl_net_fini runs; DEAD wakes sleepers and unwinds them, so an idle wait through the LKL-facing
 * semaphore ended this thread at once WITHOUT close_all().  The native sockets then outlived the host layer with their readiness upcall (net_upcall)
 * still armed, and the next TCP segment for them (the ssh session or the forwarded listener) ran blob code after lkl_host_fini had cleared the host
 * imports (11.4: NULL + 0x1b0 in the virtio ithread) or after kldunload had freed the blob (14.4: tcp_do_segment faulting into the unmapped image).
 * The idle wait is therefore DEAD-agnostic and the DEAD case is handled here: stop taking guest requests (their callers' stacks are gone), close
 * everything, exit.  A DEAD core with no fini yet is noticed within the wait's timeout.
 */
#define NET_DEAD_POLL_MS 100u                     /* DEAD: poll for the in-flight direct calls to drain */
#define NET_WAIT_FOREVER_MS 0xffffffffu           /* an idle worker sleeps until a producer kicks it (the host layer re-arms the sleep) */

#if LKL_TARGET_NET_ICMP
#include "net_icmp.inc"
#endif

/* Function timers (docs/PS5_FN_TIMERS.md): one request executed by the lkl-net thread, by operation. */
static void
net_ft_end(int op, lkl_u64 t0)
{
    switch (op) {
    case LKL_HOST_SOCKET_CONNECT:  LKL_FT_END("sock.connect", t0); break;
    case LKL_HOST_SOCKET_SENDMSG:  LKL_FT_END("sock.send", t0); break;
    case LKL_HOST_SOCKET_RECVMSG:  LKL_FT_END("sock.recv", t0); break;
    case LKL_HOST_SOCKET_POLL:     LKL_FT_END("sock.poll", t0); break;
    default:                       LKL_FT_END("sock.other", t0); break;     /* create, close, accept, bind, listen, names, options, shutdown, ioctl */
    }
}

static void
net_main(void *unused)
{
    unsigned worker = (unsigned)(unsigned long)unused;
    lkl_u32 *word = worker_word(worker);
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("net.worker"));

    for (;;) {
        struct net_call *c;
        unsigned batch = 0;
        lkl_u32 seen = 0;

        while (!lkl_host_is_dead() && (c = pop_call(word, &seen)) != NULL) {
            lkl_mw_found(&mw, word);                 /* a call found after a timed-out idle wait with the kick word unmoved: the caller's wake never came */
            struct lkl_sem *done = c->done;
            struct net_sock *owner = NULL;
            lkl_u64 ft0 = lkl_ft_tsc();
            lkl_u64 exec_ns = lkl_pf_active() ? lkl_pf_now_ns() : 0;
            int ft_op = c->op;
            if (__atomic_load_n(&N.cancel_unstarted, __ATOMIC_ACQUIRE)) {
                c->result = -LX_EAFNOSUPPORT;
            } else if (!__atomic_load_n(&c->abandoned, __ATOMIC_ACQUIRE) && c->owner != NULL && lookup(c->req.handle) != NULL &&
                       (owner = strand_claim(c->owner, ST_EXCL) ? c->owner : NULL) == NULL) {
                c->result = LKL_HOST_SOCKET_BUSY;        /* never wait behind the socket: the caller retries */
            } else if (!__atomic_load_n(&c->abandoned, __ATOMIC_ACQUIRE)) {
                if (c->queued_ns && lkl_pf_on(c->queued_ns))
                    lkl_pf_rec(0x702, lkl_pf_btid(), c->queued_ns, exec_ns,
                               c->req.handle, (lkl_u32)c->op, 0);
                c->result = net_exec(c->op, &c->req);
                if (exec_ns && lkl_pf_on(exec_ns)) {
                    lkl_u64 finish_ns = lkl_pf_now_ns();
                    lkl_pf_rec(0x703, lkl_pf_btid(), exec_ns, finish_ns,
                               c->req.handle, (lkl_u32)c->op,
                               (lkl_u32)c->result |
                               ((lkl_u64)(c->result > 0 ? c->result : 0) << 32));
                }
                net_ft_end(ft_op, ft0);
            }
            /* The semaphore and record outlive both threads until fini.
             * In particular, a DEAD caller cannot leave a stale stack frame
             * or free the semaphore under the worker's completion. */
            if (owner != NULL)
                strand_release(owner, ST_EXCL);
            if (!__atomic_load_n(&c->abandoned, __ATOMIC_ACQUIRE))
                OPS->sem_up(done);
            if (worker == 0 && (++batch & 31u) == 0)
                (void)timeout_pump(0);
        }
        if (lkl_host_is_dead()) {
#ifdef LKL_HOST_TEST
            __atomic_fetch_or(&N.dead_seen, 1ull << worker, __ATOMIC_RELEASE);
#endif
            /* DEAD callers may still be inside a direct native send.  The
             * final worker must keep every socket and upcall alive until
             * their admissions drain; queued callers unwind separately. */
            if (!(__atomic_load_n(&net_call_admission, __ATOMIC_ACQUIRE) &
                  0xfffffffeull))
                break;
            seen = __atomic_load_n(word, __ATOMIC_SEQ_CST);
            (void)lkl_mw_wait_ms_teardown(&mw, word, seen, NET_DEAD_POLL_MS);
            continue;
        }
#if LKL_TARGET_NET_ICMP
        if (worker == 0)
            icmp_pump();                             /* the ICMP proxy belongs to worker 0 */
#endif
        if (__atomic_load_n(&N.stop, __ATOMIC_ACQUIRE)) {
            lkl_host_hlock_lock(N.qlock);
            c = N.qhead;
            lkl_host_hlock_unlock(N.qlock);
            if (c == NULL &&
                !(__atomic_load_n(&net_call_admission, __ATOMIC_ACQUIRE) &
                  0xfffffffeull))
                break;
        }
        {
            lkl_u32 wait_ms = NET_WAIT_FOREVER_MS;
            int rc;

            if (worker == 0) {
                wait_ms = timeout_pump(wait_ms);                     /* software TCP_USER_TIMEOUT deadlines */
#if LKL_TARGET_NET_ICMP
                {
                    lkl_u32 icmp_ms = icmp_next_ms();               /* the oldest outstanding echo's expiry */

                    if (icmp_ms < wait_ms)
                        wait_ms = icmp_ms;
                }
#endif
            }
            /* Every producer moves N.kick before waking: net_kick (a call, a released strand), net_kick_all (stop, a timer deadline, the ICMP proxy),
             * net_call_leave (the last in-flight call under STOP or DEAD).  DEAD itself wakes this sleeper, and the wait then answers 1. */
            rc = lkl_mw_wait_ms(&mw, word, seen, wait_ms);
            if (rc == 1 && !lkl_host_is_dead())             /* no host layer to wake it: never spin */
                (void)lkl_mw_wait_ms_teardown(&mw, word, seen, NET_DEAD_POLL_MS);
#ifdef LKL_HOST_TEST
            __atomic_add_fetch(&net_test_idle_wakes, 1, __ATOMIC_RELAXED);
#endif
        }
    }
    if (__atomic_sub_fetch(&N.active_workers, 1, __ATOMIC_ACQ_REL) == 0) {
#ifdef LKL_HOST_TEST
        if (!net_test_skip_close_all)
#endif
            close_all();
#if LKL_TARGET_NET_ICMP
        if (N.icmp != NULL)
            icmp_close(N.icmp);                      /* its descriptor lives in this thread's process, like every guest socket */
#endif
    }
}

static void
net_call_leave(void)
{
    if (!(__atomic_sub_fetch(&net_call_admission, 2, __ATOMIC_SEQ_CST) &
          0xfffffffeull) && (__atomic_load_n(&N.stop, __ATOMIC_ACQUIRE) || lkl_host_is_dead()))
        net_kick_all();
}

static void
net_call_thread_exit(void *p)
{
    struct net_call *c = p;

    __atomic_store_n(&c->abandoned, 1, __ATOMIC_RELEASE);
    if (c->direct_owner != NULL) {
        strand_release(c->direct_owner, c->direct_mask);
        c->direct_owner = NULL;
    }
    if (__atomic_exchange_n(&c->active, 0, __ATOMIC_ACQ_REL))
        net_call_leave();
}

/* A native thread exits: its record (and semaphore) serves the next new one, so the pool is bounded by the threads alive at once.  Never under DEAD: a
 * worker may still name the record of an unwound caller. */
static void
net_call_tls_destroy(void *p)
{
    struct net_call *c = p;

    net_call_thread_exit(c);
    if (lkl_host_is_dead())
        return;
    lkl_host_hlock_lock(N.qlock);
    c->free_next = N.call_free;
    N.call_free = c;
    lkl_host_hlock_unlock(N.qlock);
}

/* host_sem_down unlinks its waiter before calling this on DEAD. TLS records
 * survive the unwind, so release admission here rather than in a destructor. */
static void
net_call_dead_cancel(void)
{
    net_call_thread_exit(OPS->tls_get(N.call_tls));
}

/* Admit one native call while the layer is up (net_call_leave() ends it). */
static int
net_call_enter(void)
{
    lkl_u64 admission = __atomic_load_n(&net_call_admission, __ATOMIC_ACQUIRE);
    lkl_u64 generation = admission >> 32;

    for (;;) {
        if (!(admission & 1) || admission >> 32 != generation)
            return 0;
        if (__atomic_compare_exchange_n(&net_call_admission, &admission,
                                        admission + 2, 0, __ATOMIC_SEQ_CST,
                                        __ATOMIC_ACQUIRE))
            return 1;
    }
}

static struct net_call *
net_call_self(void)
{
    struct net_call *c = OPS->tls_get(N.call_tls);

    if (c != NULL)
        return c;
    lkl_host_hlock_lock(N.qlock);
    c = N.call_free;
    if (c != NULL)
        N.call_free = c->free_next;
    lkl_host_hlock_unlock(N.qlock);
    if (c != NULL) {
        if (OPS->tls_set(N.call_tls, c) == 0)
            return c;
        lkl_host_hlock_lock(N.qlock);
        c->free_next = N.call_free;
        N.call_free = c;
        lkl_host_hlock_unlock(N.qlock);
        return NULL;
    }
    c = OPS->mem_alloc(sizeof(*c));
    if (c == NULL)
        return NULL;
    zero(c, sizeof(*c));
    c->done = OPS->sem_alloc(0);
    if (c->done == NULL || OPS->tls_set(N.call_tls, c) != 0) {
        if (c->done != NULL)
            OPS->sem_free(c->done);
        OPS->mem_free(c);
        return NULL;
    }
    lkl_host_hlock_lock(N.qlock);
    c->all_next = N.call_records;
    N.call_records = c;
    lkl_host_hlock_unlock(N.qlock);
    return c;
}

static int
net_call_prepare(struct net_call *c, int op, struct lkl_host_socket_request *r)
{
    c->req = *r;
    c->address_cap = r->address_length;
    c->option_cap = op == LKL_HOST_SOCKET_IOCTL ? sizeof(int) : r->option_length;
    c->local_address_cap = r->local_address_length;
    if ((r->address != NULL && r->address_length > sizeof(c->address)) ||
        (r->option != NULL && r->option_length > sizeof(c->option)) ||
        (r->local_address != NULL && r->local_address_length > sizeof(c->local_address)))
        return -LX_EINVAL;
    if (r->address != NULL) {
        if (op == LKL_HOST_SOCKET_BIND || op == LKL_HOST_SOCKET_CONNECT ||
            op == LKL_HOST_SOCKET_SENDMSG)
            copy(c->address, r->address, r->address_length);
        c->req.address = c->address;
    }
    if (r->option != NULL) {
        if (op == LKL_HOST_SOCKET_SETSOCKOPT)
            copy(c->option, r->option, r->option_length);
        c->req.option = c->option;
    }
    if (r->local_address != NULL)
        c->req.local_address = c->local_address;
    return 0;
}

static void
net_call_complete(struct net_call *c, int op, struct lkl_host_socket_request *r)
{
    if (c->result < 0)
        return;
    if (r->address != NULL && (op == LKL_HOST_SOCKET_RECVMSG ||
        op == LKL_HOST_SOCKET_GETSOCKNAME || op == LKL_HOST_SOCKET_GETPEERNAME))
        copy(r->address, c->address, c->req.address_length < c->address_cap ?
             c->req.address_length : c->address_cap);
    if (r->option != NULL && (op == LKL_HOST_SOCKET_GETSOCKOPT ||
        op == LKL_HOST_SOCKET_GET_ERROR || op == LKL_HOST_SOCKET_IOCTL))
        copy(r->option, c->option, op == LKL_HOST_SOCKET_IOCTL ? sizeof(int) :
             c->req.option_length < c->option_cap ?
             c->req.option_length : c->option_cap);
    if (r->local_address != NULL)
        copy(r->local_address, c->local_address,
             c->req.local_address_length < c->local_address_cap ?
             c->req.local_address_length : c->local_address_cap);
    r->result_handle = c->req.result_handle;
    r->result_flags = c->req.result_flags;
    r->address_length = c->req.address_length;
    r->option_length = c->req.option_length;
    r->local_address_length = c->req.local_address_length;
    r->hoplimit = c->req.hoplimit;
    r->tos = c->req.tos;
    r->traffic_class = c->req.traffic_class;
    r->post_mask = c->req.post_mask;
}

/* A connected datagram socket sending to another destination reconnects around the send (op_send): FreeBSD's udp_send answers EISCONN for a destination on a
 * connected socket, so that case needs the descriptor table and runs on a worker.  Sending to the peer itself is an ordinary connected send. */
static int
net_send_direct_ok(const struct net_sock *s, const struct lkl_host_socket_request *r)
{
    lkl_u8 nat[128] __attribute__((aligned(8)));
    unsigned natlen = 0;

    if (s->type != LX_SOCK_DGRAM || s->peer_len == 0 || r->address == NULL || r->address_length == 0)
        return 1;
    if (lkl_net_sockaddr_to_native(r->address, r->address_length, nat, &natlen) != 0)
        return 0;                                            /* the worker reports the error */
    rewrite_dest(s->type, r->address, r->address_length, nat, &natlen);
    return natlen == s->peer_len && memeq(nat, s->peer_nat, natlen);
}

/* The part of the socket a call that runs on the caller's thread needs, 0 for a call that needs the descriptor table (create, close, bind, connect,
 * listen, accept), which a worker runs alone on the socket. */
static lkl_u32
direct_need(int op, const struct lkl_host_socket_request *r)
{
    switch (op) {
    case LKL_HOST_SOCKET_SENDMSG:
        return ST_SND;
    case LKL_HOST_SOCKET_RECVMSG:
        return ST_RCV;
    case LKL_HOST_SOCKET_POLL:
        return poll_so_capable() ? ST_READER : 0;
    case LKL_HOST_SOCKET_SETSOCKOPT:              /* the user timeout's deadline state is the senders' too */
        return r->level == LX_IPPROTO_TCP && r->option_name == LX_TCP_USER_TIMEOUT ? ST_CTL | ST_SND : ST_CTL;
    case LKL_HOST_SOCKET_GETSOCKOPT:
    case LKL_HOST_SOCKET_GET_ERROR:
    case LKL_HOST_SOCKET_SHUTDOWN:
    case LKL_HOST_SOCKET_GETSOCKNAME:
    case LKL_HOST_SOCKET_GETPEERNAME:
        return ST_CTL;
    case LKL_HOST_SOCKET_IOCTL:
        return poll_so_capable() ? ST_CTL : 0;
    default:
        return 0;
    }
}

/* Run the call on the caller's thread: the socket with its part claimed (and recorded for the DEAD unwind).  NULL with *busy 0: queue the call; *busy 1:
 * that part is taken and the caller is told to come back.  No lock is taken. */
static struct net_sock *
net_direct_claim(int op, struct lkl_host_socket_request *r, struct net_call *c, int *busy)
{
    lkl_u32 need = direct_need(op, r);
    struct net_sock *s;

    *busy = 0;
    if (need == 0 || (s = lookup(r->handle)) == NULL ||
        (r->address != NULL && r->address_length > sizeof(c->address)) ||
        (r->option != NULL && r->option_length > sizeof(c->option)) ||
        (r->local_address != NULL && r->local_address_length > sizeof(c->local_address)) ||
        ((op == LKL_HOST_SOCKET_POLL || op == LKL_HOST_SOCKET_IOCTL) && s->listening))
        return NULL;
    if (!strand_claim(s, need)) {
        *busy = lookup(r->handle) == s;               /* a closed one is queued and answers EBADF */
        return NULL;
    }
    c->direct_owner = s;
    c->direct_mask = need;
    /* The slot may have been closed and reused between the lookup and the claim: validate again with the part held (a close needs the whole socket). */
    if (lookup(r->handle) != s || ((op == LKL_HOST_SOCKET_POLL || op == LKL_HOST_SOCKET_IOCTL) && s->listening) ||
        (op == LKL_HOST_SOCKET_SENDMSG && !net_send_direct_ok(s, r))) {
        c->direct_owner = NULL;
        strand_release(s, need);
        return NULL;
    }
    return s;
}

int
lkl_net_host_socket(void *opaque, int op, struct lkl_host_socket_request *r)
{
    struct net_call *c;
    int result;
    lkl_u64 ft0;

    (void)opaque;
    if (r == NULL)
        return -LX_EINVAL;
    if (op == LKL_HOST_SOCKET_REGISTER_IRQ) {
        if (r->buffer == NULL || r->length != sizeof(*N.ready))
            return -LX_EINVAL;
        __atomic_store_n(&N.irq, r->irq, __ATOMIC_RELEASE);
        __atomic_store_n(&N.ready, r->buffer, __ATOMIC_RELEASE);
        return 0;
    }
    if (!net_call_enter())
        return -LX_EAFNOSUPPORT;
#ifdef LKL_HOST_TEST
    if (net_test_admission_hook != NULL)
        net_test_admission_hook();
#endif
    ft0 = lkl_ft_tsc();
    c = net_call_self();
    if (c == NULL) {
        if (!(__atomic_sub_fetch(&net_call_admission, 2, __ATOMIC_SEQ_CST) &
              0xfffffffeull) && __atomic_load_n(&N.stop, __ATOMIC_ACQUIRE))
            net_kick_all();
        return -LX_ENOMEM;
    }
    c->direct_owner = NULL;
    __atomic_store_n(&c->active, 1, __ATOMIC_RELEASE);
    {
        int busy;
        struct net_sock *s = net_direct_claim(op, r, c, &busy);

        if (busy) {
            __atomic_store_n(&c->active, 0, __ATOMIC_RELEASE);
            net_call_leave();
            return LKL_HOST_SOCKET_BUSY;
        }
        if (s != NULL) {
            lkl_u64 exec_ns = lkl_pf_active() ? lkl_pf_now_ns() : 0;
            lkl_u64 ft_exec = lkl_ft_tsc();

#ifdef LKL_HOST_TEST
            if (op == LKL_HOST_SOCKET_SENDMSG || op == LKL_HOST_SOCKET_RECVMSG || op == LKL_HOST_SOCKET_POLL)
                __atomic_add_fetch(&net_test_direct[op == LKL_HOST_SOCKET_SENDMSG ? 0 : op == LKL_HOST_SOCKET_RECVMSG ? 1 : 2], 1, __ATOMIC_RELAXED);
#endif
            result = net_exec(op, r);
            if (exec_ns && lkl_pf_on(exec_ns)) {
                lkl_u64 finish_ns = lkl_pf_now_ns();

                lkl_pf_rec(0x703, lkl_pf_btid(), exec_ns, finish_ns,
                           r->handle, (lkl_u32)op, (lkl_u32)result |
                           ((lkl_u64)(result > 0 ? result : 0) << 32));
            }
            net_ft_end(op, ft_exec);
            strand_release(s, c->direct_mask);
            c->direct_owner = NULL;
            __atomic_store_n(&c->active, 0, __ATOMIC_RELEASE);
            net_call_leave();
            LKL_FT_END("sock.call", ft0);
            /* A native nonblocking call can finish after HALT sets DEAD.
             * A direct caller has no sem_down to notice that transition:
             * release its socket/admission first, then unwind the entry. */
            if (lkl_host_is_dead())
                lkl_host_dead(lkl_host_dead_reason());
            return result;
        }
    }
    result = net_call_prepare(c, op, r);
    if (result) {
        __atomic_store_n(&c->active, 0, __ATOMIC_RELEASE);
        net_call_leave();
        return result;
    }
    c->next = NULL;
    c->op = op;
    c->queued_ns = lkl_pf_active() ? lkl_pf_now_ns() : 0;
    c->enq_ns = OPS->time();
    __atomic_store_n(&c->abandoned, 0, __ATOMIC_RELEASE);
    if (op != LKL_HOST_SOCKET_CREATE) {
        lkl_u32 idx = (lkl_u32)r->handle - 1u;
        struct net_sock *chunk = idx < SOCK_LIMIT
            ? __atomic_load_n(&N.chunks[idx / SOCK_CHUNK], __ATOMIC_ACQUIRE)
            : NULL;

        c->owner = chunk != NULL ? &chunk[idx % SOCK_CHUNK] : NULL;
    } else
        c->owner = NULL;
    lkl_host_hlock_lock(N.qlock);
    if (N.qtail != NULL)
        N.qtail->next = c;
    else
        N.qhead = c;
    N.qtail = c;
    lkl_host_hlock_unlock(N.qlock);
    net_kick();
    host_op_sem_down_cleanup(c->done, net_call_dead_cancel);
    result = c->result;
    net_call_complete(c, op, r);
    __atomic_store_n(&c->active, 0, __ATOMIC_RELEASE);
    net_call_leave();
    LKL_FT_END("sock.call", ft0);               /* queue wait + execution */
    if (lkl_host_is_dead())
        lkl_host_dead(lkl_host_dead_reason());
    return result;
}

int
lkl_net_adopt(int fd, unsigned long *handle)
{
    struct net_sock *s;
    int e;

    if (!net_call_enter())
        return 50;                               /* ENETDOWN */
    e = slot_alloc(LX_AF_INET, LX_SOCK_STREAM, FB_IPPROTO_TCP, handle, &s);
    if (e != 0) {
        e = 24;                                  /* EMFILE: the hosted-socket table */
    } else {
        e = attach(s, fd, NULL);
        if (e != 0)
            slot_free(s);
        else
            ST_ADD(created, 1);
    }
    net_call_leave();
    return e;
}

void
lkl_net_drop(unsigned long handle)
{
    struct net_sock *s;

    if (!net_call_enter())
        return;
    s = lookup(handle);
    if (s != NULL && strand_claim(s, ST_EXCL)) { /* nobody else has the handle: the socket is free */
        (void)op_close(s);
        strand_release(s, ST_EXCL);
    }
    net_call_leave();
}

int
lkl_net_init(const lkl_u8 guest_ipv4[4])
{
    if (__atomic_load_n(&N.up, __ATOMIC_ACQUIRE))
        return LKL_EALREADY;
    if (KB->sizeof_msghdr != 48 || KB->sizeof_iovec != 16 || KB->sizeof_sockaddr_in != 16 ||
        KB->sizeof_sockaddr_in6 != 28 || KB->sizeof_sockaddr_storage != 128 || KB->sizeof_uio > 160 ||
        !KI->kern_socket || !KI->kern_bindat || !KI->kern_connectat || !KI->kern_listen || !KI->kern_accept ||
        !KI->sosend || !KI->kern_sendit || !KI->kern_setsockopt || !KI->kern_close || !KI->free_soname ||
        !KI->kern_ioctl || !KI->soreceive || !KI->fget || !KI->fdrop || !KI->soupcall_set ||
        !KI->soupcall_clear || !KI->solisten_upcall_set || !KI->so_setsockopt || !KI->so_getsockopt ||
        !KI->so_shutdown || !KI->so_sockaddr || !KI->pause_sbt)
        return LKL_ENOSYS;
    zero(&N, sizeof(N));
    if (guest_ipv4 != NULL)
        copy(N.guest_ipv4, guest_ipv4, 4);
    N.free_chunks = ~0ull;
    N.qlock = lkl_host_hlock_alloc();
    if (N.qlock == NULL)
        goto nomem;
    N.table_lock = lkl_host_hlock_alloc();
    if (N.table_lock == NULL)
        goto nomem;
    N.timeout_lock = lkl_host_hlock_alloc();
    if (N.timeout_lock == NULL)
        goto nomem;
    N.call_tls = OPS->tls_alloc(net_call_tls_destroy);
    if (N.call_tls == NULL)
        goto nomem;
    N.src = lkl_host_irq_src_alloc(net_irq_fn, NULL, NULL);
    if (N.src < 0)
        goto nomem;
    lkl_host_irq_src_set_class(N.src, LKL_IRQ_SRC_NETWORK);
#if LKL_TARGET_NET_ICMP
    (void)icmp_init();                               /* fails soft: without its block every echo is a drop_down count */
#endif
    N.nworkers = lkl_host_irq_pump_count();
    if (N.nworkers == 0 || N.nworkers > 64)
        N.nworkers = 1;
    __atomic_store_n(&N.active_workers, N.nworkers, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < N.nworkers; i++) {
        N.tids[i] = OPS->thread_create(net_main, (void *)(unsigned long)i);
        if (N.tids[i] == 0) {
            __atomic_sub_fetch(&N.active_workers, N.nworkers - i, __ATOMIC_ACQ_REL);
            __atomic_store_n(&N.stop, 1, __ATOMIC_RELEASE);
            net_kick_all();
            N.nworkers = i;
            for (unsigned j = 0; j < i; j++) {
                if (lkl_host_thread_join_bounded(N.tids[j], 100) != 0) {
                    __atomic_store_n(&N.up, 1, __ATOMIC_RELEASE);
                    return LKL_EBUSY;                /* a live worker still owns the table and locks */
                }
                N.tids[j] = 0;
            }
            lkl_host_irq_src_free(N.src);
#if LKL_TARGET_NET_ICMP
            icmp_free();
#endif
            goto nomem;
        }
    }
    __atomic_store_n(&N.up, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&net_call_admission,
                     ((__atomic_load_n(&net_call_admission, __ATOMIC_RELAXED) &
                       ~0xffffffffull) + (1ull << 32)) | 1ull,
                     __ATOMIC_RELEASE);
    return 0;
nomem:
    if (N.call_tls) OPS->tls_free(N.call_tls);
    if (N.timeout_lock) lkl_host_hlock_free(N.timeout_lock);
    if (N.table_lock) lkl_host_hlock_free(N.table_lock);
    if (N.qlock) lkl_host_hlock_free(N.qlock);
    zero(&N, sizeof(N));
    return LKL_ENOMEM;
}

/* One ring line per (op, errno) that failed at least 1000 times: a guest spinning on a failing call shows up here. */
static void
emit_error_histogram(void)
{
    unsigned op, e;

    for (op = 0; op < 16; op++)
        for (e = 0; e < 128; e++) {
            lkl_u32 c = N.hist[op][e];
            char b[96], d[12];
            int n = 0, k;
            static const char pre[] = "{\"event\":\"core_net_errs\",\"op\":";

            if (c < 1000)
                continue;
            for (k = 0; pre[k]; k++)
                b[n++] = pre[k];
            k = 0; { unsigned v = op; do d[k++] = (char)('0' + v % 10); while ((v /= 10) != 0); } while (k) b[n++] = d[--k];
            for (const char *t = ",\"errno\":"; *t; t++) b[n++] = *t;
            k = 0; { unsigned v = e; do d[k++] = (char)('0' + v % 10); while ((v /= 10) != 0); } while (k) b[n++] = d[--k];
            for (const char *t = ",\"count\":"; *t; t++) b[n++] = *t;
            k = 0; { lkl_u32 v = c; do d[k++] = (char)('0' + v % 10); while ((v /= 10) != 0); } while (k) b[n++] = d[--k];
            b[n++] = '}';
            b[n++] = '\n';
            lkl_host_log_write(b, n);
        }
}

/* "core: net_fini refused: sockets=N upcalls=M" into the log ring (formatted by hand: no libc in the blob). */
static void
log_leak(lkl_u32 sockets, lkl_u32 upcalls)
{
    char b[96], d[12];
    int n = 0, k;
    static const char pre[] = "core: net_fini refused, native objects remain: sockets=";
    static const char mid[] = " upcalls=";

    for (k = 0; pre[k]; k++)
        b[n++] = pre[k];
    k = 0; { lkl_u32 v = sockets; do d[k++] = (char)('0' + v % 10); while ((v /= 10) != 0); } while (k) b[n++] = d[--k];
    for (k = 0; mid[k]; k++)
        b[n++] = mid[k];
    k = 0; { lkl_u32 v = upcalls; do d[k++] = (char)('0' + v % 10); while ((v /= 10) != 0); } while (k) b[n++] = d[--k];
    b[n++] = '\n';
    lkl_host_log_write(b, n);
}

static void
net_call_records_free(void)
{
    OPS->tls_free(N.call_tls);
    while (N.call_records != NULL) {
        struct net_call *c = N.call_records;

        N.call_records = c->all_next;
        OPS->sem_free(c->done);
        OPS->mem_free(c);
    }
}

static lkl_u64
net_close_admission(void)
{
    lkl_u64 gate = __atomic_load_n(&net_call_admission, __ATOMIC_ACQUIRE);

    while ((gate & 1) &&
           !__atomic_compare_exchange_n(&net_call_admission, &gate,
                                        gate & ~1ull, 0, __ATOMIC_SEQ_CST,
                                        __ATOMIC_ACQUIRE))
        ;
    return gate;
}

static void
net_cancel_queued(void)
{
    struct net_call *c;

    lkl_host_hlock_lock(N.qlock);
    c = N.qhead;
    N.qhead = N.qtail = NULL;
    lkl_host_hlock_unlock(N.qlock);
    while (c != NULL) {
        struct net_call *next = c->next;

        c->result = -LX_EAFNOSUPPORT;
        if (!__atomic_load_n(&c->abandoned, __ATOMIC_ACQUIRE))
            OPS->sem_up(c->done);
        c = next; /* sem_up permits the previous caller to reuse its record */
    }
}

/* Bare K1 HALT frees Linux memory inside lkl_sys_halt, before core teardown.
 * Keep Linux alive while rejecting new admissions, canceling unstarted calls
 * without dereferencing guest buffers, and joining the executing workers.
 * The ordinary fini owns socket/upcall cleanup; EBUSY leaves all RAM pinned. */
int
lkl_net_halt_prepare(void)
{
    int rc;

    if (N.qlock == NULL)
        return 0;
    (void)net_close_admission();
    __atomic_store_n(&N.cancel_unstarted, 1, __ATOMIC_RELEASE);
    net_cancel_queued();
    rc = lkl_net_fini();
    if (rc != 0)
        net_kick_all();
    return rc;
}

/*
 * Fails closed: the native sockets and their readiness upcalls (net_upcall points into the blob) must be gone before the core may finish.  The lkl-net
 * thread closes them (their descriptors live in its process); if any remain after it exited, nobody can close them any more, so fini refuses and stays
 * up: lkl_core_teardown reports "net" busy, HALT fails, and the unload gate (lkl_core_counts: upcalls_armed + sockets_live while net_up) refuses.  A
 * freed blob with a live upcall panics FreeBSD on the next segment.
 */
int
lkl_net_fini(void)
{
    if (N.qlock == NULL)
        return 0;
    {
        lkl_u64 gate = net_close_admission();
        __atomic_store_n(&N.stop, 1, __ATOMIC_RELEASE);
        net_kick_all();                              /* idle workers sleep without a timer: tell them STOP is set, also when calls are still in flight */
        if (gate & 0xfffffffeull)
            return LKL_EBUSY;
    }
    for (unsigned i = 0; i < N.nworkers; i++) {
        if (N.tids[i] == 0)
            continue;
        if (lkl_host_thread_join_bounded(N.tids[i], 100) != 0)
            return LKL_EBUSY;                        /* all workers must stop before the table can be freed */
        N.tids[i] = 0;
    }
    emit_error_histogram();
    if (N.st.sockets_live != 0 || N.st.upcalls_armed != 0) {
        log_leak(N.st.sockets_live, N.st.upcalls_armed);
        return LKL_EBUSY;
    }
    /* Close admission before looking at the reader count. A reader that
     * started earlier pins the table; retries can still finish its release. */
    __atomic_store_n(&N.up, 0, __ATOMIC_SEQ_CST);
    {   /* A reader in native code may never return. Keep its table pinned and
         * let the next DEAD HALT retry instead of spinning inside this HALT. */
        lkl_u32 refs = __atomic_load_n(&net_dump_refs, __ATOMIC_SEQ_CST);

        if (refs) {
            (void)lkl_host_wait_ms_teardown(&net_dump_refs, refs, 10);
            if (__atomic_load_n(&net_dump_refs, __ATOMIC_SEQ_CST) != 0)
                return LKL_EBUSY;
        }
    }
    lkl_host_irq_src_free(N.src);
#if LKL_TARGET_NET_ICMP
    icmp_free();
#endif
    net_call_records_free();
    lkl_host_hlock_free(N.timeout_lock);
    lkl_host_hlock_free(N.table_lock);
    lkl_host_hlock_free(N.qlock);
    free_chunks();
    zero(&N, sizeof(N));
    return 0;
}

void
lkl_net_stats(struct lkl_net_stats *out)
{
#define LD(f) out->f = __atomic_load_n(&N.st.f, __ATOMIC_RELAXED)      /* the lkl-net thread and the guest's calls update these concurrently */
    LD(created); LD(accepted); LD(closed); LD(sockets_live); LD(upcalls_armed);
    out->sent_bytes = HOT_SUM(sent_bytes); out->received_bytes = HOT_SUM(received_bytes);
    out->calls = HOT_SUM(calls); out->errors = HOT_SUM(errors); out->irq_raises = HOT_SUM(irq_raises); out->irq_skipped = HOT_SUM(irq_skips);
    LD(sockets_peak); LD(slots_full); LD(native_fd_full);
#undef LD
}

void
lkl_net_socket_line(void)
{
    lkl_u32 live, peak;
    lkl_u64 slot_full, native_fd_full, opened, closed;

    if (!__atomic_load_n(&N.up, __ATOMIC_ACQUIRE))
        return;
    live = __atomic_load_n(&N.st.sockets_live, __ATOMIC_RELAXED);
    peak = __atomic_load_n(&N.st.sockets_peak, __ATOMIC_RELAXED);
    slot_full = __atomic_load_n(&N.st.slots_full, __ATOMIC_RELAXED);
    native_fd_full = __atomic_load_n(&N.st.native_fd_full, __ATOMIC_RELAXED);
    opened = __atomic_load_n(&N.st.created, __ATOMIC_RELAXED) + __atomic_load_n(&N.st.accepted, __ATOMIC_RELAXED);   /* a growing opened - closed is a leak */
    closed = __atomic_load_n(&N.st.closed, __ATOMIC_RELAXED);
    lkl_printf("ps5: stats: host-sockets live=%u peak=%u limit=%u slot_full=%llu native_fd_full=%llu opened=%llu closed=%llu\n",
        live, peak, (unsigned)SOCK_LIMIT, (unsigned long long)slot_full, (unsigned long long)native_fd_full,
        (unsigned long long)opened, (unsigned long long)closed);
}

#ifndef LKL_HIDDEN
#define LKL_HIDDEN __attribute__((visibility("hidden")))
#endif
extern int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) LKL_HIDDEN;

/*
 * NT1: one self-contained line for the periodic carriers (body only, <= 199 characters, never a Linux call):
 *   net q=<queued calls> oldest_ms=<age of the head call> workers=<running>/<started> upcalls=<armed>/<sockets live> calls=<n> err=<n> tx=<bytes> rx=<bytes> irq=<raises>
 *       herr=<op>:<errno>:+<delta>,...  (the three largest failure deltas since the previous call of this function: the "core_net_errs" histogram that was teardown-only)
 * The delta state is a static: call it from ONE thread (the 15 s stats line today, the trail thread later).
 */
int
lkl_net_io_line(char *buf, unsigned long n)
{
    static lkl_u32 prev[16][128];
    lkl_u32 best[3] = { 0, 0, 0 }, bop[3] = { 0, 0, 0 }, ber[3] = { 0, 0, 0 };
    lkl_u32 depth = 0, k;
    lkl_u64 oldest_ms = 0, now;
    unsigned op, e;
    unsigned long o;
    int r;

    if (n == 0 || !__atomic_load_n(&N.up, __ATOMIC_ACQUIRE))
        return 0;
    now = OPS->time();
    lkl_host_hlock_lock(N.qlock);
    {
        struct net_call *c;

        for (c = N.qhead; c != NULL && depth < 100000; c = c->next)
            depth++;
        c = N.qhead;
        if (c != NULL && c->enq_ns != 0 && now > c->enq_ns)
            oldest_ms = (now - c->enq_ns) / 1000000ull;
    }
    lkl_host_hlock_unlock(N.qlock);
    for (op = 0; op < 16; op++)
        for (e = 0; e < 128; e++) {
            lkl_u32 cur = __atomic_load_n(&N.hist[op][e], __ATOMIC_RELAXED), d;

            if (cur == prev[op][e])
                continue;
            d = cur >= prev[op][e] ? cur - prev[op][e] : cur;            /* the table was zeroed by a teardown in between */
            prev[op][e] = cur;
            for (k = 0; k < 3; k++)
                if (d > best[k]) {
                    lkl_u32 j;

                    for (j = 2; j > k; j--) {
                        best[j] = best[j - 1]; bop[j] = bop[j - 1]; ber[j] = ber[j - 1];
                    }
                    best[k] = d; bop[k] = op; ber[k] = e;
                    break;
                }
        }
    r = host_snprintf(buf, n,
        "net q=%u oldest_ms=%llu workers=%u/%u upcalls=%u/%u calls=%llu err=%llu tx=%llu rx=%llu irq=%llu herr=",
        depth, (unsigned long long)oldest_ms, __atomic_load_n(&N.active_workers, __ATOMIC_RELAXED), N.nworkers,
        __atomic_load_n(&N.st.upcalls_armed, __ATOMIC_RELAXED), __atomic_load_n(&N.st.sockets_live, __ATOMIC_RELAXED),
        (unsigned long long)HOT_SUM(calls), (unsigned long long)HOT_SUM(errors),
        (unsigned long long)HOT_SUM(sent_bytes), (unsigned long long)HOT_SUM(received_bytes),
        (unsigned long long)HOT_SUM(irq_raises));
    if (r < 0)
        return 0;
    o = (unsigned long)r < n ? (unsigned long)r : n - 1;
    for (k = 0; k < 3 && best[k] != 0 && o + 1 < n; k++) {
        r = host_snprintf(buf + o, n - o, "%s%u:%u:+%u", k ? "," : "", bop[k], ber[k], best[k]);
        if (r < 0)
            break;
        o += (unsigned long)r < n - o ? (unsigned long)r : n - o - 1;
    }
    if (k == 0 && o + 2 < n) {
        buf[o++] = '-';
        buf[o] = '\0';
    }
    return (int)o;
}

static int
dump_put(char *b, int n, const char *key, lkl_u64 v)
{
    char d[24];
    int k = 0;

    while (*key)
        b[n++] = *key++;
    do d[k++] = (char)('0' + v % 10); while ((v /= 10) != 0);
    while (k)
        b[n++] = d[--k];
    return n;
}

/* One ring line of net bridge state for stall diagnosis (SNAPF_THREADS only, reads without a lock: counters, never a Linux call).  Compare
 * "raises" (upcalls that raised the irq source) with "irq_fn" (lkl-irq ran net_irq_fn) and "trigger" (lkl_trigger_irq calls): raises > irq_fn
 * with a quiet system means the wake is stuck between the sockbuf upcall and lkl-irq; trigger_err != 0 means Linux refused the interrupt.
 * The census counts the bridge-side flags of live slots: a listener with pend > 0 or a connecting slot is what a lost wake would be waiting on. */
void
lkl_net_dump(void)
{
    char b[640];                                 /* all fields at their maximum decimal widths */
    struct lkl_host_socket_ready *ready;
    int n = 0;
    unsigned i, j;
    lkl_u32 live = 0, listening = 0, connecting = 0, pend = 0, sticky = 0, shut = 0;

    __atomic_add_fetch(&net_dump_refs, 1, __ATOMIC_SEQ_CST);   /* pin published chunks against lkl_net_fini */
    if (!__atomic_load_n(&N.up, __ATOMIC_SEQ_CST)) {
        __atomic_sub_fetch(&net_dump_refs, 1, __ATOMIC_SEQ_CST);
        lkl_host_wake(&net_dump_refs);
        return;
    }
    for (i = 0; i < SOCK_CHUNKS; i++) {
        const struct net_sock *chunk = __atomic_load_n(&N.chunks[i], __ATOMIC_ACQUIRE);

        if (chunk == NULL)
            break;
        for (j = 0; j < SOCK_CHUNK; j++) {
            const struct net_sock *s = &chunk[j];

            if (__atomic_load_n(&s->live, __ATOMIC_ACQUIRE) != 1)
                continue;
            live++;
            listening += s->listening != 0;
            connecting += s->connecting != 0;
            pend += s->npend != 0;
            sticky += peek_sticky(s) != 0;
            shut += s->shut_wr != 0;
        }
    }
    n = dump_put(b, n, "{\"event\":\"core_net_dump\",\"raises\":", HOT_SUM(irq_raises));
    n = dump_put(b, n, ",\"irq_fn\":", __atomic_load_n(&N.dbg.irq_fn, __ATOMIC_RELAXED));
    n = dump_put(b, n, ",\"irq_skip\":", __atomic_load_n(&N.dbg.irq_skip, __ATOMIC_RELAXED));
    n = dump_put(b, n, ",\"trigger\":", __atomic_load_n(&N.dbg.trigger, __ATOMIC_RELAXED));
    n = dump_put(b, n, ",\"trigger_err\":", __atomic_load_n(&N.dbg.trigger_err, __ATOMIC_RELAXED));
    n = dump_put(b, n, ",\"last_trigger_err\":", (lkl_u32)-__atomic_load_n(&N.dbg.last_trigger_err, __ATOMIC_RELAXED));
    n = dump_put(b, n, ",\"slots_live\":", live);
    n = dump_put(b, n, ",\"listening\":", listening);
    n = dump_put(b, n, ",\"connecting\":", connecting);
    n = dump_put(b, n, ",\"listener_pend\":", pend);
    n = dump_put(b, n, ",\"sticky_err\":", sticky);
    n = dump_put(b, n, ",\"shut_wr\":", shut);
    n = dump_put(b, n, ",\"upcalls_armed\":", __atomic_load_n(&N.st.upcalls_armed, __ATOMIC_RELAXED));
    n = dump_put(b, n, ",\"inflight\":", (__atomic_load_n(&net_call_admission, __ATOMIC_RELAXED) & 0xfffffffeull) >> 1);
    n = dump_put(b, n, ",\"kick\":", __atomic_load_n(&N.kick, __ATOMIC_RELAXED));
    n = dump_put(b, n, ",\"calls\":", HOT_SUM(calls));
    n = dump_put(b, n, ",\"errors\":", HOT_SUM(errors));
    n = dump_put(b, n, ",\"slots_peak\":", __atomic_load_n(&N.st.sockets_peak, __ATOMIC_RELAXED));
    n = dump_put(b, n, ",\"slots_limit\":", SOCK_LIMIT);
    n = dump_put(b, n, ",\"slots_full\":", __atomic_load_n(&N.st.slots_full, __ATOMIC_RELAXED));
    n = dump_put(b, n, ",\"native_fd_full\":", __atomic_load_n(&N.st.native_fd_full, __ATOMIC_RELAXED));
    ready = __atomic_load_n(&N.ready, __ATOMIC_ACQUIRE);
    n = dump_put(b, n, ",\"ready_words\":", ready == NULL ? 0 : __atomic_load_n(&ready->words, __ATOMIC_RELAXED));
    b[n++] = '}';
    b[n++] = '\n';
    __atomic_sub_fetch(&net_dump_refs, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&net_dump_refs);
    lkl_host_log_write(b, n);
#if LKL_TARGET_NET_ICMP
    lkl_net_icmp_line();                         /* the ICMP proxy's counters (also written by the periodic stats line on the PS5 target) */
#endif
}

#ifdef LKL_HOST_TEST
void
net_test_abandon(void)
{
#if LKL_TARGET_NET_ICMP
    icmp_free();
#endif
    lkl_host_irq_src_free(N.src);
    net_call_records_free();
    lkl_host_hlock_free(N.timeout_lock);
    lkl_host_hlock_free(N.table_lock);
    lkl_host_hlock_free(N.qlock);
    free_chunks();
    zero(&N, sizeof(N));
}
#endif
