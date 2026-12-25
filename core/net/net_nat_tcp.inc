/*
 * net_nat_tcp.inc - TCP, included by net_nat.c.  The guest's connection ends here and a host socket carries on.
 *
 * Guest to host: bytes are acknowledged once the host socket has them, and the window is the room in its send buffer, so the guest never sends what the
 * socket would refuse.  Host to guest: see "Memory" in net_nat.c.  The link to the guest loses nothing, but the guest's own forwarding path can (a full
 * queue, a filter), so unacknowledged bytes are kept and sent again, from the first missing one, after three duplicate acknowledgements or a timeout.
 *
 * A shut window is probed with the first missing data, as other stacks do.  Linux 6.12 drops a segment its receive buffer has no room for and says "window 0"
 * without noting it: it never tells that the window is open again, and takes an empty probe for an old acknowledgement it need not answer.
 */
#define TH_FIN 1u
#define TH_SYN 2u
#define TH_RST 4u
#define TH_PSH 8u
#define TH_ACK 16u

/* The window to advertise: the room in the socket's send buffer, never less than was already promised. */
static lkl_u32
tcp_window(struct nat_flow *f)
{
    lkl_u32 room = f->state == T_CONNECTING || f->t.guest_fin ? 0 : min32(sock_space(f), f->t.scaled ? 0xffffu << NAT_WSCALE : 0xffffu);
    lkl_u32 promised = f->t.rcv_adv - f->t.rcv_nxt;

    return (int)promised > 0 && promised > room ? promised : room;
}

/* One segment: `len` bytes from the send position on, or none.  0: the guest has no buffer for it. */
static int
tcp_emit(struct nat_worker *w, struct nat_flow *f, lkl_u32 seq, lkl_u32 flags, lkl_u32 len)
{
    lkl_u8 h[NAT_VNET_HDR + 14 + 40 + 20 + 8], *th;
    lkl_u32 opt = flags & TH_SYN ? 8 : 0, l4, win, left;
    struct frame_out o;

    if (!frame_begin(w, &o, NAT_VNET_HDR + 14 + (f->v6 ? 40 : 20) + 20 + opt + len))
        return 0;
    l4 = frame_head(w, h, f->v6, f->ra, f->ga, P_TCP, 64, 0, 20 + opt + len, 1);
    th = h + l4;
    put16(th, f->rp);
    put16(th + 2, f->gp);
    put32(th + 4, seq);
    put32(th + 8, flags & TH_ACK ? f->t.rcv_nxt : 0);
    th[12] = (lkl_u8)((20 + opt) / 4 << 4);
    th[13] = (lkl_u8)flags;
    win = flags & TH_ACK ? tcp_window(f) : 0xffff;
    if (flags & TH_SYN) {
        win = min32(win, 0xffff);
        f->t.rcv_adv = f->t.rcv_nxt + win;
        put32(th + 20, 0x02040000u | (f->v6 ? NAT_MSS6 : NAT_MSS4));
        put32(th + 24, f->t.scaled ? 0x01030300u | NAT_WSCALE : 0x01010101u);
    } else {
        if (f->t.scaled)
            win >>= NAT_WSCALE;
        if ((int)(f->t.rcv_nxt + (win << (f->t.scaled ? NAT_WSCALE : 0)) - f->t.rcv_adv) > 0)
            f->t.rcv_adv = f->t.rcv_nxt + (win << (f->t.scaled ? NAT_WSCALE : 0));
    }
    put16(th + 14, win);
    put16(th + 16, sum_pseudo(f->ra, f->ga, f->v6, P_TCP, 20 + opt + len));
    put16(th + 18, 0);
    if (len > f->t.mss) {
        h[1] = f->v6 ? 4 : 1;                    /* VIRTIO_NET_HDR_GSO_TCPV6 / _TCPV4 */
        *(lkl_u16 *)(h + 2) = (lkl_u16)(l4 - NAT_VNET_HDR + 20);
        *(lkl_u16 *)(h + 4) = f->t.mss;
    }
    frame_put(&o, h, l4 + 20 + opt);
    for (left = len; left != 0; ) {
        lkl_u32 n = min32(left, MB_LEN(f->t.cur) - f->t.cur_off);

        frame_put(&o, MB_DATA(f->t.cur) + f->t.cur_off, n);
        left -= n;
        f->t.cur_off += n;
        while (f->t.cur != NULL && f->t.cur_off == MB_LEN(f->t.cur)) {
            f->t.cur = MB_NEXT(f->t.cur);
            f->t.cur_off = 0;
        }
    }
    w->irq |= dev_net_rx_put(&w->rx, l4 + 20 + opt + len);
    if (flags & TH_ACK)
        f->t.need_ack = 0;
    return 1;
}

/* A reset answering a segment of no flow, or a refused connection. */
static void
tcp_refuse(struct nat_worker *w, const struct nat_pkt *p)
{
    const lkl_u8 *th = p->h + p->l4;
    lkl_u32 flags = th[13], ack = get32(th + 4) + p->len + ((flags & TH_SYN) != 0) + ((flags & TH_FIN) != 0), l4;
    lkl_u8 h[NAT_VNET_HDR + 14 + 40 + 20], *o;
    struct frame_out out;

    if (!dev_net_rx_get(&w->rx, NAT_VNET_HDR + 14 + (p->v6 ? 40 : 20) + 20))
        return;                                  /* the guest asks again */
    out = (struct frame_out){ &w->rx, 0, 0, 0 };
    l4 = frame_head(w, h, p->v6, p->dst, p->src, P_TCP, 64, 0, 20, 1);
    o = h + l4;
    bytes_zero(o, 20);
    bytes_copy(o, th + 2, 2);
    bytes_copy(o + 2, th, 2);
    if (flags & TH_ACK) {
        bytes_copy(o + 4, th + 8, 4);
        o[13] = TH_RST;
    } else {
        put32(o + 8, ack);
        o[13] = TH_RST | TH_ACK;
    }
    o[12] = 5 << 4;
    put16(o + 16, sum_pseudo(p->dst, p->src, p->v6, P_TCP, 20));
    frame_put(&out, h, l4 + 20);
    w->irq |= dev_net_rx_put(&w->rx, l4 + 20);
}

/* End both sides at once.  The guest's reset may find no buffer: its next segment then meets no flow and gets one. */
static void
tcp_reset(struct nat_worker *w, struct nat_flow *f)
{
    if (f->state == T_CONNECTING)
        f->t.rcv_adv = f->t.rcv_nxt;
    (void)tcp_emit(w, f, f->t.snd_nxt, TH_RST | TH_ACK, 0);
    flow_drop(w, f, 1);
}

static void
tcp_options(struct nat_flow *f, const struct nat_pkt *p)
{
    const lkl_u8 *o = p->h + p->l4 + 20, *end = p->h + p->end;

    f->t.mss = 536;
    while (o < end && *o != 0) {
        if (*o == 1) {
            o++;
            continue;
        }
        if (o + 2 > end || o[1] < 2 || o + o[1] > end)
            break;
        if (o[0] == 2 && o[1] == 4)
            f->t.mss = (lkl_u16)get16(o + 2);
        if (o[0] == 3 && o[1] == 3) {
            f->t.scaled = 1;
            f->t.guest_scale = o[2] > 14 ? 14 : o[2];
        }
        o += o[1];
    }
    if (f->t.mss < 64)
        f->t.mss = 64;
    if (f->t.mss > (f->v6 ? NAT_MSS6 : NAT_MSS4))
        f->t.mss = f->v6 ? NAT_MSS6 : NAT_MSS4;
}

static void
tcp_sockopts(struct nat_flow *f)
{
    (void)sock_setint(f, FB_IPPROTO_TCP, FB_TCP_NODELAY, 1);     /* the guest's stack has decided what is worth a segment */
    /* the guest's own keepalives end here; the peer is watched by the host's */
    (void)sock_setint(f, FB_SOL_SOCKET, FB_SO_KEEPALIVE, 1);
    (void)sock_setint(f, FB_IPPROTO_TCP, FB_TCP_KEEPIDLE, 120);
    (void)sock_setint(f, FB_IPPROTO_TCP, FB_TCP_KEEPINTVL, 30);
    (void)sock_setint(f, FB_IPPROTO_TCP, FB_TCP_KEEPCNT, 4);
}

static void
tcp_start_seq(struct nat_worker *w, struct nat_flow *f)
{
    f->t.snd_una = f->t.snd_nxt = f->t.snd_max = (lkl_u32)(w->now >> 6) + (lkl_u32)f->gp * 0x10001u + (lkl_u32)flow_index(f) * 0x9e3779b1u;
}

static int
unreachable(int e)
{
    return e == FB_ENETUNREACH || e == FB_EHOSTUNREACH || e == FB_EHOSTDOWN || e == FB_ENETDOWN;
}

/* The host has no memory or descriptor to spare just now. */
static int
short_of(int e)
{
    return e == 12 || e == 23 || e == 24 || e == 55;     /* ENOMEM, ENFILE, EMFILE, ENOBUFS */
}

/* The guest's SYN. */
static void
tcp_open(struct nat_worker *w, const struct nat_pkt *p)
{
    const lkl_u8 *th = p->h + p->l4;
    lkl_u32 n = p->v6 ? 16 : 4;
    lkl_u8 sa[28] __attribute__((aligned(8)));
    struct nat_flow *f;
    int e;

    if (!host_address(p->v6, p->dst, get16(th + 2), 0, sa)) {
        tcp_refuse(w, p);
        return;
    }
    if ((f = flow_alloc(F_TCP, w->index, p->v6)) == NULL)
        return;                                  /* full: the guest repeats its SYN */
    bytes_copy(f->ga, p->src, n);
    bytes_copy(f->ra, p->dst, n);
    f->gp = (lkl_u16)get16(th);
    f->rp = (lkl_u16)get16(th + 2);
    f->v6 = sa[1] == FB_AF_INET6;                /* of the socket; the guest's side again below */
    e = sock_open(f, FB_SOCK_STREAM, 0);
    f->v6 = p->v6;
    f->state = T_CONNECTING;
    f->t.rcv_nxt = get32(th + 4) + 1;
    f->t.rcv_adv = f->t.rcv_nxt;
    f->t.snd_wnd = get16(th + 14);
    tcp_options(f, p);
    tcp_start_seq(w, f);
    flow_link(w, f);
    f->last = w->now;
    if (e == 0) {
        tcp_sockopts(f);
        ST(&f->want_snd, 1);
        sock_arm(f);
        if ((p->tos & 0xfc) != 0 && sa[1] == FB_AF_INET) {
            f->t.tos = p->tos & 0xfc;
            (void)sock_setint(f, FB_IPPROTO_IP, FB_IP_TOS, f->t.tos);
        }
        e = KI->kern_connectat(cur_td(), FB_AT_FDCWD, f->fd, sa);
    }
    if (e == 0 || e == FB_EINPROGRESS) {
        flow_event(f, EV_SND);                   /* it may be done already */
        return;
    }
    if (short_of(e))
        ;                                        /* the guest repeats its SYN */
    else if (unreachable(e) && !p->v6)
        icmp_error(w, p, 3, e == FB_ENETUNREACH || e == FB_ENETDOWN ? 0 : 1);
    else
        tcp_refuse(w, p);
    flow_drop(w, f, 0);
}

/* The position the next new byte goes out from, back at the first unacknowledged one. */
static void
tcp_rewind(struct nat_flow *f)
{
    f->t.snd_nxt = f->t.snd_una;
    f->t.cur = f->t.chain;
    f->t.cur_off = f->t.chain_off;
    if (!f->t.fin_acked)
        f->t.fin_sent = 0;
}

/* The guest has everything before `ack`. */
static void
tcp_acked(struct nat_flow *f, lkl_u32 ack)
{
    lkl_u32 n = ack - f->t.snd_una, data = min32(n, f->t.held), left = data;
    void *first = f->t.chain, *last = NULL;

    if (n > f->t.held)
        f->t.fin_acked = f->t.fin_sent = 1;
    while (left != 0) {
        lkl_u32 here = MB_LEN(f->t.chain) - f->t.chain_off;

        if (left < here) {
            f->t.chain_off += left;
            break;
        }
        left -= here;
        last = f->t.chain;
        f->t.chain = MB_NEXT(last);
        f->t.chain_off = 0;
    }
    if ((int)(ack - f->t.snd_nxt) > 0) {         /* sent before a rewind, and it did arrive */
        f->t.snd_nxt = ack;
        f->t.cur = f->t.chain;
        f->t.cur_off = f->t.chain_off;
    }
    if (last != NULL) {
        MB_NEXT(last) = NULL;
        KI->m_freem(first);
        if (f->t.chain == NULL)
            f->t.tail = NULL;
    }
    f->t.held -= data;
    __atomic_sub_fetch(&N.held, data, __ATOMIC_RELAXED);
    f->t.snd_una = ack;
}

static void
tcp_input(struct nat_worker *w, struct nat_pkt *p)
{
    const lkl_u8 *th = p->h + p->l4;
    lkl_u32 flags = th[13], seq = get32(th + 4), ack = get32(th + 8), skip;
    struct nat_flow *f = flow_find(w, F_TCP, p->v6, p->src, get16(th), p->dst, get16(th + 2));

    if (f != NULL && (flags & (TH_SYN | TH_ACK | TH_RST)) == TH_SYN && f->state == T_OPEN && seq + 1 != f->t.rcv_nxt && f->t.guest_fin) {
        flow_drop(w, f, 0);                      /* the guest reuses the port of a connection it has closed */
        f = NULL;
    }
    if (f == NULL) {
        if (flags & TH_RST)
            return;
        if ((flags & (TH_SYN | TH_ACK)) == TH_SYN)
            tcp_open(w, p);
        else
            tcp_refuse(w, p);
        return;
    }
    f->last = w->now;
    if (flags & TH_RST) {
        if (f->state == T_SYN_SENT ? ack == f->t.snd_max : seq - f->t.rcv_nxt <= f->t.rcv_adv - f->t.rcv_nxt)
            flow_drop(w, f, 1);
        return;
    }
    switch (f->state) {
    case T_CONNECTING:
        return;                                  /* the guest repeats its SYN while the host connects */
    case T_SYN_RCVD:
        if (flags & TH_SYN) {
            (void)tcp_emit(w, f, f->t.snd_una, TH_SYN | TH_ACK, 0);
            return;
        }
        if (!(flags & TH_ACK) || ack != f->t.snd_max)
            return;
        f->t.snd_una = f->t.snd_nxt = ack;
        f->state = T_OPEN;
        break;
    case T_SYN_SENT:
        if ((flags & (TH_SYN | TH_ACK)) != (TH_SYN | TH_ACK) || ack != f->t.snd_max)
            return;
        f->t.rcv_nxt = f->t.rcv_adv = seq + 1;
        f->t.snd_una = f->t.snd_nxt = ack;
        f->t.scaled = 0;
        tcp_options(f, p);
        f->t.snd_wnd = get16(th + 14);           /* a SYN's window is not scaled */
        f->state = T_OPEN;
        f->t.tries = 0;
        f->t.need_ack = 1;
        STAT(accepted, 1);
        flow_touch(w, f);
        return;
    default:
        if (flags & TH_SYN) {                    /* a SYN-ACK we have answered already */
            f->t.need_ack = 1;
            flow_touch(w, f);
            return;
        }
        break;
    }
    f->t.tries = 0;
    if (flags & TH_ACK) {
        lkl_u32 wnd = get16(th + 14) << f->t.guest_scale;

        if (ack - f->t.snd_una <= f->t.snd_max - f->t.snd_una) {
            if (ack != f->t.snd_una) {
                tcp_acked(f, ack);
                f->t.dups = 0;
                f->due = ~0ull;                  /* progress: the retransmission timer starts over */
            } else if (p->len == 0 && wnd == f->t.snd_wnd && !(flags & TH_FIN) && f->t.snd_nxt != f->t.snd_una && ++f->t.dups == 3) {
                tcp_rewind(f);
            }
            f->t.snd_wnd = wnd;
            if (wnd != 0)
                f->t.probe = 0;
            flow_touch(w, f);
        }
    }
    if (p->len == 0 && !(flags & TH_FIN)) {
        if (seq != f->t.rcv_nxt)                 /* a keepalive, or an old segment: tell the guest where we are */
            f->t.need_ack = 1;
        if (f->t.need_ack)
            flow_touch(w, f);
        return;
    }
    f->t.need_ack = 1;
    flow_touch(w, f);
    skip = f->t.rcv_nxt - seq;
    if (skip > p->len || f->t.guest_fin)
        return;                                  /* a gap before it, or all of it seen before */
    if (p->len > skip) {
        lkl_u32 i, sent, room = p->len - skip;
        int e;

        for (i = 0; skip != 0; i++) {
            lkl_u32 n = min32(skip, (lkl_u32)w->iov[i].iov_len);

            w->iov[i].iov_base = (char *)w->iov[i].iov_base + n;
            w->iov[i].iov_len -= n;
            skip -= n;
            if (w->iov[i].iov_len != 0)
                break;
        }
        do {                                     /* the PS5's sosend takes one chunk at a time; the bytes taken leave the iovec */
            for (i = 0; i + 1 < p->iovcnt && w->iov[i].iov_len == 0; i++)
                ;
            e = sock_send(f, NULL, w->iov + i, p->iovcnt - i, room, &sent);
            f->t.rcv_nxt += sent;
            room -= sent;
        } while (e == 0 && sent != 0 && room != 0);
        if (room != 0) {
            if (e != 0 && e != FB_EWOULDBLOCK && e != LKL_SOSEND_NOMBUF)
                flow_event(f, EV_RCV);           /* the connection is gone: tcp_event finds out why */
            return;                              /* the rest comes again */
        }
    }
    if (flags & TH_FIN) {
        f->t.rcv_nxt++;
        f->t.rcv_adv = f->t.rcv_nxt;
        f->t.guest_fin = 1;
        (void)KI->so_shutdown(f->so, 1, cur_td());
    }
}

/* The host socket changed: connected, refused, reset, readable, or room to send. */
static void
tcp_event(struct nat_worker *w, struct nat_flow *f, lkl_u32 ev)
{
    if (f->state == T_CONNECTING) {
        int e = sock_error(f);

        if (e != 0) {
            if (unreachable(e) && !f->v6)
                icmp_unreachable(w, f, e == FB_ENETUNREACH || e == FB_ENETDOWN ? 0 : 1);
            else
                (void)tcp_emit(w, f, f->t.snd_nxt, TH_RST | TH_ACK, 0);
            flow_drop(w, f, 0);
            return;
        }
        if (!sock_connected(f))
            return;
        ST(&f->want_snd, 0);
        f->state = T_SYN_RCVD;
        f->t.snd_max = f->t.snd_nxt = f->t.snd_una + 1;
        (void)tcp_emit(w, f, f->t.snd_una, TH_SYN | TH_ACK, 0);  /* not sent for want of a buffer: the timer sends it */
        flow_due(w, f, w->now + SEC);
        return;
    }
    if (ev & EV_NEW) {                           /* accepted by worker 0 */
        f->last = w->now;
        tcp_start_seq(w, f);
        f->t.snd_max = f->t.snd_nxt = f->t.snd_una + 1;
        sock_arm(f);
        (void)tcp_emit(w, f, f->t.snd_una, TH_SYN, 0);
        flow_due(w, f, w->now + SEC);
        return;
    }
    if (f->state == T_OPEN)
        flow_touch(w, f);
}

/* How long the guest may take to answer. */
static lkl_u64
tcp_patience(const struct nat_flow *f)
{
    lkl_u64 wait;

    if (f->state != T_OPEN || f->t.snd_wnd != 0) {
        wait = NAT_RTO_NS << f->t.tries;
        return wait > NAT_RTO_MAX_NS ? NAT_RTO_MAX_NS : wait;
    }
    wait = NAT_PROBE_NS << f->t.probe;
    return f->t.held == 0 || wait > NAT_PERSIST_NS ? NAT_PERSIST_NS : wait;
}

/* What there is to tell the guest.  Returns whether the flow wants another turn. */
static int
tcp_output(struct nat_worker *w, struct nat_flow *f)
{
    lkl_u32 moved = 0;
    int more = 0;

    if (f->state != T_OPEN)
        return 0;
    for (;;) {
        lkl_u32 flight = f->t.snd_nxt - f->t.snd_una, unsent, wnd, n;

        if (f->t.fin_sent)
            break;
        unsent = f->t.held - flight;
        wnd = f->t.snd_wnd > flight ? f->t.snd_wnd - flight : 0;
        if (unsent == 0 && !f->t.eof && wnd != 0) {
            lkl_u32 cap = __atomic_load_n(&N.held, __ATOMIC_RELAXED) > NAT_HOLD_ALL ? NAT_HOLD_TIGHT : NAT_HOLD, got = 0;
            void *chain = NULL;
            int e;

            if (f->t.held >= cap)
                break;                           /* the guest's next acknowledgement goes on */
            e = sock_take(f, min32(wnd, cap - f->t.held), &chain, &got, NULL, NULL);
            if (e == FB_EWOULDBLOCK)
                break;
            if (e != 0) {
                tcp_reset(w, f);
                return 0;
            }
            if (chain == NULL || got == 0) {
                if (chain != NULL)
                    KI->m_freem(chain);
                f->t.eof = 1;
                continue;
            }
            STAT(received_bytes, got);
            __atomic_add_fetch(&N.held, got, __ATOMIC_RELAXED);
            f->t.held += got;
            if (f->t.tail != NULL) {
                MB_NEXT(f->t.tail) = chain;
            } else {
                f->t.chain = chain;
                f->t.chain_off = 0;
            }
            if (f->t.cur == NULL) {
                f->t.cur = chain;
                f->t.cur_off = 0;
            }
            for (f->t.tail = chain; MB_NEXT(f->t.tail) != NULL; f->t.tail = MB_NEXT(f->t.tail))
                ;
            while (f->t.cur != NULL && f->t.cur_off == MB_LEN(f->t.cur)) {
                f->t.cur = MB_NEXT(f->t.cur);
                f->t.cur_off = 0;
            }
            continue;
        }
        if (unsent == 0) {
            if (!f->t.eof)
                break;
            if (!tcp_emit(w, f, f->t.snd_nxt, TH_FIN | TH_ACK, 0))
                return 1;
            f->t.fin_sent = 1;
            f->t.snd_nxt++;
            if ((int)(f->t.snd_nxt - f->t.snd_max) > 0)
                f->t.snd_max = f->t.snd_nxt;
            moved = 1;
            break;
        }
        n = min32(min32(unsent, wnd), NAT_GSO);
        if (n > f->t.mss)
            n -= n % f->t.mss;
        else if (n < unsent && n < f->t.mss && flight != 0)
            n = 0;                               /* a sliver of window: wait for more */
        if (n == 0)
            break;
        if (moved >= NAT_TURN) {
            more = 1;
            break;
        }
        if (!tcp_emit(w, f, f->t.snd_nxt, n == unsent ? TH_ACK | TH_PSH : TH_ACK, n))
            return 1;
        f->t.snd_nxt += n;
        if ((int)(f->t.snd_nxt - f->t.snd_max) > 0)
            f->t.snd_max = f->t.snd_nxt;
        moved += n;
    }
    if (!f->t.guest_fin) {
        /* The guest is told about new room when it matters to it: a window it can fill at once, or one that was nearly shut. */
        lkl_u32 promised = f->t.rcv_adv - f->t.rcv_nxt, room = sock_space(f), step = f->t.scaled ? 32768 : 2 * f->t.mss;

        if (promised < step && room < 2 * step) {
            ST(&f->want_snd, 1);
            room = sock_space(f);                /* room made before the flag was up raised no event */
        }
        if ((int)(room - promised) >= (int)min32(step, promised + 2 * f->t.mss)) {
            f->t.need_ack = 1;
            ST(&f->want_snd, 0);
        } else if (promised >= step) {
            ST(&f->want_snd, 0);
        }
    }
    if (f->t.need_ack && !tcp_emit(w, f, f->t.snd_nxt, TH_ACK, 0))
        return 1;
    if (f->t.guest_fin && f->t.fin_acked) {
        flow_drop(w, f, 0);
        return 0;
    }
    if (f->t.snd_nxt != f->t.snd_una || (f->t.snd_wnd == 0 && !f->t.fin_acked)) {
        /* a shut window opens with a segment of its own; asking is for the one that got lost */
        lkl_u64 rto = tcp_patience(f);

        if (moved != 0 || f->due == ~0ull || f->due > w->now + rto)
            flow_due(w, f, w->now + rto);
    } else {
        f->due = w->now + NAT_IDLE_NS;
        if (f->due < w->due)
            w->due = f->due;
    }
    return more;
}

static void
tcp_timer(struct nat_worker *w, struct nat_flow *f)
{
    if (f->state == T_CONNECTING) {
        f->due = ~0ull;
        return;
    }
    if (f->t.tries >= (f->state == T_OPEN ? NAT_TRIES : 5u)) {
        tcp_reset(w, f);
        return;
    }
    f->t.tries++;
    if (f->t.probe < 8)
        f->t.probe++;
    flow_due(w, f, w->now + tcp_patience(f));
    if (f->state != T_OPEN) {
        (void)tcp_emit(w, f, f->t.snd_una, f->state == T_SYN_RCVD ? TH_SYN | TH_ACK : TH_SYN, 0);
        return;
    }
    if (f->t.held != 0 && f->t.snd_wnd == 0) {
        lkl_u32 n = min32(f->t.held, f->t.mss);

        tcp_rewind(f);
        if (!tcp_emit(w, f, f->t.snd_nxt, TH_ACK, n))
            return;
        f->t.snd_nxt += n;
        if ((int)(f->t.snd_nxt - f->t.snd_max) > 0)
            f->t.snd_max = f->t.snd_nxt;
    } else if (f->t.snd_nxt != f->t.snd_una) {
        tcp_rewind(f);
        flow_touch(w, f);
    } else {
        (void)tcp_emit(w, f, f->t.snd_una - 1, TH_ACK, 0);   /* outside the window: the guest answers with its state, or a reset */
    }
}

/* ---- connections from the host's side ------------------------------------------------------------------------------------ */

/* A listener of the host for a port the guest listens on.  0: refused, ask again later. */
static int
tcp_listen(struct nat_worker *w, lkl_u32 port, int v6)
{
    struct nat_flow *f = flow_alloc(F_LISTEN, w->index, v6);
    int e;

    if (f == NULL)
        return 0;
    f->gp = (lkl_u16)port;
    e = sock_open(f, FB_SOCK_STREAM, 0);
    if (e == 0) {
        (void)sock_setint(f, FB_SOL_SOCKET, FB_SO_REUSEADDR, 1);
        e = sock_bind(f, port);
    }
    if (e == 0)
        e = KI->kern_listen(cur_td(), f->fd, 128);
    flow_link(w, f);
    if (e != 0) {
        flow_drop(w, f, 0);
        return 0;
    }
    KI->solisten_upcall_set(f->so, nat_upcall, f);
    __atomic_add_fetch(&N.upcalls, 1, __ATOMIC_RELAXED);
    f->armed = 2;
    flow_event(f, EV_RCV);
    return 1;
}

static int
tcp_mirror(struct nat_worker *w, lkl_u32 port, int on)
{
    static const lkl_u8 any[16];
    struct nat_flow *f;
    int v6;

    if (on) {
        if (!tcp_listen(w, port, 0))
            return 0;
        if (LD(&N.nic.v6_up))
            (void)tcp_listen(w, port, 1);
    } else {
        for (v6 = 0; v6 < 2; v6++)
            if ((f = flow_find(w, F_LISTEN, v6, any, port, any, 0)) != NULL)
                flow_drop(w, f, 0);
    }
    port_mark(N.have[0], port, on);
    return 1;
}

/* Worker 0: hand each new connection to the worker its ports belong to. */
static void
tcp_accept(struct nat_worker *w, struct nat_flow *l)
{
    lkl_u32 n;

    for (n = 0; n < 32; n++) {
        void *td = cur_td(), *fp = NULL, *sa = NULL;
        struct nat_flow *f;
        lkl_u32 rp;
        int fd;

        if (KI->kern_accept(td, l->fd, NULL, NULL, &fp) != 0)
            return;                              /* nobody, or no descriptor: the next connection tries again */
        fd = (int)*(volatile long *)((char *)td + KB->thread_td_retval);
        lkl_fd_acct_open(LKL_FA_SOCK);
        f = KI->so_sockaddr(*(void **)((char *)fp + KB->file_f_data), 1, &sa) == 0 && sa != NULL && (!l->v6 || LD(&N.guest6_known)) ?
            flow_alloc(F_TCP, 0, l->v6) : NULL;
        if (f == NULL) {
            if (sa != NULL)
                KI->free_soname(sa);
            (void)KI->kern_close(td, fd);
            lkl_fd_acct_close(LKL_FA_SOCK);
            KI->fdrop(fp, td);
            continue;
        }
        STAT(created, 1);
        STAT(sockets_live, 1);
        rp = get16((lkl_u8 *)sa + 2);
        f->worker = (lkl_u8)worker_of(P_TCP, l->gp, rp);
        f->fd = fd;
        f->fp = fp;
        f->so = *(void **)((char *)fp + KB->file_f_data);
        f->gp = l->gp;
        f->rp = (lkl_u16)rp;
        guest_view(l->v6, sa, f->ra);
        KI->free_soname(sa);
        bytes_copy(f->ga, l->v6 ? N.guest6 : N.nic.guest_ip, l->v6 ? 16 : 4);
        f->state = T_SYN_SENT;
        f->t.scaled = 1;                         /* offered; what the guest answers counts */
        f->t.mss = 536;
        tcp_sockopts(f);
        flow_event(f, EV_NEW);
    }
    flow_event(l, EV_RCV);
    (void)w;
}
