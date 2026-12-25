/*
 * net_nat_udp.inc - UDP, included by net_nat.c.  One host socket per guest port, whoever the guest talks to from it: replies and strangers' datagrams come
 * back to that port, which is what games, STUN and discovery protocols expect.  A port the guest listens on is the same port on the host.
 */
static void
udp_sockopts(struct nat_flow *f)
{
    /* What arrives while the worker is off its CPU waits here, whatever buffer the guest's program asked for: 50 ms of a 150 Mbit/s video stream.  Linux's
     * default once many ports are in use, and always for sending; halved until the host takes it. */
    int size[2] = { NAT_UDP_BUF, __atomic_load_n(&N.st.sockets_live, __ATOMIC_RELAXED) <= NAT_UDP_WIDE ? NAT_UDP_WIDE_BUF : NAT_UDP_BUF };
    static const int names[2] = { FB_SO_SNDBUF, FB_SO_RCVBUF };
    int i;

    for (i = 0; i < 2; i++)
        for (; size[i] >= 16384 && sock_setint(f, FB_SOL_SOCKET, names[i], size[i]) != 0; size[i] /= 2)
            ;
    (void)sock_setint(f, FB_SOL_SOCKET, FB_SO_BROADCAST, 1);
    if (!f->v6)
        (void)sock_setint(f, FB_IPPROTO_IP, FB_IP_MULTICAST_LOOP, 0);     /* the guest's own stack loops back what it sends */
}

/* A socket for the flow, on the same port of the host if that is to be had; a mirrored one takes no other.  0 or a FreeBSD errno. */
static int
udp_socket(struct nat_flow *f)
{
    void *sa = NULL;
    int e = sock_open(f, FB_SOCK_DGRAM, 0);

    if (e != 0)
        return e;
    udp_sockopts(f);
    if (f->u.mirror || f->gp >= 1024)           /* the same port outside, if it is free */
        e = sock_bind(f, f->gp);
    if (e == FB_EADDRINUSE && f->u.mirror && (f->gp == 5353 || f->gp == 1900)) {
        (void)sock_setint(f, FB_SOL_SOCKET, FB_SO_REUSEPORT, 1);          /* discovery protocols share their port */
        e = sock_bind(f, f->gp);
    }
    if (e != 0 && f->u.mirror) {
        sock_close(f, 0);
        return e;
    }
    if (f->u.mirror && !f->v6)
        (void)sock_setint(f, FB_IPPROTO_IP, FB_IP_RECVDSTADDR, 1);        /* tells a multicast datagram from one to the host */
    if (e == 0 && KI->so_sockaddr(f->so, 0, &sa) == 0 && sa != NULL) {
        __atomic_store_n(&f->u.host_port, (lkl_u16)get16((lkl_u8 *)sa + 2), __ATOMIC_RELEASE);
        KI->free_soname(sa);
    }
    f->u.ttl = 64;
    sock_arm(f);
    return 0;
}

static struct nat_flow *
udp_flow(struct nat_worker *w, int v6, const lkl_u8 *ga, lkl_u32 gp, int mirror)
{
    struct nat_flow *f = flow_alloc(F_UDP, w->index, v6);

    if (f == NULL)
        return NULL;
    bytes_copy(f->ga, ga, v6 ? 16 : 4);
    f->gp = (lkl_u16)gp;
    f->u.mirror = (lkl_u8)mirror;
    f->last = w->now;
    flow_link(w, f);
    if (udp_socket(f) != 0) {
        flow_drop(w, f, 0);
        return NULL;
    }
    flow_due(w, f, w->now + NAT_UDP_ONEWAY_NS);
    return f;
}

static void
udp_input(struct nat_worker *w, struct nat_pkt *p)
{
    const lkl_u8 *uh = p->h + p->l4;
    lkl_u32 gp = get16(uh), rp = get16(uh + 2), sent, ttl, ulen = get16(uh + 4);
    lkl_u8 sa[28] __attribute__((aligned(8)));
    struct nat_flow *f;
    int e;

    if (ulen < 8 || ulen - 8 > p->len || gp == 0 || rp == 0)
        return;
    p->len = ulen - 8;
    if (p->v6 && (p->src[0] & 0xe0) != 0x20 && !same(p->src, N.nic.net6, 8))
        return;                                  /* link-local chatter */
    if (!host_address(p->v6, p->dst, rp, 1, sa) || sa[1] != (p->v6 ? FB_AF_INET6 : FB_AF_INET)) {
        if (!p->v6 && p->dst[0] < 224)
            icmp_error(w, p, 3, 3);
        return;
    }
    if (p->ttl <= 1 && !p->v6 && p->dst[0] < 224) {
        icmp_error(w, p, 11, 0);                 /* this is where a router's first hop ends */
        return;
    }
    if (p->v6 && !LD(&N.guest6_known))
        guest6_learn(p->src);
    f = flow_find(w, F_UDP, p->v6, p->src, gp, NULL, 0);
    if (f == NULL) {
        f = udp_flow(w, p->v6, p->src, gp, 0);
        if (f == NULL)
            return;
        f->u.dns = rp == 53;
    }
    f->last = w->now;
    if (rp != 53)
        f->u.dns = 0;
    /* A router takes one hop; what a Linux sender starts with leaves the host as the host's own default. */
    ttl = p->ttl >= 60 && p->ttl <= 64 ? 64 : p->ttl - 1u;
    if (p->ttl > 1 && f->u.ttl != ttl) {
        f->u.ttl = (lkl_u8)ttl;
        (void)sock_setint(f, f->v6 ? FB_IPPROTO_IPV6 : FB_IPPROTO_IP, f->v6 ? FB_IPV6_UNICAST_HOPS : FB_IP_TTL, f->u.ttl);
    }
    if (!p->v6 && f->u.tos != (p->tos & 0xfc)) {
        f->u.tos = p->tos & 0xfc;
        (void)sock_setint(f, FB_IPPROTO_IP, FB_IP_TOS, f->u.tos);
    }
    if (p->iovcnt == 0) {
        w->iov[0] = (struct dev_iovec){ w->whole, 0 };
        p->iovcnt = 1;
    }
    e = sock_send(f, sa, w->iov, p->iovcnt, p->len, &sent);
    if (unreachable(e) && !p->v6)
        icmp_error(w, p, 3, e == FB_ENETUNREACH || e == FB_ENETDOWN ? 0 : 1);
    if (f->u.host_port == 0) {                   /* the first send gave it one */
        void *name = NULL;

        if (KI->so_sockaddr(f->so, 0, &name) == 0 && name != NULL) {
            __atomic_store_n(&f->u.host_port, (lkl_u16)get16((lkl_u8 *)name + 2), __ATOMIC_RELEASE);
            KI->free_soname(name);
        }
    }
}

/* The address a datagram was sent to, from its ancillary data (IP_RECVDSTADDR): 0 when there is none. */
static int
udp_sent_to(void *control, lkl_u8 dst[4])
{
    void *m;
    int found = 0;

    for (m = control; m != NULL && !found; m = MB_NEXT(m)) {
        const lkl_u8 *d = MB_DATA(m);
        lkl_u32 len = MB_LEN(m), off = 0;

        while (off + 16 + 4 <= len) {
            lkl_u32 clen = *(const lkl_u32 *)(d + off);
            const int *kind = (const int *)(d + off + 4);

            if (clen < 12 || clen > len - off)
                break;
            if (kind[0] == FB_IPPROTO_IP && kind[1] == FB_IP_RECVDSTADDR) {
                bytes_copy(dst, d + off + 16, 4);
                found = 1;
                break;
            }
            off += (clen + 7) & ~7u;
        }
    }
    return found;
}

/* Datagrams for the guest.  Returns whether there may be more. */
static int
udp_output(struct nat_worker *w, struct nat_flow *f)
{
    lkl_u32 turn, head = NAT_VNET_HDR + 14 + (f->v6 ? 40u : 20u) + 8;

    for (turn = 0; turn < NAT_UDP_TURN; turn++) {
        lkl_u8 h[NAT_VNET_HDR + 14 + 40 + 8], src[16], dst[16];
        lkl_u32 queued = 65535, got = 0, l4;
        void *chain, *from = NULL, *control = NULL, *m;
        struct frame_out o;

        if (have_sockbuf()) {
            queued = SB_LD((const char *)f->so + KB->socket_so_rcv + KB->sockbuf_sb_ccc);
            if (queued == 0)
                return 0;
            if (queued > 65535)
                queued = 65535;
        }
        if (!dev_net_rx_have(head + queued)) {   /* the datagram waits in the socket */
            ST(&w->starved, head + queued);
            if (!dev_net_rx_have(head + queued))
                return 1;
            ST(&w->starved, 0);
        }
        if (sock_take(f, 65536, &chain, &got, &from, f->u.mirror && !f->v6 ? &control : NULL) != 0) {
            if (from != NULL)
                KI->free_soname(from);
            if (control != NULL)
                KI->m_freem(control);
            return 0;                            /* none, or an error the socket has reported and forgotten */
        }
        bytes_copy(dst, f->ga, 16);
        if (control != NULL) {
            lkl_u8 to[4];

            if (udp_sent_to(control, to) && to[0] >= 224)
                bytes_copy(dst, to, 4);
            KI->m_freem(control);
        }
        if (from != NULL && got <= 65507) {
            guest_view(f->v6, from, src);
            if (frame_begin(w, &o, head + got)) {
                l4 = frame_head(w, h, f->v6, src, dst, P_UDP, 64, 0, 8 + got, head + got <= NAT_VNET_HDR + 14 + 1500);
                bytes_copy(h + l4, (lkl_u8 *)from + 2, 2);
                put16(h + l4 + 2, f->gp);
                put16(h + l4 + 4, 8 + got);
                put16(h + l4 + 6, sum_pseudo(src, dst, f->v6, P_UDP, 8 + got));
                frame_put(&o, h, head);
                for (m = chain; m != NULL; m = MB_NEXT(m))
                    if (MB_LEN(m) != 0)
                        frame_put(&o, MB_DATA(m), MB_LEN(m));
                w->irq |= dev_net_rx_put(&w->rx, head + got);
                STAT(received_bytes, got);
            }
        }
        f->last = w->now;
        f->u.replied = 1;
        if (from != NULL)
            KI->free_soname(from);
        if (chain != NULL)
            KI->m_freem(chain);
    }
    return 1;
}

static void
udp_timer(struct nat_worker *w, struct nat_flow *f)
{
    lkl_u64 keep = !f->u.replied ? NAT_UDP_ONEWAY_NS : f->u.dns ? NAT_UDP_DNS_NS : NAT_UDP_NS;

    if (f->u.mirror)
        f->due = ~0ull;
    else if (f->last + keep <= w->now)
        flow_drop(w, f, 0);
    else
        flow_due(w, f, f->last + keep);
}

/* Join the groups the guest has joined, leave the ones it has left. */
static void
udp_groups(struct nat_flow *f)
{
    lkl_u32 i;

    for (i = 0; i < NAT_GROUPS; i++) {
        lkl_u32 bit = 1u << i;
        int on = LD(&N.group[i].wanted) != 0;
        lkl_u8 mreq[8] = { 0 };

        if (on == ((f->u.joined & bit) != 0))
            continue;
        bytes_copy(mreq, N.group[i].addr, 4);
        if (KI->so_setsockopt(f->so, FB_IPPROTO_IP, on ? FB_IP_ADD_MEMBERSHIP : FB_IP_DROP_MEMBERSHIP, mreq, sizeof(mreq), cur_td()) != 0 && on)
            continue;
        f->u.joined ^= bit;
        if (on)
            __atomic_add_fetch(&N.group[i].users, 1, __ATOMIC_ACQ_REL);
        else
            __atomic_sub_fetch(&N.group[i].users, 1, __ATOMIC_ACQ_REL);
    }
}

static void
groups_sync(struct nat_worker *w)
{
    lkl_u32 b;
    struct nat_flow *f;

    for (b = 0; b < NAT_BUCKETS; b++)
        for (f = flow_at(w->bucket[b]); f != NULL; f = flow_at(f->hash_next))
            if (f->kind == F_UDP && f->u.mirror && !f->v6)
                udp_groups(f);
}

/* The guest has started, or stopped, listening on a datagram port.  0: the host refused the port, ask again later. */
static int
udp_mirror(struct nat_worker *w, lkl_u32 port, int on)
{
    struct nat_flow *f = flow_find(w, F_UDP, 0, N.nic.guest_ip, port, NULL, 0);

    if (on) {
        if (f != NULL && f->u.host_port != port) {       /* it sent something before this arrived, from another port of the host */
            flow_drop(w, f, 0);
            f = NULL;
        }
        if (f == NULL)
            f = udp_flow(w, 0, N.nic.guest_ip, port, 1);
        if (f == NULL)
            return 0;
        if (!f->u.mirror) {
            f->u.mirror = 1;
            (void)sock_setint(f, FB_IPPROTO_IP, FB_IP_RECVDSTADDR, 1);
        }
        f->u.dns = 0;
        udp_groups(f);
        flow_event(f, EV_RCV);
    } else if (f != NULL && f->u.mirror) {
        flow_drop(w, f, 0);
    }
    port_mark(N.have[1], port, on);
    return 1;
}
