/*
 * bridge.c - FreeBSD-side half of the socket bridge.  See lkl_bridge.h.
 *
 * Every kern_* call runs on the single lkl-bridge kthread (the descriptors are in its process table), so the connection table needs no lock;
 * the endpoint table is also read by Linux threads (EP_GET, under the hlock).  Other threads only enqueue requests and wait on a word.
 * Pipe relays (RELAY_*, the clipboard between an outer compositor and a nested one) are connection-scoped records of the same single thread: no lock either.
 * Nothing here prints.
 */
#include <stddef.h>
#include "net_xlate.h"
#include "lkl_bridge.h"
#include "window.h"
#include "lkl_kimports.h"
#include "lkl_kabi.h"
#include "lkl_host.h"
#include "lkl_ft.h"
#include "lkl_mw.h"
#include "fd_acct.h"

extern struct lkl_kimports lkl_core_imports __attribute__((visibility("hidden")));
extern struct lkl_kabi lkl_core_kabi __attribute__((visibility("hidden")));
int lkl_trigger_irq(int irq);                    /* LKL kernel: takes the lease itself */
int lkl_bridge_register_ops(const struct lkl_bridge_ops *ops);   /* LKL kernel (arch/lkl/kernel/bridge.c) */

#define KI (&lkl_core_imports)
#define KB (&lkl_core_kabi)
#define OPS (&lkl_core_host_ops)

#define EP_MAX     LKL_BRIDGE_MAX_EP
#define CONN_MAX   64u
#define SB_RCV     (KB->k_SO_RCV)
#define SB_SND     (KB->k_SO_SND)
#define UIOSEG_SYS 1
#define UIO_RD     0
#define FB_AF_UNIX 1
#define FB_SO_SNDBUF 0x1001
#define FB_SO_RCVBUF 0x1002
#define FB_SCM_RIGHTS 1
#define FB_M_WAITOK 0x0002
#define FB_MT_CONTROL 14
#define FB_EINVAL 22
#define BR_SOCKBUF (256u * 1024u)
#define BR_IDLE_MS 100u
#define BR_NAME_FB 104u                         /* sockaddr_un sun_path on FreeBSD */
#define FB_SOCK_CLOEXEC 0x10000000
#define FB_SO_TYPE 0x1008
#define FB_FIONBIO 0x8004667eUL                /* _IOW('f', 126, int) */
#define FB_ESPIPE 29
#define FB_EPIPE 32
#define FB_SIGPIPE 13
#define FB_SO_NOSIGPIPE 0x0800
#define UIO_WR 1
#define RELAY_MAX 32u                           /* live relays in total */
#define RELAY_PER_CONN 8u                       /* live relays of one connection */
#define RELAY_CHUNK (16u * 1024u)               /* bytes per RELAY_READ / RELAY_WRITE */

/* internal calls (beyond LKL_BRIDGE_OP_*) */
#define BR_CALL_ADD 100
#define BR_CALL_REMOVE 101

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

struct fb_sockaddr_un {
    lkl_u8 len, family;
    char path[BR_NAME_FB];
};
_Static_assert(sizeof(struct fb_sockaddr_un) == 106, "FreeBSD sockaddr_un");

struct br_ep {
    lkl_u32 state;                               /* 0 free, 1 live, 2 removed: slot kept until its connections are gone */
    lkl_u32 gen;
    lkl_u32 kind, mode, gid, uid, max_conn, conns, flags;
    int dirfd;                                   /* in the kproc table */
    char guest_path[LKL_BRIDGE_PATH_MAX];
    char host_name[LKL_BRIDGE_PATH_MAX];
};

#if LKL_MM_DIAG
_Static_assert(CONN_MAX == LKL_BRIDGE_DIAG_CONNS, "bridge diag connection count");
#define DIAG_ADD(c, f, n) do { __atomic_add_fetch(&(c)->diag.f, (n), __ATOMIC_RELAXED); __atomic_add_fetch(&B.diag.f, (n), __ATOMIC_RELAXED); } while (0)
#else
#define DIAG_ADD(c, f, n) do { } while (0)
#endif

struct br_conn {
    lkl_u32 live, gen, ep;
    int fd;
    void *fp, *so;
    int aborted;                                 /* a descriptor arrived that cannot be bridged: every later call fails */
#if LKL_MM_DIAG
    struct lkl_bridge_recv_diag diag;
#endif
};

/* A pipe relay: the native end the core reads or writes on behalf of one Linux pipe end (the guest relay thread moves the bytes).  A relay lives and dies with its parent
 * connection; the guest's RELAY_CLOSE retires it earlier. */
struct br_relay {
    lkl_u32 state;                               /* 0 free, 1 live, 2 dead: the parent connection is gone and no descriptor is held (ops answer ECONNRESET until RELAY_CLOSE or reuse) */
    lkl_u32 gen, conn, conn_gen, dir;            /* handle generation; parent conn index and generation; LKL_BRIDGE_RELAY_DIR_* */
    int fd, peer;                                /* fd: the descriptor read (TO_GUEST: a socketpair end) or written (TO_SERVER); peer: the other socketpair end until the SEND exported it, else -1 */
    void *fp, *so;                               /* TO_GUEST: the file reference and the socket behind fd (receive upcall armed) */
};

struct br_call {
    struct br_call *next;
    int op;
    struct lkl_bridge_request *req;
    struct lkl_ctl_bridge_args *ctl;
    void *fp;                                    /* ADD: the controller's fget() reference (dropped by the controller) */
    int result;
    lkl_u32 done;
    lkl_u32 async;                               /* a pending record */
    lkl_u32 parked;                              /* async: 0 the caller waits in the host, BR_PARKED it left with PENDING (the call irq announces `done`), BR_ANSWERED */
    lkl_u64 enq_ns;                              /* OPS->time() when queued: age of the head call (lkl_bridge_line) */
};

/*
 * A call of a guest thread that can wait in Linux (request->async): the thread holds a CPU and the bridge thread may sleep for host memory (mbufs,
 * socket and shared-memory objects, an import's pages), so after BR_FAST_MS the thread gets LKL_BRIDGE_PENDING and polls when the data irq says so.
 * The record is core memory and holds copies of the request and its rights: nothing on the guest thread's stack is touched once it has left.
 */
#define BR_PEND_MAX 64u                          /* the bridge's kernel threads (two per connection, relays) and memfd callers; none free: wait in the host */
#define BR_FAST_MS 2u                            /* an idle bridge thread answers in microseconds */
#define BR_PARKED 1u
#define BR_ANSWERED 2u

struct br_pend {
    struct br_call c;
    struct lkl_bridge_request req;
    struct lkl_bridge_right rights[LKL_BRIDGE_MAX_RIGHTS];
    lkl_u32 used, gen;
};

static struct {
    struct br_ep eps[EP_MAX];
    struct br_conn conns[CONN_MAX];
    struct br_relay relays[RELAY_MAX];
    int src_data, src_cfg, src_call;             /* lkl-irq sources */
    void *qlock;                                 /* hlock: queue and endpoint table */
    struct br_call *qhead, *qtail;
    lkl_u32 kick;
    lkl_thread_t tid;
    lkl_u32 up, stop, inflight, version;
    struct br_pend pend[BR_PEND_MAX];            /* under qlock: used, gen */
    struct lkl_bridge_stats st;
#if LKL_MM_DIAG
    struct lkl_bridge_recv_diag diag;
#endif
} B;

static lkl_u32 init_state;                       /* 0 down, 1 starting, 2 up (outside B: zero(&B) must not reset a live gate) */
static int reg_irq[3];                           /* Linux irq numbers (atomic), survive fini: a new kernel registers again */

#define ST_ADD(f, n) __atomic_add_fetch(&B.st.f, (n), __ATOMIC_RELAXED)
#define ST_SUB(f, n) __atomic_sub_fetch(&B.st.f, (n), __ATOMIC_RELAXED)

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

static unsigned long
slen(const char *s, unsigned long max)
{
    unsigned long n = 0;

    while (n < max && s[n] != '\0')
        n++;
    return n;
}

static int
nerr(int fb_errno)
{
    if (fb_errno == 2)                           /* ENOENT: the server's socket name is absent (core/net's table has no use for it) */
        return -LX_ENOENT;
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

/* ---- connection table (bridge thread only) --------------------------------------------------- */

static unsigned long
make_handle(lkl_u32 idx, lkl_u32 gen)
{
    return ((unsigned long)gen << 16) | (idx + 1u);
}

static struct br_conn *
conn_lookup(unsigned long handle)
{
    lkl_u32 idx = (lkl_u32)(handle & 0xffffu), gen = (lkl_u32)(handle >> 16);
    struct br_conn *c;

    if (idx == 0 || idx > CONN_MAX)
        return NULL;
    c = &B.conns[idx - 1];
    return (c->live == 1 && c->gen == gen) ? c : NULL;
}

/* readiness upcall: sockbuf lock held, never sleeps, never takes the lease */
static int
br_upcall(void *so, void *arg, int waitflag)
{
    (void)so;
    (void)arg;
    (void)waitflag;
    ST_ADD(irq_raises, 1);
    lkl_host_irq_raise(__atomic_load_n(&B.src_data, __ATOMIC_RELAXED));
    return 0;                                    /* SU_OK */
}

static void
irq_fire(int kind)
{
    int irq = __atomic_load_n(&reg_irq[kind], __ATOMIC_ACQUIRE);

    if (irq > 0)
        (void)lkl_trigger_irq(irq);
}

static void br_irq_data(void *unused) { lkl_u64 t0 = lkl_ft_tsc(); (void)unused; irq_fire(LKL_BRIDGE_IRQ_DATA); LKL_FT_END("irq.bridge", t0); }       /* lkl-irq kthread */
static void br_irq_cfg(void *unused) { lkl_u64 t0 = lkl_ft_tsc(); (void)unused; irq_fire(LKL_BRIDGE_IRQ_CONFIG); LKL_FT_END("irq.bridge", t0); }
static void br_irq_call(void *unused) { lkl_u64 t0 = lkl_ft_tsc(); (void)unused; irq_fire(LKL_BRIDGE_IRQ_CALL); LKL_FT_END("irq.bridge", t0); }

/* Function timers (docs/PS5_FN_TIMERS.md): one request executed by the lkl-bridge thread, by operation. */
static void
br_ft_end(int op, lkl_u64 t0)
{
    switch (op) {
    case LKL_BRIDGE_OP_OPEN:        LKL_FT_END("bridge.open", t0); break;
    case LKL_BRIDGE_OP_SEND:        LKL_FT_END("bridge.send", t0); break;
    case LKL_BRIDGE_OP_RECV:        LKL_FT_END("bridge.recv", t0); break;
    default:                        LKL_FT_END("bridge.other", t0); break;  /* shutdown, close, relay_*, BR_CALL_ADD / BR_CALL_REMOVE (the ctl endpoint table) */
    }
}

/* Walk and free a received control mbuf chain; collect the SCM_RIGHTS descriptors (soreceive installed them into OUR table: every one must be closed
 * exactly once by the caller).  Returns the TOTAL number received; only the first `max` are stored, the rest are closed here. */
static lkl_u32
rights_collect(void *control, int *fds, lkl_u32 max)
{
    void *m, *next;
    lkl_u32 nfd = 0;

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
                break;
            if (level == FB_SOL_SOCKET && type == FB_SCM_RIGHTS && clen > 16) {
                lkl_u32 n = (clen - 16) / 4, i;

                for (i = 0; i < n; i++) {
                    int fd;

                    copy(&fd, d + off + 16 + 4 * i, 4);
                    lkl_fd_acct_open(LKL_FA_BRIDGE);         /* installed in our table by the receive; classified or closed by op_recv */
                    if (nfd < max) {
                        fds[nfd] = fd;
                    } else {
                        (void)KI->kern_close(cur_td(), fd);
                        lkl_fd_acct_close(LKL_FA_BRIDGE);
                    }
                    nfd++;                                   /* the TOTAL: more than `max` is a violation the caller resets */
                }
            }
            off += (long)((clen + 7u) & ~7u);
        }
    }
    if (control != NULL)
        KI->m_freem(control);
    return nfd;
}

/* ---- pipe relays (bridge thread only) --------------------------------------------------------- */

static struct br_relay *
relay_lookup(unsigned long handle)
{
    lkl_u32 idx = (lkl_u32)(handle & 0xffffu), gen = (lkl_u32)(handle >> 16);
    struct br_relay *rl;

    if (idx == 0 || idx > RELAY_MAX)
        return NULL;
    rl = &B.relays[idx - 1];
    return (rl->state != 0 && rl->gen == gen) ? rl : NULL;
}

/* Release the native objects of a live relay.  Once: the caller retires the record (state 0 or 2). */
static void
relay_shut(struct br_relay *rl)
{
    void *td = cur_td();

    if (rl->so != NULL) {
        KI->soupcall_clear(rl->so, SB_RCV);
        ST_SUB(upcalls_armed, 1);
    }
    if (rl->fd >= 0) {
        (void)KI->kern_close(td, rl->fd);
        lkl_fd_acct_close(LKL_FA_RELAY);
    }
    if (rl->peer >= 0) {
        (void)KI->kern_close(td, rl->peer);
        lkl_fd_acct_close(LKL_FA_RELAY);
    }
    if (rl->fp != NULL)
        KI->fdrop(rl->fp, td);
    rl->fd = rl->peer = -1;
    rl->fp = rl->so = NULL;
    ST_ADD(relays_closed, 1);
}

static void
relay_drop(struct br_relay *rl)
{
    relay_shut(rl);
    rl->state = 0;
}

/* The connection (index, generation) is released or aborted: its relays go with it; their records stay dead until the guest closes them. */
static void
relay_kill_conn(lkl_u32 cidx, lkl_u32 cgen)
{
    lkl_u32 i;

    for (i = 0; i < RELAY_MAX; i++) {
        struct br_relay *rl = &B.relays[i];

        if (rl->state == 1 && rl->conn == cidx && rl->conn_gen == cgen) {
            relay_shut(rl);
            rl->state = 2;
        }
    }
}

/* A descriptor arrived that cannot be bridged: every later call on the connection fails, and its relays are closed. */
static void
conn_abort(struct br_conn *c)
{
    c->aborted = 1;
    relay_kill_conn((lkl_u32)(c - B.conns), c->gen);
}

/* A blank record for a new relay of connection c, or NULL (counted in relays_rejected) at the per-connection or global limit.  A dead record is reused when no slot is
 * free (its handle then answers EBADF); a live one never is.  The caller sets state 1 once the native objects exist. */
static struct br_relay *
relay_alloc(struct br_conn *c)
{
    lkl_u32 cidx = (lkl_u32)(c - B.conns), i, live = 0, mine = 0, gen;
    struct br_relay *freep = NULL, *deadp = NULL, *rl;

    for (i = 0; i < RELAY_MAX; i++) {
        struct br_relay *p = &B.relays[i];

        if (p->state == 1) {
            live++;
            if (p->conn == cidx && p->conn_gen == c->gen)
                mine++;
        } else if (p->state == 0) {
            if (freep == NULL)
                freep = p;
        } else if (deadp == NULL) {
            deadp = p;
        }
    }
    rl = freep != NULL ? freep : deadp;
    if (live >= RELAY_MAX || mine >= RELAY_PER_CONN || rl == NULL) {
        ST_ADD(relays_rejected, 1);
        return NULL;
    }
    gen = rl->gen + 1u;
    if ((gen & 0xffffu) == 0)
        gen = 1;
    zero(rl, sizeof(*rl));
    rl->gen = gen;
    rl->conn = cidx;
    rl->conn_gen = c->gen;
    rl->fd = rl->peer = -1;
    return rl;
}

static void
conn_release(struct br_conn *c)
{
    void *td = cur_td();

    relay_kill_conn((lkl_u32)(c - B.conns), c->gen);
    KI->soupcall_clear(c->so, SB_RCV);
    KI->soupcall_clear(c->so, SB_SND);
    ST_SUB(upcalls_armed, 2);
    (void)KI->kern_close(td, c->fd);
    lkl_fd_acct_close(LKL_FA_BRIDGE);
    KI->fdrop(c->fp, td);
    B.eps[c->ep].conns--;
    c->live = 0;
    c->fd = -1;
    c->fp = c->so = NULL;
    ST_SUB(conns_live, 1);
    ST_ADD(closed, 1);
}

/* ---- operations (bridge thread) ------------------------------------------------------------------ */

static int
op_open(struct lkl_bridge_request *r)
{
    void *td = cur_td();
    struct fb_sockaddr_un sa;
    struct br_ep *ep;
    struct br_conn *c = NULL;
    lkl_u32 idx, ei, i, gen = 0;
    int e, fd, v, dirfd;
    void *fp = NULL;
    char name[LKL_BRIDGE_PATH_MAX];
    unsigned long nl;

    ei = (lkl_u32)(r->handle & 0xffu);
    if (ei >= EP_MAX)
        return -LX_ENOENT;
    ep = &B.eps[ei];
    lkl_host_hlock_lock(B.qlock);
    if (ep->state != 1 || ep->gen != (lkl_u32)(r->handle >> 8)) {
        lkl_host_hlock_unlock(B.qlock);
        return -LX_ENOENT;
    }
    if (ep->conns >= ep->max_conn) {
        lkl_host_hlock_unlock(B.qlock);
        return -LX_EMFILE;
    }
    dirfd = ep->dirfd;
    copy(name, ep->host_name, sizeof(name));
    lkl_host_hlock_unlock(B.qlock);
    for (i = 0; i < CONN_MAX; i++)
        if (B.conns[i].live == 0) {
            c = &B.conns[i];
            idx = i;
            break;
        }
    if (c == NULL)
        return -LX_EMFILE;
    nl = slen(name, sizeof(name));
    if (nl == 0 || nl >= BR_NAME_FB)
        return -LX_EINVAL;
    zero(&sa, sizeof(sa));
    sa.family = FB_AF_UNIX;
    sa.len = (lkl_u8)(2 + nl + 1);
    copy(sa.path, name, nl);
    e = KI->kern_socket(td, FB_AF_UNIX, FB_SOCK_STREAM | FB_SOCK_NONBLOCK, 0);
    if (e != 0) {
        ST_ADD(open_failed, 1);
        return nerr(e);
    }
    fd = (int)td_rv0(td);
    lkl_fd_acct_open(LKL_FA_BRIDGE);
    v = (int)BR_SOCKBUF;
    (void)KI->kern_setsockopt(td, fd, FB_SOL_SOCKET, FB_SO_SNDBUF, &v, UIOSEG_SYS, sizeof(v));
    (void)KI->kern_setsockopt(td, fd, FB_SOL_SOCKET, FB_SO_RCVBUF, &v, UIOSEG_SYS, sizeof(v));
    e = KI->kern_connectat(td, dirfd, fd, &sa);
    if (e == 0)
        e = KI->fget(td, fd, NULL, &fp);
    if (e != 0) {
        (void)KI->kern_close(td, fd);
        lkl_fd_acct_close(LKL_FA_BRIDGE);
        ST_ADD(open_failed, 1);
        return nerr(e);
    }
    gen = c->gen + 1u;
    if ((gen & 0xffffu) == 0)
        gen = 1;
    zero(c, sizeof(*c));
    c->gen = gen;
    c->ep = ei;
    c->fd = fd;
    c->fp = fp;
    c->so = *(void **)((char *)fp + KB->file_f_data);
    c->live = 1;
    ep->conns++;
    KI->soupcall_set(c->so, SB_RCV, br_upcall, NULL);
    KI->soupcall_set(c->so, SB_SND, br_upcall, NULL);
    ST_ADD(upcalls_armed, 2);
    ST_ADD(conns_live, 1);
    ST_ADD(opened, 1);
    r->result_handle = make_handle(idx, gen);
    return 0;
}

/* A control mbuf carrying SCM_RIGHTS for descriptors `fds` of OUR table (FreeBSD layout: u32 len, int level, int type, ints at offset 16). */
static void *
rights_control(const int *fds, lkl_u32 n)
{
    lkl_u32 len = 16 + 4 * n, space = (len + 7u) & ~7u;
    lkl_u32 level = FB_SOL_SOCKET, type = FB_SCM_RIGHTS;
    void *m;
    lkl_u8 *d;

    if (KI->m_get2 == NULL)
        return NULL;
    m = KI->m_get2((int)space, FB_M_WAITOK, FB_MT_CONTROL, 0);
    if (m == NULL)
        return NULL;
    d = *(lkl_u8 **)((lkl_u8 *)m + KB->mbuf_m_data);
    zero(d, space);
    copy(d, &len, 4);
    copy(d + 4, &level, 4);
    copy(d + 8, &type, 4);
    copy(d + 16, fds, 4 * n);
    *(int *)((lkl_u8 *)m + KB->mbuf_m_len) = (int)space;
    return m;
}

/* A descriptor with nothing to share.  wlroots sends /dev/null with wl_keyboard.keymap(NO_KEYMAP) whenever its seat has a keyboard without a keymap (an outer virtual
 * keyboard that has not set one yet): true when a positional one-byte read returns end-of-file at once (/dev/null, an empty file).  A pipe, a socket or a file with
 * content fails (ESPIPE) or returns data and is not inert: those are not bridged (the connection is reset). */
static int
fd_is_empty(void *td, int fd)
{
    lkl_u8 uiob[160] __attribute__((aligned(8))), byte = 0;
    struct fb_iovec iov = { &byte, 1 };
    int e;

    zero(uiob, sizeof(uiob));
    *(void **)(uiob + KB->uio_uio_iov) = &iov;
    *(int *)(uiob + KB->uio_uio_iovcnt) = 1;
    *(long long *)(uiob + KB->uio_uio_offset) = 0;
    *(long *)(uiob + KB->uio_uio_resid) = 1;
    *(int *)(uiob + KB->uio_uio_segflg) = UIOSEG_SYS;
    *(int *)(uiob + KB->uio_uio_rw) = UIO_RD;
    *(void **)(uiob + KB->uio_uio_td) = td;
    e = KI->kern_preadv(td, fd, uiob, 0);
    return e == 0 && *(long *)(uiob + KB->uio_uio_resid) == 1;
}

/* A kernel-space uio over one iovec (the layout fd_is_empty and op_recv build by hand). */
static void
uio_init(lkl_u8 *uiob, struct fb_iovec *iov, unsigned long len, int rw, void *td)
{
    zero(uiob, 160);
    *(void **)(uiob + KB->uio_uio_iov) = iov;
    *(int *)(uiob + KB->uio_uio_iovcnt) = 1;
    *(long long *)(uiob + KB->uio_uio_offset) = 0;
    *(long *)(uiob + KB->uio_uio_resid) = (long)len;
    *(int *)(uiob + KB->uio_uio_segflg) = UIOSEG_SYS;
    *(int *)(uiob + KB->uio_uio_rw) = rw;
    *(void **)(uiob + KB->uio_uio_td) = td;
}

/* A kern_writev that returned EPIPE has QUEUED SIGPIPE on this thread (dofilewrite for a pipe whose reader is gone; soo_write for a socket without SO_NOSIGPIPE).  A kproc thread
 * neither ignores nor blocks it, and a queued signal makes the thread's next PCATCH sleep return ERESTART at once (the core would spin): drop it from the thread's own pending set
 * (td_siglist: sigset_t = 4 x u32, signal n = bit n-1; the signal went to THIS thread, which is the only one that touches its set here).  The atomic AND keeps other bits. */
static void
sigpipe_clear(void *td)
{
    if (KB->thread_td_siglist != LKL_KABI_ABSENT)
        __atomic_fetch_and((lkl_u32 *)((char *)td + KB->thread_td_siglist), ~(1u << (FB_SIGPIPE - 1)), __ATOMIC_SEQ_CST);
}

/* A descriptor the server sent that is neither shared memory nor empty: a pipe WRITE end becomes a relay (right RELAY, direction TO_SERVER: the guest reads a Linux pipe and
 * RELAY_WRITEs the bytes to it).  "Pipe" here: not a socket (SO_TYPE answers ENOTSOCK), writable (a zero-byte write is accepted; a read end fails EBADF) and not seekable (a
 * zero-byte positional write fails ESPIPE; a regular file or a device accepts it).  FreeBSD's own pipe(2) descriptors are both read/write, so there only the kind is checked.  A
 * named FIFO is a vnode and is refused with the files.  Returns 1 when adopted (the relay owns fd from then on), 0 when this is not such a descriptor or the relay limit is hit
 * (nothing consumed).  The descriptor's own SIGPIPE is the caller's problem: the zero-byte write to a pipe whose reader is gone fails EPIPE and queues SIGPIPE on this thread, which
 * is cleared here; EPIPE alone does not disqualify the descriptor (the guest's first RELAY_WRITE then answers EPIPE).  Without the thread's siglist offset in the KABI there is no
 * way to undo that signal, so no pipe is adopted. */
static int
relay_adopt(struct br_conn *c, int fd, unsigned long *handle)
{
    void *td = cur_td();
    lkl_u8 uiob[160] __attribute__((aligned(8)));
    struct fb_iovec iov = { NULL, 0 };
    struct br_relay *rl;
    unsigned int vlen = sizeof(int);
    int v = 0, e, nb = 1;

    if (KI->kern_writev == NULL || KI->kern_pwritev == NULL || KI->kern_ioctl == NULL || KI->kern_getsockopt == NULL || KB->thread_td_siglist == LKL_KABI_ABSENT)
        return 0;
    if (KI->kern_getsockopt(td, fd, FB_SOL_SOCKET, FB_SO_TYPE, &v, UIOSEG_SYS, &vlen) == 0)
        return 0;                                /* a socket: not a relay (and no zero-byte write that could send an empty datagram) */
    uio_init(uiob, &iov, 0, UIO_WR, td);
    e = KI->kern_writev(td, fd, uiob);
    if (e == FB_EPIPE)
        sigpipe_clear(td);
    if (e != 0 && e != FB_EPIPE)
        return 0;
    uio_init(uiob, &iov, 0, UIO_WR, td);
    if (KI->kern_pwritev(td, fd, uiob, 0) != FB_ESPIPE)
        return 0;
    rl = relay_alloc(c);
    if (rl == NULL)
        return 0;
    if (KI->kern_ioctl(td, fd, FB_FIONBIO, &nb) != 0)
        return 0;                                /* the record stays blank (state 0) */
    rl->dir = LKL_BRIDGE_RELAY_DIR_TO_SERVER;
    rl->fd = fd;
    rl->state = 1;
    lkl_fd_acct_move(LKL_FA_BRIDGE, LKL_FA_RELAY);
    ST_ADD(relays_opened, 1);
    *handle = make_handle((lkl_u32)(rl - B.relays), rl->gen);
    return 1;
}

/* The relay a SEND right names: a live relay of THIS connection, of the direction the right says, whose peer end is still ours, and not named twice in one message. */
static struct br_relay *
relay_for_send(struct br_conn *c, const struct lkl_bridge_right *rt, struct br_relay *const *named, lkl_u32 nnamed)
{
    struct br_relay *rl = relay_lookup(rt->handle);
    lkl_u32 i;

    if (rl == NULL || rl->state != 1 || rl->conn != (lkl_u32)(c - B.conns) || rl->conn_gen != c->gen || rl->peer < 0 || rl->dir != rt->flags)
        return NULL;
    for (i = 0; i < nnamed; i++)
        if (named[i] == rl)
            return NULL;
    return rl;
}

static int
op_send(struct br_conn *c, struct lkl_bridge_request *r)
{
    void *td = cur_td(), *control = NULL;
    struct fb_iovec iov = { r->buffer, r->length };
    struct fb_msghdr mh;
    struct br_relay *rls[LKL_BRIDGE_MAX_RIGHTS];   /* NULL: an exported window descriptor; else the relay whose peer end rides in the message */
    int fds[LKL_BRIDGE_MAX_RIGHTS], e;
    lkl_u32 nfd = 0, i, ngpu = 0;

    if (c->aborted)
        return -LX_ECONNRESET;
    if (r->nrights != 0) {
        if (r->rights == NULL || r->nrights > LKL_BRIDGE_MAX_RIGHTS)
            return -LX_EINVAL;
        for (i = 0; i < r->nrights; i++) {
            const struct lkl_bridge_right *rt = &r->rights[i];
            struct br_relay *rl = NULL;
            int fd = -1;

            if (rt->kind == LKL_BRIDGE_RIGHT_RELAY) {
                rl = relay_for_send(c, rt, rls, nfd);
                if (rl != NULL)
                    fd = rl->peer;
                else
                    ST_ADD(relays_rejected, 1);
            } else if ((rt->kind == LKL_BRIDGE_RIGHT_SHM || rt->kind == LKL_BRIDGE_RIGHT_OBJ) && lkl_win_export(rt->handle, &fd) != 0) {
                fd = -1;
            } else if (rt->kind == LKL_BRIDGE_RIGHT_GPU) {
                /* S2: a Linux dma-buf of a host-3D virtio-gpu blob goes out as the FreeBSD shared-memory object behind the blob (a new descriptor of this thread's table) */
                if (rt->handle == 0 || rt->handle > 0xffffffffu || lkl_gpu_blob_export((lkl_u32)rt->handle, &fd) != 0)
                    fd = -1;
                else
                    ngpu++;
            }
            if (fd >= 0 && rt->kind == LKL_BRIDGE_RIGHT_GPU)
                lkl_fd_acct_open(LKL_FA_GPU);            /* the blob export installed a new descriptor in our table (window.c counts its own exports as win) */
            if (fd < 0) {
                while (nfd != 0) {
                    nfd--;
                    if (rls[nfd] == NULL) {
                        (void)KI->kern_close(td, fds[nfd]);       /* a relay's peer end is closed with the relay */
                        lkl_fd_acct_close(r->rights[nfd].kind == LKL_BRIDGE_RIGHT_GPU ? LKL_FA_GPU : LKL_FA_WIN);
                    }
                }
                ST_ADD(rights_rejected, 1);
                conn_abort(c);
                return -LX_ECONNRESET;
            }
            rls[nfd] = rl;
            fds[nfd++] = fd;
        }
        control = rights_control(fds, nfd);
        if (control == NULL) {
            while (nfd != 0) {
                nfd--;
                if (rls[nfd] == NULL) {
                    (void)KI->kern_close(td, fds[nfd]);
                    lkl_fd_acct_close(r->rights[nfd].kind == LKL_BRIDGE_RIGHT_GPU ? LKL_FA_GPU : LKL_FA_WIN);
                }
            }
            return -LX_ENOMEM;                   /* the guest closes the relays it opened */
        }
    }
    zero(&mh, sizeof(mh));
    mh.iov = &iov;
    mh.iovlen = 1;
    e = KI->kern_sendit(td, c->fd, &mh, FB_MSG_DONTWAIT | FB_MSG_NOSIGNAL, control, UIOSEG_SYS);   /* consumes `control` whatever happens */
    for (i = 0; i < nfd; i++) {
        if (rls[i] == NULL) {
            (void)KI->kern_close(td, fds[i]);            /* the message holds its own file references */
            lkl_fd_acct_close(r->rights[i].kind == LKL_BRIDGE_RIGHT_GPU ? LKL_FA_GPU : LKL_FA_WIN);
        } else if (e == 0) {
            (void)KI->kern_close(td, rls[i]->peer);      /* the peer end is with the server now */
            lkl_fd_acct_close(LKL_FA_RELAY);
            rls[i]->peer = -1;
        } else if (e != FB_EWOULDBLOCK) {
            relay_drop(rls[i]);                          /* the SEND failed for good: both ends go */
        }                                                /* EWOULDBLOCK: the guest retries with the same right */
    }
    if (e == FB_EWOULDBLOCK) {
        ST_ADD(send_again, 1);
        return -LX_EAGAIN;
    }
    if (e != 0)
        return nerr(e);
    if (nfd != 0)
        ST_ADD(rights_out, nfd);
    if (ngpu != 0)
        ST_ADD(dmabuf_rights_out, ngpu);
    ST_ADD(bytes_to_server, (lkl_u64)td_rv0(td));
    return (int)td_rv0(td);
}

static int
op_recv(struct br_conn *c, struct lkl_bridge_request *r)
{
    void *td = cur_td();
    lkl_u8 uiob[160] __attribute__((aligned(8)));
    struct fb_iovec iov = { r->buffer, r->length };
    void *control = NULL;
    int fds[LKL_BRIDGE_MAX_RIGHTS], flags = FB_MSG_DONTWAIT, e;
    lkl_u32 nfd = 0, i, done = 0;
    long resid, got;
    int reject = 0;

    r->nrights = 0;
    DIAG_ADD(c, calls, 1);
    if (c->aborted)
        return -LX_ECONNRESET;
    zero(uiob, sizeof(uiob));
    *(void **)(uiob + KB->uio_uio_iov) = &iov;
    *(int *)(uiob + KB->uio_uio_iovcnt) = 1;
    *(long long *)(uiob + KB->uio_uio_offset) = 0;
    *(long *)(uiob + KB->uio_uio_resid) = (long)r->length;
    *(int *)(uiob + KB->uio_uio_segflg) = UIOSEG_SYS;
    *(int *)(uiob + KB->uio_uio_rw) = UIO_RD;
    *(void **)(uiob + KB->uio_uio_td) = td;
    e = KI->soreceive(c->so, NULL, uiob, NULL, &control, &flags);
    if (control != NULL)
        nfd = rights_collect(control, fds, LKL_BRIDGE_MAX_RIGHTS);
    resid = e == 0 ? *(long *)(uiob + KB->uio_uio_resid) : (long)r->length;
    got = (long)r->length - resid;
    if (e == 0 && got > 0)
        DIAG_ADD(c, messages, 1);
    if (nfd != 0)
        DIAG_ADD(c, fds, nfd);
    if (nfd > LKL_BRIDGE_MAX_RIGHTS) {
        for (i = 0; i < LKL_BRIDGE_MAX_RIGHTS; i++) {
            (void)KI->kern_close(td, fds[i]);
            lkl_fd_acct_close(LKL_FA_BRIDGE);
        }
        conn_abort(c);
        ST_ADD(rights_rejected, 1);
        DIAG_ADD(c, rejected, 1);
        return -LX_ECONNRESET;
    }
    if (nfd != 0) {
        /* Descriptors from the FreeBSD-side server, in this order: an SHM object the window can map; an empty file (inert); a pipe write end (a relay).  Anything else (a
         * socket, a pipe read end, a DRM node, a file with content) cannot be bridged, so the connection is reset, never partially delivered.  The descriptors are ours: close
         * every one, except those a relay adopted. */
        if (e != 0 || got == 0 || r->rights == NULL)
            reject = 1;
        for (i = 0; i < nfd; i++) {
            struct lkl_win_info info;
            unsigned long rh = 0;
            int keep = 0;

            if (!reject) {
                int ie = lkl_win_import_fd(fds[i], &info);

                if (ie == 0) {
                    r->rights[done].kind = LKL_BRIDGE_RIGHT_SHM;
                    r->rights[done].flags = (info.flags & LKL_WIN_F_RO) ? 1u : 0u;
                    r->rights[done].handle = (unsigned long)info.id;
                    r->rights[done].address = (unsigned long)info.kva;
                    r->rights[done].length = (unsigned long)info.len;
                    DIAG_ADD(c, shm, 1);
                    done++;
                } else if (ie == FB_EINVAL && fd_is_empty(td, fds[i])) {
                    r->rights[done].kind = LKL_BRIDGE_RIGHT_INERT;      /* Linux gets its own /dev/null in place of it */
                    r->rights[done].flags = 0;
                    r->rights[done].handle = 0;
                    r->rights[done].address = 0;
                    r->rights[done].length = 0;
                    done++;
                    ST_ADD(rights_inert, 1);
                    DIAG_ADD(c, inert, 1);
                } else if (ie == FB_EINVAL && relay_adopt(c, fds[i], &rh)) {
                    r->rights[done].kind = LKL_BRIDGE_RIGHT_RELAY;      /* the guest makes a Linux pipe and RELAY_WRITEs what is written into it */
                    r->rights[done].flags = LKL_BRIDGE_RELAY_DIR_TO_SERVER;
                    r->rights[done].handle = rh;
                    r->rights[done].address = 0;
                    r->rights[done].length = 0;
                    done++;
                    keep = 1;
                    DIAG_ADD(c, relay, 1);
                } else {
                    reject = 1;
                }
            }
            if (!keep) {
                (void)KI->kern_close(td, fds[i]);
                lkl_fd_acct_close(LKL_FA_BRIDGE);
            }
        }
        if (reject) {
            for (i = 0; i < done; i++)
                if (r->rights[i].kind == LKL_BRIDGE_RIGHT_SHM)
                    (void)lkl_win_release(r->rights[i].handle);
            r->nrights = 0;
            conn_abort(c);                       /* closes the relays adopted from this message too */
            ST_ADD(rights_rejected, 1);
            DIAG_ADD(c, rejected, 1);
            return -LX_ECONNRESET;
        }
        r->nrights = done;
        ST_ADD(rights_in, done);
    }
    if (e == FB_EWOULDBLOCK) {
        ST_ADD(recv_again, 1);
        return -LX_EAGAIN;
    }
    if (e != 0)
        return nerr(e);
    ST_ADD(bytes_from_server, (lkl_u64)got);
    return (int)got;
}

static int
op_shutdown(struct br_conn *c, struct lkl_bridge_request *r)
{
    return nerr(KI->kern_shutdown(cur_td(), c->fd, (int)r->how));
}

static int
op_close(struct br_conn *c)
{
    conn_release(c);
    return 0;
}

/* ---- relay operations (bridge thread) ------------------------------------------------------------ */

/* RELAY_OPEN: a socketpair for a Linux pipe end.  `fd` (end a) is the one the core reads (TO_GUEST: the server writes the other end) or writes (TO_SERVER); `peer` (end b) rides to
 * the server in the SEND that carries this relay's right.  kern_socketpair returns both ends non-blocking; b is made blocking again (the server holds the stand-in for a Linux pipe
 * and expects its semantics), and both ends get the bridge's buffer size so a clipboard moves in big steps. */
static int
op_relay_open(struct br_conn *c, struct lkl_bridge_request *r)
{
    void *td = cur_td();
    struct br_relay *rl;
    lkl_u32 dir = r->flags, k;
    int rsv[2], e, v = (int)BR_SOCKBUF, blocking = 0;
    void *fp = NULL;

    if (c->aborted)
        return -LX_ECONNRESET;
    if (dir != LKL_BRIDGE_RELAY_DIR_TO_GUEST && dir != LKL_BRIDGE_RELAY_DIR_TO_SERVER)
        return -LX_EINVAL;
    if (KI->kern_socketpair == NULL || KI->kern_writev == NULL || KI->kern_ioctl == NULL || KI->kern_setsockopt == NULL)
        return -LX_ENOSYS;
    rl = relay_alloc(c);
    if (rl == NULL)
        return -LX_EMFILE;
    e = KI->kern_socketpair(td, FB_AF_UNIX, FB_SOCK_STREAM | FB_SOCK_NONBLOCK | FB_SOCK_CLOEXEC, 0, rsv);
    if (e != 0)
        return nerr(e);
    lkl_fd_acct_open(LKL_FA_RELAY);
    lkl_fd_acct_open(LKL_FA_RELAY);
    for (k = 0; k < 2; k++) {
        int one = 1;

        (void)KI->kern_setsockopt(td, rsv[k], FB_SOL_SOCKET, FB_SO_SNDBUF, &v, UIOSEG_SYS, sizeof(v));
        (void)KI->kern_setsockopt(td, rsv[k], FB_SOL_SOCKET, FB_SO_RCVBUF, &v, UIOSEG_SYS, sizeof(v));
        /* A write to a dead peer must queue nothing on the bridge thread (lkl_kimports.h, kern_writev): SO_NOSIGPIPE on both descriptors, right after kern_socketpair. */
        if (e == 0)
            e = KI->kern_setsockopt(td, rsv[k], FB_SOL_SOCKET, FB_SO_NOSIGPIPE, &one, UIOSEG_SYS, sizeof(one));
    }
    if (e == 0)
        e = KI->kern_ioctl(td, rsv[1], FB_FIONBIO, &blocking);
    if (e == 0 && dir == LKL_BRIDGE_RELAY_DIR_TO_GUEST)
        e = KI->fget(td, rsv[0], NULL, &fp);
    if (e != 0) {
        (void)KI->kern_close(td, rsv[0]);
        (void)KI->kern_close(td, rsv[1]);
        lkl_fd_acct_close(LKL_FA_RELAY);
        lkl_fd_acct_close(LKL_FA_RELAY);
        return nerr(e);
    }
    rl->dir = dir;
    rl->fd = rsv[0];
    rl->peer = rsv[1];
    if (fp != NULL) {
        rl->fp = fp;
        rl->so = *(void **)((char *)fp + KB->file_f_data);
        KI->soupcall_set(rl->so, SB_RCV, br_upcall, NULL);       /* data, EOF and reset wake the guest relay thread like a connection's */
        ST_ADD(upcalls_armed, 1);
    }
    rl->state = 1;
    ST_ADD(relays_opened, 1);
    r->result_handle = make_handle((lkl_u32)(rl - B.relays), rl->gen);
    return 0;
}

/* RELAY_READ (TO_GUEST): what the server wrote into its end.  0 = the server closed it (EOF after the data). */
static int
op_relay_read(struct br_relay *rl, struct lkl_bridge_request *r)
{
    void *td = cur_td();
    lkl_u8 uiob[160] __attribute__((aligned(8)));
    struct fb_iovec iov;
    unsigned long len;
    int flags = FB_MSG_DONTWAIT, e;
    long got;

    if (rl->state != 1)
        return -LX_ECONNRESET;
    if (rl->dir != LKL_BRIDGE_RELAY_DIR_TO_GUEST || r->buffer == NULL || r->length == 0)
        return -LX_EINVAL;
    len = r->length > RELAY_CHUNK ? RELAY_CHUNK : r->length;
    iov.base = r->buffer;
    iov.len = len;
    uio_init(uiob, &iov, len, UIO_RD, td);
    e = KI->soreceive(rl->so, NULL, uiob, NULL, NULL, &flags);
    if (e == FB_EWOULDBLOCK)
        return -LX_EAGAIN;
    if (e != 0)
        return nerr(e);
    got = (long)len - *(long *)(uiob + KB->uio_uio_resid);
    ST_ADD(relay_bytes_to_guest, (lkl_u64)got);
    return (int)got;
}

/* RELAY_WRITE (TO_SERVER): bytes into the native pipe or socket end.  EAGAIN: full (nothing wakes the guest for this, it retries); EPIPE: the reader is gone, the relay's end (the guest
 * stops).  kern_writev queues SIGPIPE on this thread when it fails EPIPE on a pipe (a relay socketpair end has SO_NOSIGPIPE): it is dropped right here, before any later sleep. */
static int
op_relay_write(struct br_relay *rl, struct lkl_bridge_request *r)
{
    void *td = cur_td();
    lkl_u8 uiob[160] __attribute__((aligned(8)));
    struct fb_iovec iov;
    unsigned long len;
    int e;
    long put;

    if (KI->kern_writev == NULL)
        return -LX_ENOSYS;
    if (rl->state != 1)
        return -LX_ECONNRESET;
    if (rl->dir != LKL_BRIDGE_RELAY_DIR_TO_SERVER || r->buffer == NULL || r->length == 0)
        return -LX_EINVAL;
    len = r->length > RELAY_CHUNK ? RELAY_CHUNK : r->length;
    iov.base = r->buffer;
    iov.len = len;
    uio_init(uiob, &iov, len, UIO_WR, td);
    e = KI->kern_writev(td, rl->fd, uiob);
    if (e == FB_EWOULDBLOCK)
        return -LX_EAGAIN;
    if (e == FB_EPIPE)
        sigpipe_clear(td);
    if (e != 0)
        return nerr(e);
    put = (long)len - *(long *)(uiob + KB->uio_uio_resid);
    if (put <= 0)
        return -LX_EAGAIN;
    ST_ADD(relay_bytes_to_server, (lkl_u64)put);
    return (int)put;
}

/* RELAY_CLOSE: closes a live relay's descriptors; a dead one (its connection is gone) is just retired.  Never an error: the guest thread closes whatever state it finds. */
static int
op_relay_close(struct br_relay *rl)
{
    if (rl->state == 1)
        relay_shut(rl);
    rl->state = 0;
    return 0;
}

static int
ex_add(struct br_call *c)
{
    struct lkl_ctl_bridge_args *a = c->ctl;
    void *td = cur_td();
    struct br_ep *ep = NULL;
    lkl_u32 i, glen, hlen;
    int e, kfd = -1;

    glen = (lkl_u32)slen(a->guest_path, sizeof(a->guest_path));
    hlen = (lkl_u32)slen(a->host_name, sizeof(a->host_name));
    if (glen == 0 || glen >= LKL_BRIDGE_PATH_MAX || a->guest_path[0] != '/' || hlen == 0 || hlen >= BR_NAME_FB ||
        a->host_name[0] == '/' || a->kind != LKL_BRIDGE_KIND_STREAM || a->max_conn > CONN_MAX || (a->flags & ~(lkl_u32)LKL_BRIDGE_EP_F_NO_MEMFD) != 0)
        return LKL_EINVAL;
    for (i = 0; i < EP_MAX; i++) {
        struct br_ep *p = &B.eps[i];

        if (p->state == 1 && slen(p->guest_path, sizeof(p->guest_path)) == glen) {
            lkl_u32 k = 0;

            while (k < glen && p->guest_path[k] == a->guest_path[k])
                k++;
            if (k == glen)
                return LKL_EEXIST;
        }
        if (ep == NULL && p->state == 0)
            ep = p;
    }
    if (ep == NULL)
        return LKL_ENOSPC;
    e = KI->finstall(td, c->fp, &kfd, 0, NULL);
    if (e != 0)
        return e;
    lkl_fd_acct_open(LKL_FA_BRIDGE);
    lkl_host_hlock_lock(B.qlock);
    ep->gen = (ep->gen + 1u) & 0xffffffu;
    if (ep->gen == 0)
        ep->gen = 1;
    ep->kind = a->kind;
    ep->mode = a->mode != 0 ? a->mode : 0660u;
    ep->gid = a->gid;
    ep->uid = a->uid;
    ep->flags = a->flags;
    ep->max_conn = a->max_conn != 0 ? a->max_conn : 16u;
    ep->conns = 0;
    ep->dirfd = kfd;
    zero(ep->guest_path, sizeof(ep->guest_path));
    zero(ep->host_name, sizeof(ep->host_name));
    copy(ep->guest_path, a->guest_path, glen);
    copy(ep->host_name, a->host_name, hlen);
    ep->state = 1;
    B.version++;
    a->id = (lkl_u32)(ep - B.eps) | (ep->gen << 8);
    lkl_host_hlock_unlock(B.qlock);
    ST_ADD(eps_live, 1);
    lkl_host_irq_raise(B.src_cfg);
    return 0;
}

static int
ex_remove(struct br_call *c)
{
    struct lkl_ctl_bridge_args *a = c->ctl;
    lkl_u32 ei = a->id & 0xffu;
    struct br_ep *ep;

    if (ei >= EP_MAX)
        return LKL_ENOENT;
    ep = &B.eps[ei];
    if (ep->state != 1 || ep->gen != (a->id >> 8))
        return LKL_ENOENT;
    lkl_host_hlock_lock(B.qlock);
    ep->state = 2;                               /* hidden from EP_GET: Linux closes its connections and stops its acceptor */
    B.version++;
    lkl_host_hlock_unlock(B.qlock);
    (void)KI->kern_close(cur_td(), ep->dirfd);
    lkl_fd_acct_close(LKL_FA_BRIDGE);
    ep->dirfd = -1;
    ST_SUB(eps_live, 1);
    if (ep->conns == 0)
        ep->state = 0;
    lkl_host_irq_raise(B.src_cfg);
    return 0;
}

static void
reap_removed(void)
{
    lkl_u32 i;

    for (i = 0; i < EP_MAX; i++)
        if (B.eps[i].state == 2 && B.eps[i].conns == 0)
            B.eps[i].state = 0;
}

/* window.c returns FreeBSD errnos for the few that differ from Linux's (ENOSYS, EAGAIN); the rest it uses are numerically equal. */
static int
win_errno(int e)
{
    return e == 78 ? LX_ENOSYS : e == 35 ? LX_EAGAIN : e;
}

static int
br_exec(struct br_call *c)
{
    struct br_conn *s;
    int res;

    ST_ADD(calls, 1);
    switch (c->op) {
    case BR_CALL_ADD:
        return ex_add(c);
    case BR_CALL_REMOVE:
        return ex_remove(c);
    case LKL_BRIDGE_OP_OPEN:
        res = op_open(c->req);
        break;
    case LKL_BRIDGE_OP_OBJ_CREATE: {
        lkl_u64 id = 0;
        int e = lkl_win_obj_create(&id);

        if (e == 0)
            c->req->result_handle = (unsigned long)id;
        return -win_errno(e);
    }
    case LKL_BRIDGE_OP_OBJ_RESIZE:
        return -win_errno(lkl_win_obj_resize(c->req->handle, c->req->length));
    case LKL_BRIDGE_OP_RELAY_READ:
    case LKL_BRIDGE_OP_RELAY_WRITE:
    case LKL_BRIDGE_OP_RELAY_CLOSE: {
        struct br_relay *rl = relay_lookup(c->req->handle);

        if (rl == NULL)
            return -LX_EBADF;
        switch (c->op) {
        case LKL_BRIDGE_OP_RELAY_READ: res = op_relay_read(rl, c->req); break;
        case LKL_BRIDGE_OP_RELAY_WRITE: res = op_relay_write(rl, c->req); break;
        default: res = op_relay_close(rl); break;
        }
        break;
    }
    default:
        s = conn_lookup(c->req->handle);
        if (s == NULL)
            return -LX_EBADF;
        switch (c->op) {
        case LKL_BRIDGE_OP_SEND: res = op_send(s, c->req); break;
        case LKL_BRIDGE_OP_RECV: res = op_recv(s, c->req); break;
        case LKL_BRIDGE_OP_SHUTDOWN: res = op_shutdown(s, c->req); break;
        case LKL_BRIDGE_OP_CLOSE: res = op_close(s); reap_removed(); break;
        case LKL_BRIDGE_OP_RELAY_OPEN: res = op_relay_open(s, c->req); break;
        default: res = -LX_EINVAL; break;
        }
        break;
    }
    if (res < 0 && res != -LX_EAGAIN)
        ST_ADD(errors, 1);
    return res;
}

/* ---- the lkl-bridge kthread and the request queue --------------------------------------------- */

static void
close_all(void)
{
    lkl_u32 i;

    for (i = 0; i < CONN_MAX; i++)
        if (B.conns[i].live == 1)
            conn_release(&B.conns[i]);
    for (i = 0; i < RELAY_MAX; i++)                  /* the connections took theirs with them; a live record here would be a leak */
        if (B.relays[i].state == 1)
            relay_drop(&B.relays[i]);
    for (i = 0; i < EP_MAX; i++) {
        if (B.eps[i].state == 1 && B.eps[i].dirfd >= 0) {
            (void)KI->kern_close(cur_td(), B.eps[i].dirfd);
            lkl_fd_acct_close(LKL_FA_BRIDGE);
            B.eps[i].dirfd = -1;
            ST_SUB(eps_live, 1);
        }
        B.eps[i].state = 0;
    }
}

static struct br_call *
pop_call(void)
{
    struct br_call *c;

    lkl_host_hlock_lock(B.qlock);
    c = B.qhead;
    if (c != NULL) {
        B.qhead = c->next;
        if (B.qhead == NULL)
            B.qtail = NULL;
    }
    lkl_host_hlock_unlock(B.qlock);
    return c;
}

static void
br_kick(void)
{
    __atomic_add_fetch(&B.kick, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&B.kick);
}

/*
 * The lkl-bridge kthread owns every native descriptor of the bridge.  HALT flags the core DEAD before lkl_bridge_fini runs, and DEAD
 * wakes and unwinds LKL-facing sleepers, so the idle wait is the DEAD-agnostic teardown wait and the DEAD case is handled here: stop
 * serving (the callers' stacks may be gone), close everything, exit.  The native sockets carry readiness upcalls that point into the blob: they
 * must never outlive this thread.
 */
static void
br_main(void *unused)
{
    (void)unused;
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("bridge.worker"));

    for (;;) {
        struct br_call *c;
        lkl_u32 seen = __atomic_load_n(&B.kick, __ATOMIC_SEQ_CST);

        while (!lkl_host_is_dead() && (c = pop_call()) != NULL) {
            lkl_mw_found(&mw, &B.kick);          /* a call found after a timed-out idle wait with the kick word unmoved: the caller's wake never came */
            lkl_u64 ft0 = lkl_ft_tsc();
            int ft_op = c->op;                   /* c is the caller's stack object once done is stored */
            lkl_u32 async = c->async;

            c->result = br_exec(c);
            br_ft_end(ft_op, ft0);
            lkl_u32 left = async && __atomic_exchange_n(&c->parked, BR_ANSWERED, __ATOMIC_ACQ_REL) == BR_PARKED;
            __atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);
            lkl_host_wake(&c->done);             /* c is the caller's stack object (or a record its poll frees) from here on */
            if (left)
                lkl_host_irq_raise(__atomic_load_n(&B.src_call, __ATOMIC_RELAXED));
        }
        if (lkl_host_is_dead())
            break;
        if (__atomic_load_n(&B.stop, __ATOMIC_ACQUIRE)) {
            lkl_host_hlock_lock(B.qlock);
            c = B.qhead;
            lkl_host_hlock_unlock(B.qlock);
            if (c == NULL)
                break;
            continue;
        }
        (void)lkl_mw_wait_ms_teardown(&mw, &B.kick, seen, BR_IDLE_MS);
    }
    close_all();
}

/* Remove c from the queue if it is still there (the caller saw DEAD and cannot wait for the thread). */
static int
unqueue(struct br_call *c)
{
    struct br_call *p, *prev = NULL;
    int found = 0;

    lkl_host_hlock_lock(B.qlock);
    for (p = B.qhead; p != NULL; prev = p, p = p->next) {
        if (p != c)
            continue;
        if (prev != NULL)
            prev->next = p->next;
        else
            B.qhead = p->next;
        if (B.qtail == p)
            B.qtail = prev;
        found = 1;
        break;
    }
    lkl_host_hlock_unlock(B.qlock);
    return found;
}

static void
enqueue(struct br_call *c, lkl_u32 async)
{
    c->next = NULL;
    c->result = 0;
    c->done = 0;
    c->async = async;
    c->parked = 0;
    c->enq_ns = OPS->time();
    lkl_host_hlock_lock(B.qlock);
    if (B.qtail != NULL)
        B.qtail->next = c;
    else
        B.qhead = c;
    B.qtail = c;
    lkl_host_hlock_unlock(B.qlock);
    br_kick();
}

static int
submit(struct br_call *c)
{
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("bridge.call_wait"));

    if (!__atomic_load_n(&B.up, __ATOMIC_ACQUIRE) || __atomic_load_n(&B.stop, __ATOMIC_ACQUIRE))
        return -LX_ENODEV;
    __atomic_add_fetch(&B.inflight, 1, __ATOMIC_SEQ_CST);
    enqueue(c, 0);
    for (;;) {
        int w = lkl_mw_wait_ms(&mw, &c->done, 0, 1000);

        if (w == 0)
            break;
        if (w == 1) {                            /* DEAD: the thread may stop serving */
            if (unqueue(c)) {
                __atomic_sub_fetch(&B.inflight, 1, __ATOMIC_SEQ_CST);
                return -LX_EIO;
            }
            while (!__atomic_load_n(&c->done, __ATOMIC_ACQUIRE))
                (void)lkl_host_wait_ms_teardown(&c->done, 0, 100);
            break;
        }
    }
    __atomic_sub_fetch(&B.inflight, 1, __ATOMIC_SEQ_CST);
    return c->result;
}

/* The finished record's result and out fields into the caller's request; the record is free again. */
static int
pend_finish(struct br_pend *p, struct lkl_bridge_request *r)
{
    int res = p->c.result;

    r->result_handle = p->req.result_handle;
    if (p->c.op == LKL_BRIDGE_OP_RECV && r->rights != NULL) {
        r->nrights = p->req.nrights;
        copy(r->rights, p->rights, p->req.nrights * sizeof(p->rights[0]));
    }
    __atomic_store_n(&p->used, 0, __ATOMIC_RELEASE);
    return res;
}

/* A queued operation of a caller that can wait in Linux. */
static int
submit_async(int operation, struct lkl_bridge_request *r)
{
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("bridge.call_wait"));
    struct br_pend *p = NULL;
    lkl_u32 i;
    int w;

    if (!__atomic_load_n(&B.up, __ATOMIC_ACQUIRE) || __atomic_load_n(&B.stop, __ATOMIC_ACQUIRE))
        return -LX_ENODEV;
    lkl_host_hlock_lock(B.qlock);
    for (i = 0; i < BR_PEND_MAX; i++)
        if (!__atomic_load_n(&B.pend[i].used, __ATOMIC_ACQUIRE)) {
            p = &B.pend[i];
            p->used = 1;
            p->gen++;
            break;
        }
    lkl_host_hlock_unlock(B.qlock);
    if (p == NULL) {
        struct br_call c = { .op = operation, .req = r };

        return submit(&c);
    }
    copy(&p->req, r, sizeof(p->req));
    if (operation == LKL_BRIDGE_OP_SEND && r->rights != NULL && r->nrights <= LKL_BRIDGE_MAX_RIGHTS)
        copy(p->rights, r->rights, r->nrights * sizeof(p->rights[0]));
    if (r->rights != NULL)
        p->req.rights = p->rights;
    p->c.op = operation;
    p->c.req = &p->req;
    p->c.ctl = NULL;
    p->c.fp = NULL;
    enqueue(&p->c, 1);
    w = lkl_mw_wait_ms(&mw, &p->c.done, 0, BR_FAST_MS);
    if (!__atomic_load_n(&p->c.done, __ATOMIC_ACQUIRE)) {
        lkl_u32 waiting = 0;

        if (w != 1 && __atomic_compare_exchange_n(&p->c.parked, &waiting, BR_PARKED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            r->pending = (unsigned long)p->gen << 16 | (i + 1u);
            return LKL_BRIDGE_PENDING;
        }
        while (w != 1 && !__atomic_load_n(&p->c.done, __ATOMIC_ACQUIRE))    /* answered just now: `done` follows */
            w = lkl_mw_wait_ms(&mw, &p->c.done, 0, 1);
        if (w == 1)                              /* DEAD: the guest is being torn down; the record goes with the bridge */
            return -LX_EIO;
    }
    return pend_finish(p, r);
}

static int
call_poll(struct lkl_bridge_request *r)
{
    lkl_u32 idx = (lkl_u32)(r->pending & 0xffffu) - 1u;
    struct br_pend *p;

    if (idx >= BR_PEND_MAX)
        return -LX_EINVAL;
    p = &B.pend[idx];
    if (!__atomic_load_n(&p->used, __ATOMIC_ACQUIRE) || p->gen != (lkl_u32)(r->pending >> 16))
        return -LX_EINVAL;
    if (!__atomic_load_n(&p->c.done, __ATOMIC_ACQUIRE))
        return LKL_BRIDGE_PENDING;
    return pend_finish(p, r);
}

/* ---- Linux-facing entry --------------------------------------------------------------------------- */

static void
ep_fill(struct br_ep *ep, struct lkl_bridge_request *r)
{
    r->result_handle = (unsigned long)((ep - B.eps) | (ep->gen << 8));
    r->kind = ep->kind;
    r->mode = ep->mode;
    r->gid = ep->gid;
    r->uid = ep->uid;
    r->flags = ep->flags;
    r->max_conn = ep->max_conn;
    copy(r->path, ep->guest_path, LKL_BRIDGE_PATH_MAX);
}

static int
br_call_op(int operation, struct lkl_bridge_request *r)
{
    struct br_call c;

    if (r == NULL)
        return -LX_EINVAL;
    switch (operation) {
    case LKL_BRIDGE_OP_REGISTER_IRQ:
        if (r->flags > LKL_BRIDGE_IRQ_CALL)
            return -LX_EINVAL;
        __atomic_store_n(&reg_irq[r->flags], r->irq, __ATOMIC_RELEASE);
        return 0;
    case LKL_BRIDGE_OP_EP_VERSION:
        if (!__atomic_load_n(&B.up, __ATOMIC_ACQUIRE))
            return 0;
        return (int)__atomic_load_n(&B.version, __ATOMIC_ACQUIRE) + 1;
    case LKL_BRIDGE_OP_EP_GET: {
        struct br_ep *ep;
        int res = -LX_ENOENT;

        if (!__atomic_load_n(&B.up, __ATOMIC_ACQUIRE) || r->handle >= EP_MAX)
            return -LX_ENOENT;
        ep = &B.eps[r->handle];
        lkl_host_hlock_lock(B.qlock);
        if (ep->state == 1) {
            ep_fill(ep, r);
            res = 0;
        }
        lkl_host_hlock_unlock(B.qlock);
        return res;
    }
    case LKL_BRIDGE_OP_WIN_RELEASE:
        return -lkl_win_release(r->handle) == 0 ? 0 : -LX_ENOENT;
    case LKL_BRIDGE_OP_WIN_REVOKE:
        return -lkl_win_revoke(r->handle) == 0 ? 0 : -LX_ENOENT;
    case LKL_BRIDGE_OP_CALL_POLL:
        return call_poll(r);
    case LKL_BRIDGE_OP_OBJ_MAP: {
        struct lkl_win_info info;
        int e = lkl_win_obj_map(r->handle, r->offset, r->length, &info);

        if (e != 0)
            return -win_errno(e);
        r->result_handle = (unsigned long)info.id;
        r->address = (unsigned long)info.kva;
        return 0;
    }
    case LKL_BRIDGE_OP_OBJ_RELEASE:
        return lkl_win_obj_release(r->handle) == 0 ? 0 : -LX_ENOENT;
    case LKL_BRIDGE_OP_WIN_KADDR: {                  /* the guest copies a syscall buffer that lives in a window mapping (virtio-gpu blob): the kernel address of that page */
        lkl_u64 kva = 0;
        int e;

        if ((r->flags & ~3u) != 0 || (r->flags & 3u) == 0)
            return -LX_EINVAL;                       /* read and/or write only: never execute */
        e = lkl_win_kva((lkl_u64)r->offset, r->flags, &kva);
        if (e != 0)
            return e;                                /* already a Linux-style negative errno */
        r->address = (unsigned long)kva;
        return 0;
    }
    case LKL_BRIDGE_OP_POOL_STAT:                    /* the guest's regular-file pool counters (batched by the caller): atomic adds, no bridge-thread round trip */
        if (!__atomic_load_n(&B.up, __ATOMIC_ACQUIRE))
            return -LX_ENODEV;
        switch (r->flags) {
        case LKL_BRIDGE_POOL_STAT_OPENED: ST_ADD(pool_opened, (lkl_u64)r->length); break;
        case LKL_BRIDGE_POOL_STAT_RELEASED: ST_ADD(pool_released, (lkl_u64)r->length); break;
        case LKL_BRIDGE_POOL_STAT_REFUSED:
            ST_ADD(pool_refused, (lkl_u64)r->length);
            ST_ADD(rights_rejected, (lkl_u64)r->length);
            break;
        case LKL_BRIDGE_POOL_STAT_BYTES: ST_ADD(pool_bytes_copied, (lkl_u64)r->length); break;
        case LKL_BRIDGE_POOL_STAT_SYNCS: ST_ADD(pool_syncs, (lkl_u64)r->length); break;
        case LKL_BRIDGE_POOL_STAT_SKIPPED: ST_ADD(pool_syncs_skipped, (lkl_u64)r->length); break;
        default: return -LX_EINVAL;
        }
        return 0;
    case LKL_BRIDGE_OP_OPEN:
    case LKL_BRIDGE_OP_SEND:
    case LKL_BRIDGE_OP_RECV:
    case LKL_BRIDGE_OP_SHUTDOWN:
    case LKL_BRIDGE_OP_CLOSE:
    case LKL_BRIDGE_OP_RELAY_OPEN:
    case LKL_BRIDGE_OP_RELAY_READ:
    case LKL_BRIDGE_OP_RELAY_WRITE:
    case LKL_BRIDGE_OP_RELAY_CLOSE:
    case LKL_BRIDGE_OP_OBJ_CREATE:              /* FreeBSD allocations (no no-wait form): on the bridge thread */
    case LKL_BRIDGE_OP_OBJ_RESIZE:
        if (r->async)
            return submit_async(operation, r);
        c.op = operation;
        c.req = r;
        c.ctl = NULL;
        c.fp = NULL;
        return submit(&c);
    default:
        return -LX_EINVAL;
    }
}

/* Function timers: one bridge call as the guest's kernel sees it (queue wait + execution on the lkl-bridge thread for the socket operations; the window / object operations run inline). */
int
lkl_bridge_call(int operation, struct lkl_bridge_request *r)
{
    lkl_u64 ft0 = lkl_ft_tsc();
    int res = br_call_op(operation, r);

    LKL_FT_END("bridge.call", ft0);
    return res;
}

static const struct lkl_bridge_ops core_ops = { .call = lkl_bridge_call };

int
lkl_bridge_register(void)
{
    int e = lkl_win_init();

    if (e != 0)
        return e;
    return lkl_bridge_register_ops(&core_ops) == 0 ? 0 : LKL_ENOSYS;
}

/* ---- control ----------------------------------------------------------------------------------- */

static int
ensure_up(void)
{
    for (;;) {
        lkl_u32 s = __atomic_load_n(&init_state, __ATOMIC_ACQUIRE);

        if (s == 2)
            return 0;
        if (s == 1) {
            (void)lkl_host_wait_ms(&init_state, 1, 100);
            continue;
        }
        if (!__atomic_compare_exchange_n(&init_state, &s, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            continue;
        break;
    }
    if (KB->sizeof_msghdr != 48 || KB->sizeof_iovec != 16 || KB->sizeof_uio > 160 || !KI->kern_socket || !KI->kern_connectat ||
        !KI->kern_sendit || !KI->kern_shutdown || !KI->kern_close || !KI->kern_setsockopt || !KI->fget || !KI->fdrop ||
        !KI->finstall || !KI->soreceive || !KI->soupcall_set || !KI->soupcall_clear || !KI->m_freem ||
        KB->mbuf_m_next == LKL_KABI_ABSENT || KB->mbuf_m_data == LKL_KABI_ABSENT || KB->mbuf_m_len == LKL_KABI_ABSENT) {
        __atomic_store_n(&init_state, 0, __ATOMIC_SEQ_CST);
        lkl_host_wake(&init_state);
        return LKL_ENOSYS;
    }
    zero(&B, sizeof(B));
    B.version = 0;
    B.qlock = lkl_host_hlock_alloc();
    B.src_data = lkl_host_irq_src_alloc(br_irq_data, NULL, NULL);
    B.src_cfg = lkl_host_irq_src_alloc(br_irq_cfg, NULL, NULL);
    B.src_call = lkl_host_irq_src_alloc(br_irq_call, NULL, NULL);
    if (B.qlock == NULL || B.src_data < 0 || B.src_cfg < 0 || B.src_call < 0)
        goto nomem;
    B.tid = OPS->thread_create(br_main, NULL);
    if (B.tid == 0)
        goto nomem;
    __atomic_store_n(&B.up, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&init_state, 2, __ATOMIC_SEQ_CST);
    lkl_host_wake(&init_state);
    return 0;
nomem:
    if (B.src_data >= 0)
        lkl_host_irq_src_free(B.src_data);
    if (B.src_cfg >= 0)
        lkl_host_irq_src_free(B.src_cfg);
    if (B.src_call >= 0)
        lkl_host_irq_src_free(B.src_call);
    if (B.qlock)
        lkl_host_hlock_free(B.qlock);
    zero(&B, sizeof(B));
    __atomic_store_n(&init_state, 0, __ATOMIC_SEQ_CST);
    lkl_host_wake(&init_state);
    return LKL_ENOMEM;
}

void
lkl_bridge_stats_get(struct lkl_bridge_stats *out)
{
    struct lkl_win_stats ws;

    lkl_win_stats_get(&ws);
    if (__atomic_load_n(&init_state, __ATOMIC_ACQUIRE) != 2) {
        zero(out, sizeof(*out));
    } else {   /* counters are bumped by the bridge thread, readers (ctl, Linux EP calls) take no lock: load each atomically */
        const lkl_u64 *src = (const lkl_u64 *)&B.st;
        lkl_u64 *dst = (lkl_u64 *)out;
        lkl_u32 i, n64 = (lkl_u32)(offsetof(struct lkl_bridge_stats, conns_live) / sizeof(lkl_u64));

        for (i = 0; i < n64; i++)
            dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
        out->conns_live = __atomic_load_n(&B.st.conns_live, __ATOMIC_RELAXED);
        out->eps_live = __atomic_load_n(&B.st.eps_live, __ATOMIC_RELAXED);
        out->upcalls_armed = __atomic_load_n(&B.st.upcalls_armed, __ATOMIC_RELAXED);
        out->version = __atomic_load_n(&B.version, __ATOMIC_ACQUIRE);
        out->dmabuf_rights_out = __atomic_load_n(&B.st.dmabuf_rights_out, __ATOMIC_RELAXED);
        out->pool_opened = __atomic_load_n(&B.st.pool_opened, __ATOMIC_RELAXED);
        out->pool_released = __atomic_load_n(&B.st.pool_released, __ATOMIC_RELAXED);
        out->pool_refused = __atomic_load_n(&B.st.pool_refused, __ATOMIC_RELAXED);
        out->pool_bytes_copied = __atomic_load_n(&B.st.pool_bytes_copied, __ATOMIC_RELAXED);
        out->pool_syncs = __atomic_load_n(&B.st.pool_syncs, __ATOMIC_RELAXED);
        out->pool_syncs_skipped = __atomic_load_n(&B.st.pool_syncs_skipped, __ATOMIC_RELAXED);
    }
    out->window_bytes = ws.bytes_live;
    out->window_slots = ws.slots_live;
    out->window_objs = ws.objs_live;
}

#ifndef LKL_HIDDEN
#define LKL_HIDDEN __attribute__((visibility("hidden")))
#endif
extern int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) LKL_HIDDEN;

/*
 * BR1: one self-contained line (body only, <= 199 characters, no Linux call, not behind LKL_MM_DIAG):
 *   bridge conns=<live>/<max> relays=<live>/<max> eps=<live> rights=in/out/rej/inert calls=<n> err=<n>
 *          again=<send>/<recv> bytes=<to server>/<from server> q=<queued> oldest_call_ms=<age of the head of the queue>
 * oldest_call_ms growing while q stays above 0 is a stalled lkl-bridge thread.
 */
int
lkl_bridge_line(char *buf, unsigned long n)
{
    struct lkl_bridge_stats bs;
    lkl_u32 q = 0;
    lkl_u64 oldest_ms = 0, now;
    int r;

    if (n == 0 || __atomic_load_n(&init_state, __ATOMIC_ACQUIRE) != 2)
        return 0;
    lkl_bridge_stats_get(&bs);
    now = OPS->time();
    lkl_host_hlock_lock(B.qlock);
    {
        struct br_call *c;

        for (c = B.qhead; c != NULL && q < 100000; c = c->next)
            q++;
        if (B.qhead != NULL && B.qhead->enq_ns != 0 && now > B.qhead->enq_ns)
            oldest_ms = (now - B.qhead->enq_ns) / 1000000ull;
    }
    lkl_host_hlock_unlock(B.qlock);
    r = host_snprintf(buf, n,
        "bridge conns=%u/%u relays=%llu/%u eps=%u rights=%llu/%llu/%llu/%llu calls=%llu err=%llu again=%llu/%llu bytes=%llu/%llu q=%u oldest_call_ms=%llu",
        bs.conns_live, CONN_MAX, (unsigned long long)(bs.relays_opened - bs.relays_closed), RELAY_MAX, bs.eps_live,
        (unsigned long long)bs.rights_in, (unsigned long long)bs.rights_out, (unsigned long long)bs.rights_rejected, (unsigned long long)bs.rights_inert,
        (unsigned long long)bs.calls, (unsigned long long)bs.errors, (unsigned long long)bs.send_again, (unsigned long long)bs.recv_again,
        (unsigned long long)bs.bytes_to_server, (unsigned long long)bs.bytes_from_server, q, (unsigned long long)oldest_ms);
    return r < 0 ? 0 : (int)((unsigned long)r < n ? (unsigned long)r : n - 1);
}

#if LKL_MM_DIAG
void lkl_bridge_recv_diag_snapshot(struct lkl_bridge_recv_diag *out)
{
    const lkl_u64 *src = (const lkl_u64 *)&B.diag;
    lkl_u64 *dst = (lkl_u64 *)out;
    unsigned i;

    for (i = 0; i < sizeof(*out) / sizeof(lkl_u64); i++)
        dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
}

void lkl_bridge_conn_diag_snapshot(unsigned index, struct lkl_bridge_conn_diag *out)
{
    const struct br_conn *c;
    const lkl_u64 *src;
    lkl_u64 *dst;
    unsigned i;

    if (index >= CONN_MAX) {
        zero(out, sizeof(*out));
        return;
    }
    c = &B.conns[index];
    out->live = __atomic_load_n(&c->live, __ATOMIC_RELAXED);
    out->gen = __atomic_load_n(&c->gen, __ATOMIC_RELAXED);
    out->ep = __atomic_load_n(&c->ep, __ATOMIC_RELAXED);
    src = (const lkl_u64 *)&c->diag;
    dst = (lkl_u64 *)&out->recv;
    for (i = 0; i < sizeof(out->recv) / sizeof(lkl_u64); i++)
        dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
}
#endif

int
lkl_bridge_ctl(void *td, struct lkl_ctl_bridge_args *a)
{
    struct br_call c;
    int e;

    switch (a->action) {
    case LKL_BRIDGE_A_STATS:
        e = 0;
        break;
    case LKL_BRIDGE_A_ADD:
        if (a->dirfd < 0 || a->dirfd > 0x7fff)
            return LKL_EBADF;
        e = ensure_up();
        if (e != 0)
            return e;
        c.fp = NULL;
        e = KI->fget(td, a->dirfd, NULL, &c.fp);
        if (e != 0)
            return e;
        c.op = BR_CALL_ADD;
        c.req = NULL;
        c.ctl = a;
        e = submit(&c);
        KI->fdrop(c.fp, td);                         /* the kproc table holds its own reference after finstall */
        if (e < 0)
            e = LKL_EIO;
        break;
    case LKL_BRIDGE_A_REMOVE:
        if (__atomic_load_n(&init_state, __ATOMIC_ACQUIRE) != 2)
            return LKL_ENOENT;
        c.op = BR_CALL_REMOVE;
        c.req = NULL;
        c.ctl = a;
        c.fp = NULL;
        e = submit(&c);
        if (e < 0)
            e = LKL_EIO;
        break;
    default:
        return LKL_EINVAL;
    }
    lkl_bridge_stats_get(&a->stats);
    return e;
}

/* ---- teardown ------------------------------------------------------------------------------------- */

int
lkl_bridge_fini(void)
{
    int e = 0;

    (void)lkl_bridge_register_ops(NULL);
    if (__atomic_load_n(&init_state, __ATOMIC_ACQUIRE) == 2) {
        if (__atomic_load_n(&B.inflight, __ATOMIC_SEQ_CST) != 0)
            return LKL_EBUSY;
        __atomic_store_n(&B.stop, 1, __ATOMIC_RELEASE);          /* new requests are refused from here */
        br_kick();
        if (B.tid != 0) {
            if (lkl_host_thread_join_bounded(B.tid, 100) != 0)
                return LKL_EBUSY;                        /* B still owns the native descriptors */
            B.tid = 0;
        }
        if (B.st.conns_live != 0 || B.st.upcalls_armed != 0)
            return LKL_EBUSY;
        __atomic_store_n(&B.up, 0, __ATOMIC_SEQ_CST);
        lkl_host_irq_src_free(B.src_data);
        lkl_host_irq_src_free(B.src_cfg);
        lkl_host_irq_src_free(B.src_call);
        lkl_host_hlock_free(B.qlock);
        zero(&B, sizeof(B));
        __atomic_store_n(&reg_irq[0], 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&reg_irq[1], 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&reg_irq[2], 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&init_state, 0, __ATOMIC_SEQ_CST);
    }
    lkl_win_drain();                    /* Linux is gone: its files over shared-memory slots can never release them */
    e = lkl_win_fini();
    return e;
}
