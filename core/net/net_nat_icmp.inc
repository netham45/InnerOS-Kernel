/*
 * net_nat_icmp.inc - worker 0's other work, included by net_nat.c: ARP, DHCP and neighbour discovery (core/dev/dev_net_nic.c builds the answers), the
 * guest's pings, the ICMP errors both sides owe each other, multicast membership, and whether the host has IPv6.
 *
 * One raw ICMP socket carries the guest's echo requests and brings back the replies, and the errors other routers send about the guest's datagrams (port
 * unreachable, time exceeded: what a resolver's failover and traceroute live on).
 */

/* An ICMP message of n bytes at w->small + 34 becomes a frame from `src` to `dst`. */
static void
icmp_frame(struct nat_worker *w, const lkl_u8 *src, const lkl_u8 *dst, lkl_u32 ttl, lkl_u32 n)
{
    lkl_u8 *f = w->small, *ip = f + 14, *m = ip + 20;

    bytes_copy(f, dev_net_mac(), 6);
    bytes_copy(f + 6, N.nic.gw_mac, 6);
    put16(f + 12, 0x0800);
    bytes_zero(ip, 20);
    ip[0] = 0x45;
    put16(ip + 2, 20 + n);
    ip[8] = (lkl_u8)ttl;
    ip[9] = P_ICMP;
    bytes_copy(ip + 12, src, 4);
    bytes_copy(ip + 16, dst, 4);
    put16(ip + 10, ~sum_fold(sum_bytes(ip, 20, 0)));
    put16(m + 2, 0);
    put16(m + 2, ~sum_fold(sum_bytes(m, n, 0)));
    frame_small(w, f, 34 + n);
}

/* The error a datagram or SYN of the guest earned, from the gateway: it quotes the guest's own IP header and eight bytes. */
static void
icmp_error(struct nat_worker *w, const struct nat_pkt *p, lkl_u32 type, lkl_u32 code)
{
    lkl_u32 n = min32(p->l4 - p->l3 + 8, p->hn - p->l3);
    lkl_u8 *m = w->small + 34;

    bytes_zero(m, 8);
    m[0] = (lkl_u8)type;
    m[1] = (lkl_u8)code;
    bytes_copy(m + 8, p->h + p->l3, n);
    icmp_frame(w, N.nic.gw_ip, p->src, 64, 8 + n);
}

/* The IPv4 header and first eight bytes of something the guest sent, as an ICMP error quotes it: ports or echo id/seq in `head`. */
static void
icmp_quote(lkl_u8 *q, const lkl_u8 *src, const lkl_u8 *dst, lkl_u32 proto, const lkl_u8 head[8])
{
    bytes_zero(q, 20);
    q[0] = 0x45;
    put16(q + 2, 28);
    q[8] = 1;
    q[9] = (lkl_u8)proto;
    bytes_copy(q + 12, src, 4);
    bytes_copy(q + 16, dst, 4);
    put16(q + 10, ~sum_fold(sum_bytes(q, 20, 0)));
    bytes_copy(q + 20, head, 8);
}

/* A connection attempt the host found no way for. */
static void
icmp_unreachable(struct nat_worker *w, struct nat_flow *f, lkl_u32 code)
{
    lkl_u8 *m = w->small + 34, head[8];

    put16(head, f->gp);
    put16(head + 2, f->rp);
    put32(head + 4, f->t.rcv_nxt - 1);           /* the SYN's sequence number */
    bytes_zero(m, 8);
    m[0] = 3;
    m[1] = (lkl_u8)code;
    icmp_quote(m + 8, f->ga, f->ra, P_TCP, head);
    icmp_frame(w, N.nic.gw_ip, f->ga, 64, 36);
}

/* ---- the raw socket ---- */

static struct nat_flow *
raw_flow(struct nat_worker *w)
{
    struct nat_flow *f = flow_at(N.raw);

    if (f != NULL || w->now < N.raw_retry)
        return f;
    N.raw_retry = w->now + NAT_RAW_RETRY_NS;     /* a host that refuses raw sockets is not asked at every ping */
    f = flow_alloc(F_RAW, w->index, 0);
    if (f == NULL)
        return NULL;
    flow_link(w, f);
    if (sock_open(f, FB_SOCK_RAW, P_ICMP) != 0) {
        flow_drop(w, f, 0);
        return NULL;
    }
    sock_arm(f);
    N.raw = flow_index(f);
    return f;
}

static struct nat_echo *
echo_find(const lkl_u8 *dst, const lkl_u8 *idseq)
{
    lkl_u32 i;

    for (i = 0; i < NAT_ECHOES; i++)
        if (N.echo[i].used && same(N.echo[i].dst, dst, 4) && same(N.echo[i].idseq, idseq, 4))
            return &N.echo[i];
    return NULL;
}

/* An echo request to a host beyond the gateway. */
static void
echo_send(struct nat_worker *w, const lkl_u8 *guest, const struct lkl_nic_echo *e)
{
    struct nat_flow *f = raw_flow(w);
    struct nat_echo *t = echo_find(e->dst, e->icmp + 4);
    lkl_u8 sa[16] __attribute__((aligned(8))) = { 16, FB_AF_INET };
    struct dev_iovec iov = { (void *)e->icmp, e->icmp_len };
    lkl_u32 i, sent;

    if (f == NULL)
        return;
    for (i = 0; t == NULL && i < NAT_ECHOES; i++)
        if (!N.echo[i].used || N.echo[i].due <= w->now)
            t = &N.echo[i];
    if (t == NULL)
        return;
    t->used = 1;
    bytes_copy(t->dst, e->dst, 4);
    bytes_copy(t->ga, guest, 4);
    bytes_copy(t->idseq, e->icmp + 4, 4);
    t->due = w->now + NAT_ECHO_NS;
    bytes_copy(sa + 4, e->dst, 4);
    if (f->u.ttl != e->ttl) {
        f->u.ttl = e->ttl;
        (void)sock_setint(f, FB_IPPROTO_IP, FB_IP_TTL, e->ttl == 64 ? 64 : e->ttl - 1);
    }
    if (sock_send(f, sa, &iov, 1, e->icmp_len, &sent) != 0)
        t->used = 0;
}

/* Somebody's error about a packet of ours: q is the packet it quotes, n bytes of it. */
static void
error_input(struct nat_worker *w, const lkl_u8 *from, const lkl_u8 *icmp, const lkl_u8 *q, lkl_u32 n)
{
    lkl_u32 ihl = n >= 28 ? (q[0] & 15u) * 4 : 0, i, port;
    lkl_u8 *m = w->small + 34, ga[4], head[8], src[16], sa[28] = { 0 };

    if (ihl < 20 || n < ihl + 8)
        return;
    bytes_copy(head, q + ihl, 8);
    if (q[9] == P_ICMP) {
        struct nat_echo *t = echo_find(q + 16, q + ihl + 4);

        if (t == NULL)
            return;
        bytes_copy(ga, t->ga, 4);
        t->used = 0;
    } else if (q[9] == P_UDP) {
        port = get16(head);
        for (i = 0; i < NAT_FLOWS; i++)          /* another worker's flow: read as it is now, at worst the error goes to a guest port just closed */
            if (__atomic_load_n(&N.flow[i].kind, __ATOMIC_ACQUIRE) == F_UDP && !N.flow[i].v6 && !N.flow[i].dead &&
                __atomic_load_n(&N.flow[i].u.host_port, __ATOMIC_ACQUIRE) == port)
                break;
        if (i == NAT_FLOWS)
            return;
        bytes_copy(ga, N.flow[i].ga, 4);
        put16(head, N.flow[i].gp);
    } else {
        return;                                  /* the host's own TCP deals with its errors */
    }
    bytes_copy(sa + 4, from, 4);
    guest_view(0, sa, src);
    bytes_copy(m, icmp, 8);
    icmp_quote(m + 8, ga, q + 16, q[9], head);
    icmp_frame(w, src, ga, 64, 36);
}

static int
raw_output(struct nat_worker *w, struct nat_flow *f)
{
    lkl_u32 turn;

    for (turn = 0; turn < 32; turn++) {
        lkl_u32 got = 0, at = 0, ihl;
        lkl_u8 *b = w->whole;
        void *chain, *m;

        if (sock_take(f, 65536, &chain, &got, NULL, NULL) != 0)
            return 0;
        for (m = chain; m != NULL && at < sizeof(w->whole); m = MB_NEXT(m)) {
            lkl_u32 n = min32(MB_LEN(m), sizeof(w->whole) - at);

            bytes_copy(b + at, MB_DATA(m), n);
            at += n;
        }
        if (chain != NULL)
            KI->m_freem(chain);
        ihl = (b[0] & 15u) * 4;
        if (got > at || at < 28 || ihl < 20 || at < ihl + 8 || b[9] != P_ICMP)
            continue;
        if (b[ihl] == 0) {
            struct nat_echo *t = echo_find(b + 12, b + ihl + 4);

            if (t == NULL || at - ihl > LKL_NIC_ICMP_MAX)
                continue;                        /* the host's own pings */
            t->used = 0;
            bytes_copy(w->small + 34, b + ihl, at - ihl);
            icmp_frame(w, t->dst, t->ga, b[8], at - ihl);
        } else if (b[ihl] == 3 || b[ihl] == 11) {
            error_input(w, b + 12, b + ihl, b + ihl + 8, at - ihl - 8);
        }
    }
    return 1;
}

/* ---- multicast membership ---- */

static void
group_set(const lkl_u8 *addr, int on)
{
    lkl_u32 i, slot = NAT_GROUPS;

    if ((addr[0] & 0xf0) != 0xe0)
        return;
    for (i = 0; i < NAT_GROUPS; i++) {
        if ((LD(&N.group[i].wanted) || LD(&N.group[i].users)) && same(N.group[i].addr, addr, 4)) {
            slot = i;
            break;
        }
        if (slot == NAT_GROUPS && on && !LD(&N.group[i].wanted) && !LD(&N.group[i].users))
            slot = i;
    }
    if (slot == NAT_GROUPS || LD(&N.group[slot].wanted) == (lkl_u32)on)
        return;
    bytes_copy(N.group[slot].addr, addr, 4);
    ST(&N.group[slot].wanted, (lkl_u32)on);
    for (i = 0; i < N.nworkers; i++) {
        ST(&N.w[i].groups_dirty, 1);
        kick(&N.w[i]);
    }
}

static void
igmp_input(const lkl_u8 *m, lkl_u32 n)
{
    lkl_u32 i, at = 8;

    if (n < 8)
        return;
    if (m[0] == 0x12 || m[0] == 0x16 || m[0] == 0x17) {
        group_set(m + 4, m[0] != 0x17);
        return;
    }
    if (m[0] != 0x22)
        return;
    for (i = get16(m + 6); i != 0 && at + 8 <= n; i--) {
        lkl_u32 type = m[at], sources = get16(m + at + 2);

        if (type == 2 || type == 4 || type == 5 || ((type == 1 || type == 3) && sources != 0))
            group_set(m + at + 4, 1);
        else if (type == 3 || type == 1)         /* "only these sources", and there are none: left */
            group_set(m + at + 4, 0);
        at += 8 + sources * 4 + m[at + 1] * 4u;
    }
}

/* ---- IPv6 on the host ---- */

static void
guest6_learn(const lkl_u8 *a)
{
    lkl_host_hlock_lock(N.lock);
    if (!LD(&N.guest6_known)) {
        bytes_copy(N.guest6, a, 16);
        ST(&N.guest6_known, 1);
    }
    lkl_host_hlock_unlock(N.lock);
}

/* Whether the host has a route to the IPv6 internet and a global address to use on it.  Connecting a datagram socket sends nothing. */
static int
v6_route(void)
{
    lkl_u8 sa[28] __attribute__((aligned(8))) = { 28, FB_AF_INET6, 0, 53, [8] = 0x20, [9] = 0x01, [10] = 0x48, [11] = 0x60, [12] = 0x48, [13] = 0x60, [22] = 0x88, [23] = 0x88 };
    struct nat_flow f;
    void *name = NULL;
    int up = 0;

    bytes_zero(&f, sizeof(f));
    f.v6 = 1;
    f.fd = -1;
    if (sock_open(&f, FB_SOCK_DGRAM, 0) != 0)
        return 0;
    if (KI->kern_connectat(cur_td(), FB_AT_FDCWD, f.fd, sa) == 0 && KI->so_sockaddr(f.so, 0, &name) == 0 && name != NULL) {
        up = (((const lkl_u8 *)name)[8] & 0xe0) == 0x20;
        KI->free_soname(name);
    }
    sock_close(&f, 0);
    return up;
}

static void
router_timer(struct nat_worker *w)
{
    if (N.v6_due <= w->now) {
        lkl_u32 up = (lkl_u32)v6_route();

        N.v6_due = w->now + NAT_V6_CHECK_NS;
        if (up != N.nic.v6_up) {
            ST(&N.nic.v6_up, up);
            N.ra_due = 0;
        }
    }
    if (N.ra_due <= w->now) {
        N.ra_due = N.nic.v6_up ? w->now + NAT_RA_NS : ~0ull;
        if (N.nic.v6_up || N.ra_sent)
            frame_small(w, w->small, lkl_nic_advertise(&N.nic, N.nic.v6_up ? LKL_NIC_RA_LIFETIME : 0, w->small, sizeof(w->small)));
        N.ra_sent = N.nic.v6_up;
    }
    if (N.v6_due < w->due)
        w->due = N.v6_due;
    if (N.ra_due < w->due)
        w->due = N.ra_due;
}

/* ---- everything that is not a TCP segment or a datagram ---- */

static void
router_input(struct nat_worker *w, struct dev_vreq *req)
{
    lkl_u8 *f = w->whole;
    lkl_u32 n = peek(req, f, sizeof(w->whole)), reply;
    struct lkl_nic_echo e;
    struct where o;

    if (req->total_len - NAT_VNET_HDR != n || req->priv != NULL)
        return;                                  /* longer than any of these gets */
    reply = lkl_nic_handle(&N.nic, f, n, w->small, sizeof(w->small));
    if (reply != 0) {
        frame_small(w, w->small, reply);
        return;
    }
    if (!parse_ip(f, n, n, &o) || o.v6)
        return;
    if (o.proto == P_IGMP) {
        igmp_input(f + o.l4, o.len);
        return;
    }
    switch (lkl_nic_icmp_classify(&N.nic, f, n, &e)) {
    case LKL_NIC_ECHO_FORWARD:
        echo_send(w, f + 26, &e);
        break;
    case LKL_NIC_ECHO_REFUSE_TTL:
        if (pkt_load(w, req, &o))
            icmp_error(w, &w->pkt, 11, 0);
        break;
    default:
        break;
    }
}
