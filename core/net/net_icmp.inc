/*
 * net_icmp.inc - the ICMP echo proxy (LKL_TARGET_NET_ICMP), included by net_sock.c: it uses the table, the lkl-net thread and the helpers of that file.  Design in lkl_net.h, state in net_icmp.h.
 *
 *   guest NIC TX (any thread) --lkl_net_icmp_echo--> pending ring --lkl-net thread: icmp_pump--> outstanding table + sendit on ONE raw ICMP socket
 *   host reply --raw socket readiness upcall (raises the proxy's own irq source; its handler kicks the lkl-net thread)--> icmp_pump: soreceive, match (src, id, seq) --sink--> guest RX queue
 *
 * Every kern_* call runs on the lkl-net thread (the descriptor lives in its process).  The producer side only copies the message into a slot and kicks.  Nothing here prints; the counters are
 * emitted by lkl_net_icmp_line() from the core's periodic stats line.
 */
#define FB_SOCK_RAW 3
#define FB_IPPROTO_ICMP 1

static struct lkl_net_icmp_stats ic_st;                 /* counters (atomic adds), reset by lkl_net_init */
static lkl_net_icmp_sink_fn ic_sink_fn;                 /* outside N: registered by the NIC, which may exist before lkl_net_init */
static void *ic_sink_ctx;
static lkl_u32 ic_sink_busy;
static lkl_u64 ic_lifetime_ns = ICMP_LIFETIME_NS;       /* constants; the host test shortens them */
static lkl_u64 ic_retry_ns = ICMP_RETRY_NS;
static lkl_u32 ic_prod_busy;                            /* lkl_net_icmp_echo callers inside the block: icmp_free waits for them */

#define IC_ADD(f) __atomic_add_fetch(&ic_st.f, 1, __ATOMIC_RELAXED)

void
lkl_net_icmp_sink(lkl_net_icmp_sink_fn fn, void *ctx)
{
    if (fn != NULL) {
        __atomic_store_n(&ic_sink_ctx, ctx, __ATOMIC_RELEASE);
        __atomic_store_n(&ic_sink_fn, fn, __ATOMIC_RELEASE);
        return;
    }
    if (__atomic_load_n(&ic_sink_ctx, __ATOMIC_ACQUIRE) != ctx && ctx != NULL)
        return;                                          /* another device's sink: not ours to withdraw */
    __atomic_store_n(&ic_sink_fn, (lkl_net_icmp_sink_fn)NULL, __ATOMIC_SEQ_CST);
    for (;;) {                                           /* the lkl-net thread may be inside the old sink */
        lkl_u32 busy = __atomic_load_n(&ic_sink_busy, __ATOMIC_SEQ_CST);

        if (busy == 0)
            break;
        (void)lkl_host_wait_ms_teardown(&ic_sink_busy, busy, 10);
    }
    __atomic_store_n(&ic_sink_ctx, (void *)NULL, __ATOMIC_RELEASE);
}

static int
icmp_deliver(const lkl_u8 src[4], lkl_u8 ttl, const lkl_u8 *icmp, lkl_u32 len)
{
    lkl_net_icmp_sink_fn fn;
    int ok = 0;

    __atomic_add_fetch(&ic_sink_busy, 1, __ATOMIC_SEQ_CST);
    fn = __atomic_load_n(&ic_sink_fn, __ATOMIC_SEQ_CST);
    if (fn != NULL)
        ok = fn(__atomic_load_n(&ic_sink_ctx, __ATOMIC_ACQUIRE), src, ttl, icmp, len);
    __atomic_sub_fetch(&ic_sink_busy, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&ic_sink_busy);
    return ok;
}

void
lkl_net_icmp_refused(int reason)
{
    switch (reason) {
    case LKL_NET_ICMP_REFUSE_DST:  IC_ADD(drop_dst); break;
    case LKL_NET_ICMP_REFUSE_FRAG: IC_ADD(drop_frag); break;
    case LKL_NET_ICMP_REFUSE_TTL:  IC_ADD(drop_ttl); break;
    default:                       IC_ADD(drop_size); break;
    }
}

int
lkl_net_icmp_echo(const lkl_u8 dst[4], const lkl_u8 *icmp, lkl_u32 len)
{
    struct net_icmp *ic;
    struct icmp_pend *p;
    int rc = 0;

    __atomic_add_fetch(&ic_prod_busy, 1, __ATOMIC_SEQ_CST);      /* from here lkl_net_fini's icmp_free waits: ic stays valid until the decrement */
    ic = __atomic_load_n(&N.icmp, __ATOMIC_SEQ_CST);
    if (ic == NULL || !__atomic_load_n(&N.up, __ATOMIC_SEQ_CST) || __atomic_load_n(&N.stop, __ATOMIC_ACQUIRE)) {
        IC_ADD(drop_down);
        rc = -LX_ENETDOWN;
    } else if (len < 8 || len > LKL_NET_ICMP_MAX) {
        IC_ADD(drop_size);
        rc = -LX_EINVAL;
    } else if (__atomic_load_n(&ic->state, __ATOMIC_ACQUIRE) == ICMP_SOCK_FAILED && OPS->time() < __atomic_load_n(&ic->retry_at, __ATOMIC_RELAXED)) {
        IC_ADD(drop_nosock);                             /* the host refused the raw socket and the pause is not over: fail fast, no queueing */
        rc = -LX_ENETUNREACH;
    } else {
        lkl_host_hlock_lock(ic->lock);
        if (ic->head - ic->tail >= ICMP_RING) {
            lkl_host_hlock_unlock(ic->lock);
            IC_ADD(drop_ring);
            rc = -LX_ENOBUFS;
        } else {
            p = &ic->ring[ic->head % ICMP_RING];
            copy(p->dst, dst, 4);
            p->len = len;
            copy(p->icmp, icmp, len);
            ic->head++;
            lkl_host_hlock_unlock(ic->lock);
            IC_ADD(req);
            net_kick_timer();           /* the ICMP proxy runs only on worker 0 */
        }
    }
    __atomic_sub_fetch(&ic_prod_busy, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&ic_prod_busy);
    return rc;
}

/* readiness upcall of the raw socket: sockbuf lock held, never sleeps; only raises the proxy's irq source (no guest interrupt, unlike net_upcall) */
static int
icmp_upcall(void *so, void *arg, int waitflag)
{
    (void)so;
    (void)arg;
    (void)waitflag;
    lkl_host_irq_raise(__atomic_load_n(&N.icmp_src, __ATOMIC_RELAXED));
    return 0;
}

static void
icmp_irq_fn(void *unused)                               /* lkl-irq kthread */
{
    (void)unused;
    IC_ADD(wake);
    net_kick_timer();
}

static void
icmp_set_state(struct net_icmp *ic, lkl_u32 v)
{
    __atomic_store_n(&ic->state, v, __ATOMIC_RELEASE);
    __atomic_store_n(&ic_st.sock_state, v, __ATOMIC_RELAXED);          /* the stats readers never touch ic: it may be freed under them */
}

/* lkl-net thread.  0 or a FreeBSD errno; a failure is latched (state FAILED) until retry_at. */
static int
icmp_open(struct net_icmp *ic, lkl_u64 now)
{
    void *td = cur_td(), *fp = NULL;
    int e, fd;

    e = KI->kern_socket(td, FB_AF_INET, FB_SOCK_RAW | FB_SOCK_NONBLOCK, FB_IPPROTO_ICMP);
    if (e == 0) {
        fd = (int)td_rv0(td);
        lkl_fd_acct_open(LKL_FA_SOCK);
        e = KI->fget(td, fd, NULL, &fp);
        if (e != 0) {
            (void)KI->kern_close(td, fd);
            lkl_fd_acct_close(LKL_FA_SOCK);
        }
    }
    if (e != 0) {
        IC_ADD(sock_fail);
        __atomic_store_n(&ic_st.sock_errno, (lkl_u32)e, __ATOMIC_RELAXED);
        __atomic_store_n(&ic->retry_at, now + __atomic_load_n(&ic_retry_ns, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
        icmp_set_state(ic, ICMP_SOCK_FAILED);
        return e;
    }
    ic->fd = fd;
    ic->fp = fp;
    ic->so = *(void **)((char *)fp + KB->file_f_data);
    KI->soupcall_set(ic->so, SB_RCV, icmp_upcall, NULL);
    ST_ADD(upcalls_armed, 1);
    IC_ADD(sock_open);
    icmp_set_state(ic, ICMP_SOCK_OPEN);
    return 0;
}

static void
icmp_close(struct net_icmp *ic)
{
    void *td = cur_td();

    if (__atomic_load_n(&ic->state, __ATOMIC_ACQUIRE) != ICMP_SOCK_OPEN)
        return;
    KI->soupcall_clear(ic->so, SB_RCV);
    ST_SUB(upcalls_armed, 1);
    (void)KI->kern_close(td, ic->fd);
    lkl_fd_acct_close(LKL_FA_SOCK);
    KI->fdrop(ic->fp, td);
    ic->fd = -1;
    ic->fp = ic->so = NULL;
    icmp_set_state(ic, ICMP_SOCK_NONE);
}

static struct icmp_ent *
icmp_find(struct net_icmp *ic, const lkl_u8 *dst, const lkl_u8 *idseq)
{
    lkl_u32 i;

    for (i = 0; i < ICMP_TAB; i++) {
        struct icmp_ent *t = &ic->tab[i];

        if (t->used && memeq(t->dst, dst, 4) && memeq(t->idseq, idseq, 4))
            return t;
    }
    return NULL;
}

static void
icmp_expire(struct net_icmp *ic, lkl_u64 now)
{
    lkl_u32 i;

    for (i = 0; i < ICMP_TAB; i++)
        if (ic->tab[i].used && ic->tab[i].deadline <= now) {
            ic->tab[i].used = 0;
            IC_ADD(expired);
        }
}

/* One pending request: remember it, send it.  lkl-net thread. */
static void
icmp_send_one(struct net_icmp *ic, struct icmp_pend *p, lkl_u64 now)
{
    struct icmp_ent *t;
    lkl_u8 sa[16] __attribute__((aligned(8)));
    struct fb_iovec iov = { p->icmp, p->len };
    struct fb_msghdr mh;
    int e, fresh = 0;

    if (__atomic_load_n(&ic->state, __ATOMIC_ACQUIRE) != ICMP_SOCK_OPEN) {
        if (__atomic_load_n(&ic->state, __ATOMIC_ACQUIRE) == ICMP_SOCK_FAILED && now < ic->retry_at) {
            IC_ADD(drop_nosock);
            return;
        }
        if (icmp_open(ic, now) != 0) {
            IC_ADD(drop_nosock);
            return;
        }
    }
    t = icmp_find(ic, p->dst, p->icmp + 4);
    if (t == NULL) {
        lkl_u32 i;

        for (i = 0; i < ICMP_TAB && ic->tab[i].used; i++)
            ;
        if (i == ICMP_TAB) {
            IC_ADD(drop_table);
            return;
        }
        t = &ic->tab[i];
        t->used = 1;
        copy(t->dst, p->dst, 4);
        copy(t->idseq, p->icmp + 4, 4);
        fresh = 1;
    }
    t->deadline = now + __atomic_load_n(&ic_lifetime_ns, __ATOMIC_RELAXED);
    zero(sa, sizeof(sa));
    sa[0] = 16;
    sa[1] = FB_AF_INET;
    copy(sa + 4, p->dst, 4);
    zero(&mh, sizeof(mh));
    mh.name = sa;
    mh.namelen = sizeof(sa);
    mh.iov = &iov;
    mh.iovlen = 1;
    e = KI->kern_sendit(cur_td(), ic->fd, &mh, FB_MSG_DONTWAIT | FB_MSG_NOSIGNAL, NULL, UIOSEG_SYS);
    if (e != 0) {
        if (fresh)
            t->used = 0;
        IC_ADD(drop_send);
        __atomic_store_n(&ic_st.send_errno, (lkl_u32)e, __ATOMIC_RELAXED);
        return;
    }
    IC_ADD(sent);
}

/* One received IP packet of the raw socket (header included): a type-0 echo reply that matches an outstanding echo goes to the guest. */
static void
icmp_take(struct net_icmp *ic, const lkl_u8 *b, lkl_u32 got)
{
    lkl_u32 ihl;
    struct icmp_ent *t;

    if (got < 20 || (b[0] >> 4) != 4)
        return;
    ihl = (b[0] & 15) * 4u;
    if (ihl < 20 || got < ihl + 8 || b[9] != FB_IPPROTO_ICMP || b[ihl] != 0 || b[ihl + 1] != 0)
        return;                                          /* not an echo reply: the host's other ICMP traffic is not ours to count */
    t = icmp_find(ic, b + 12, b + ihl + 4);
    if (t == NULL) {
        IC_ADD(unmatched);
        return;
    }
    t->used = 0;
    if (icmp_deliver(b + 12, b[8], b + ihl, got - ihl))
        IC_ADD(rep);
    else
        IC_ADD(rep_drop);
}

static void
icmp_drain(struct net_icmp *ic)
{
    lkl_u32 budget;

    for (budget = 0; budget < ICMP_RX_BUDGET; budget++) {
        void *td = cur_td();
        lkl_u8 uiob[160] __attribute__((aligned(8)));
        struct fb_iovec iov = { ic->rx, ICMP_RX_BUF };
        void *psa = NULL;
        int flags = FB_MSG_DONTWAIT, e;
        long resid;

        zero(uiob, sizeof(uiob));
        *(void **)(uiob + KB->uio_uio_iov) = &iov;
        *(int *)(uiob + KB->uio_uio_iovcnt) = 1;
        *(long long *)(uiob + KB->uio_uio_offset) = 0;
        *(long *)(uiob + KB->uio_uio_resid) = (long)ICMP_RX_BUF;
        *(int *)(uiob + KB->uio_uio_segflg) = UIOSEG_SYS;
        *(int *)(uiob + KB->uio_uio_rw) = UIO_RD;
        *(void **)(uiob + KB->uio_uio_td) = td;
        e = KI->soreceive(ic->so, &psa, uiob, NULL, NULL, &flags);
        if (psa != NULL)
            KI->free_soname(psa);
        if (e != 0)
            return;                                      /* EWOULDBLOCK: drained; anything else: the next upcall retries */
        resid = *(long *)(uiob + KB->uio_uio_resid);
        icmp_take(ic, ic->rx, (lkl_u32)((long)ICMP_RX_BUF - resid));
    }
    net_kick_timer();                                    /* budget used up: more may be queued */
}

/* One pass of the lkl-net thread: pending requests out, replies in, stale entries forgotten. */
static void
icmp_pump(void)
{
    struct net_icmp *ic = N.icmp;
    lkl_u64 now;

    if (ic == NULL)
        return;
    now = OPS->time();
    for (;;) {
        struct icmp_pend *p;

        lkl_host_hlock_lock(ic->lock);
        if (ic->head == ic->tail) {
            lkl_host_hlock_unlock(ic->lock);
            break;
        }
        p = &ic->ring[ic->tail % ICMP_RING];             /* producers never write a slot between tail and head */
        lkl_host_hlock_unlock(ic->lock);
        icmp_send_one(ic, p, now);
        lkl_host_hlock_lock(ic->lock);
        ic->tail++;
        lkl_host_hlock_unlock(ic->lock);
    }
    if (__atomic_load_n(&ic->state, __ATOMIC_ACQUIRE) == ICMP_SOCK_OPEN)
        icmp_drain(ic);
    icmp_expire(ic, now);
}

/* Worker 0's idle wait: ms until the earliest outstanding echo expires (0 = already due), or forever when none is outstanding.  An echo's expiry is the only
 * time-driven work of the proxy; everything else (requests, replies) kicks the worker. */
static lkl_u32
icmp_next_ms(void)
{
    struct net_icmp *ic = N.icmp;
    lkl_u64 now, due = 0;
    lkl_u32 i;

    if (ic == NULL)
        return 0xffffffffu;
    for (i = 0; i < ICMP_TAB; i++)
        if (ic->tab[i].used && (due == 0 || ic->tab[i].deadline < due))
            due = ic->tab[i].deadline;
    if (due == 0)
        return 0xffffffffu;
    now = OPS->time();
    if (due <= now)
        return 0;
    due = (due - now + 999999ull) / 1000000ull;
    return due > 0xfffffffeull ? 0xfffffffeu : (lkl_u32)due;
}

static int
icmp_init(void)
{
    struct net_icmp *ic = OPS->mem_alloc(sizeof(*ic));

    zero(&ic_st, sizeof(ic_st));
    if (ic == NULL)
        return LKL_ENOMEM;
    zero(ic, sizeof(*ic));
    ic->fd = -1;
    ic->lock = lkl_host_hlock_alloc();
    ic->src = lkl_host_irq_src_alloc(icmp_irq_fn, NULL, NULL);
    if (ic->lock == NULL || ic->src < 0) {
        if (ic->lock != NULL)
            lkl_host_hlock_free(ic->lock);
        if (ic->src >= 0)
            lkl_host_irq_src_free(ic->src);
        OPS->mem_free(ic);
        return LKL_ENOMEM;
    }
    N.icmp_src = ic->src;
    __atomic_store_n(&N.icmp, ic, __ATOMIC_RELEASE);
    return 0;
}

/* After the lkl-net thread exited (it closed the socket) or in the abandon path of the host test. */
static void
icmp_free(void)
{
    struct net_icmp *ic = N.icmp;

    if (ic == NULL)
        return;
    __atomic_store_n(&N.icmp, (struct net_icmp *)NULL, __ATOMIC_SEQ_CST);
    for (;;) {                                           /* a producer that loaded ic before the store above is still inside lkl_net_icmp_echo */
        lkl_u32 busy = __atomic_load_n(&ic_prod_busy, __ATOMIC_SEQ_CST);

        if (busy == 0)
            break;
        (void)lkl_host_wait_ms_teardown(&ic_prod_busy, busy, 10);
    }
    lkl_host_irq_src_free(ic->src);
    lkl_host_hlock_free(ic->lock);
    OPS->mem_free(ic);
}

void
lkl_net_icmp_stats(struct lkl_net_icmp_stats *out)
{
#define LD(f) out->f = __atomic_load_n(&ic_st.f, __ATOMIC_RELAXED)
    LD(req); LD(sent); LD(rep); LD(rep_drop); LD(expired); LD(unmatched);
    LD(drop_ring); LD(drop_table); LD(drop_nosock); LD(drop_send); LD(drop_down);
    LD(drop_dst); LD(drop_frag); LD(drop_ttl); LD(drop_size);
    LD(wake); LD(sock_open); LD(sock_fail); LD(sock_errno); LD(send_errno); LD(sock_state);
#undef LD
}

/* Counters only, no lock; three lines (lkl_printf formats into 200 bytes).  Silent until a counter moved. */
void
lkl_net_icmp_line(void)
{
    struct lkl_net_icmp_stats s;
    lkl_u64 any;

    lkl_net_icmp_stats(&s);
    any = s.req | s.sock_fail | s.drop_down | s.drop_dst | s.drop_frag | s.drop_ttl | s.drop_size | s.drop_ring;
    if (any == 0)
        return;
    lkl_printf("ps5: stats: net-icmp req=%llu sent=%llu rep=%llu rep_drop=%llu expired=%llu unmatched=%llu wake=%llu\n",
               (unsigned long long)s.req, (unsigned long long)s.sent, (unsigned long long)s.rep, (unsigned long long)s.rep_drop, (unsigned long long)s.expired,
               (unsigned long long)s.unmatched, (unsigned long long)s.wake);
    lkl_printf("ps5: stats: net-icmp-sock state=%u open=%llu fail=%llu errno=%u send_errno=%u\n", s.sock_state, (unsigned long long)s.sock_open, (unsigned long long)s.sock_fail, s.sock_errno, s.send_errno);
    lkl_printf("ps5: stats: net-icmp-drop ring=%llu table=%llu nosock=%llu send=%llu down=%llu dst=%llu frag=%llu ttl=%llu size=%llu\n",
               (unsigned long long)s.drop_ring, (unsigned long long)s.drop_table, (unsigned long long)s.drop_nosock, (unsigned long long)s.drop_send, (unsigned long long)s.drop_down,
               (unsigned long long)s.drop_dst, (unsigned long long)s.drop_frag, (unsigned long long)s.drop_ttl, (unsigned long long)s.drop_size);
}

#ifdef LKL_HOST_TEST
/* tests/core_net_host.c: an unanswered echo's lifetime and the pause after a refused raw socket, in ns (0 = the production constants). */
void net_test_icmp_times(lkl_u64 lifetime_ns, lkl_u64 retry_ns);
void
net_test_icmp_times(lkl_u64 lifetime_ns, lkl_u64 retry_ns)
{
    __atomic_store_n(&ic_lifetime_ns, lifetime_ns != 0 ? lifetime_ns : ICMP_LIFETIME_NS, __ATOMIC_RELAXED);
    __atomic_store_n(&ic_retry_ns, retry_ns != 0 ? retry_ns : ICMP_RETRY_NS, __ATOMIC_RELAXED);
}
#endif
