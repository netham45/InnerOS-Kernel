/* dev_net_nic.c - see dev_net_nic.h. */
#include "dev_net_nic.h"
#include "lkl_net.h"

#define ETH_LEN 14
#define ETH_ARP 0x0806
#define ETH_IP4 0x0800
#define IP_UDP 17
#define IP_ICMP 1
#define ETH_IP6 0x86dd
#define IP_ICMP6 58
#define DHCP_FIXED 236          /* op .. file */
#define DHCP_COOKIE 0x63825363u

static lkl_u16 rd16(const lkl_u8 *p) { return (lkl_u16)((p[0] << 8) | p[1]); }
static lkl_u32 rd32(const lkl_u8 *p) { return ((lkl_u32)p[0] << 24) | ((lkl_u32)p[1] << 16) | ((lkl_u32)p[2] << 8) | p[3]; }
static void wr16(lkl_u8 *p, lkl_u32 v) { p[0] = (lkl_u8)(v >> 8); p[1] = (lkl_u8)v; }
static void wr32(lkl_u8 *p, lkl_u32 v) { p[0] = (lkl_u8)(v >> 24); p[1] = (lkl_u8)(v >> 16); p[2] = (lkl_u8)(v >> 8); p[3] = (lkl_u8)v; }
static void cp(lkl_u8 *d, const lkl_u8 *s, lkl_u32 n) { while (n--) *d++ = *s++; }
static void zero(lkl_u8 *d, lkl_u32 n) { while (n--) *d++ = 0; }
static int eq(const lkl_u8 *a, const lkl_u8 *b, lkl_u32 n) { while (n--) if (*a++ != *b++) return 0; return 1; }
static int is_zero(const lkl_u8 *a, lkl_u32 n) { while (n--) if (*a++) return 0; return 1; }

/* Internet checksum of n bytes, folded (not inverted). */
static lkl_u32 csum(const lkl_u8 *p, lkl_u32 n, lkl_u32 sum)
{
    while (n > 1) {
        sum += rd16(p);
        p += 2;
        n -= 2;
    }
    if (n)
        sum += (lkl_u32)p[0] << 8;
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return sum;
}

void lkl_nic_cfg_default(struct lkl_nic_cfg *c, const lkl_u8 *guest_ip)
{
    static const lkl_u8 mac[6] = { 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02 };

    zero((lkl_u8 *)c, sizeof(*c));
    c->guest_ip[0] = 10; c->guest_ip[1] = 0; c->guest_ip[2] = 2; c->guest_ip[3] = 15;
    if (guest_ip != 0 && !is_zero(guest_ip, 4))
        cp(c->guest_ip, guest_ip, 4);
    c->gw_ip[0] = 10; c->gw_ip[1] = 0; c->gw_ip[2] = 2; c->gw_ip[3] = 2;
    c->mask[0] = 255; c->mask[1] = 255; c->mask[2] = 255; c->mask[3] = 0;
    c->dns[0][0] = 1; c->dns[0][1] = 1; c->dns[0][2] = 1; c->dns[0][3] = 1;
    c->dns[1][0] = 8; c->dns[1][1] = 8; c->dns[1][2] = 8; c->dns[1][3] = 8;
    cp(c->gw_mac, mac, 6);
    c->lease_s = 86400;
    c->net6[0] = 0xfd; c->net6[1] = 0x4c; c->net6[2] = 0x4b; c->net6[3] = 0x4c; c->net6[7] = 2;
    cp(c->gw6, c->net6, 16);
    c->gw6[15] = 2;
    c->gw6_link[0] = 0xfe; c->gw6_link[1] = 0x80;
    c->gw6_link[8] = mac[0] ^ 2; c->gw6_link[9] = mac[1]; c->gw6_link[10] = mac[2]; c->gw6_link[11] = 0xff;
    c->gw6_link[12] = 0xfe; c->gw6_link[13] = mac[3]; c->gw6_link[14] = mac[4]; c->gw6_link[15] = mac[5];
}

/* ---- ARP ---- */

static lkl_u32 arp_reply(const struct lkl_nic_cfg *c, const lkl_u8 *f, lkl_u32 len, lkl_u8 *out)
{
    const lkl_u8 *a = f + ETH_LEN;

    if (len < ETH_LEN + 28 || rd16(a) != 1 || rd16(a + 2) != ETH_IP4 || a[4] != 6 || a[5] != 4 || rd16(a + 6) != 1)
        return 0;
    if (!eq(a + 24, c->gw_ip, 4) &&
        !(c->loopback_arp && eq(a + 24, c->gw_ip, 3) && (a[27] == LKL_NET_LOOPBACK4_HOST || a[27] == LKL_NET_LOOPBACK6_HOST)))
        return 0;                       /* only the gateway answers: the guest's own address (probes, announcements) must stay unanswered */
    cp(out, a + 8, 6);                  /* dst = requester */
    cp(out + 6, c->gw_mac, 6);
    wr16(out + 12, ETH_ARP);
    wr16(out + 14, 1); wr16(out + 16, ETH_IP4); out[18] = 6; out[19] = 4; wr16(out + 20, 2);
    cp(out + 22, c->gw_mac, 6);
    cp(out + 28, a + 24, 4);
    cp(out + 32, a + 8, 6);
    cp(out + 38, a + 14, 4);
    return ETH_LEN + 28;
}

/* ---- IPv4 helpers ---- */

/* Writes the Ethernet + IPv4 header of a reply carrying `payload_len` bytes of protocol `proto`; returns the offset of the payload. */
static lkl_u32 ip_header(lkl_u8 *out, const lkl_u8 *dst_mac, const lkl_u8 *src_mac, const lkl_u8 *src_ip, const lkl_u8 *dst_ip, lkl_u32 proto, lkl_u32 payload_len)
{
    lkl_u8 *ip = out + ETH_LEN;
    lkl_u32 total = 20 + payload_len;

    cp(out, dst_mac, 6);
    cp(out + 6, src_mac, 6);
    wr16(out + 12, ETH_IP4);
    ip[0] = 0x45; ip[1] = 0;
    wr16(ip + 2, total);
    wr16(ip + 4, 0);
    wr16(ip + 6, 0x4000);               /* DF */
    ip[8] = 64; ip[9] = (lkl_u8)proto;
    wr16(ip + 10, 0);
    cp(ip + 12, src_ip, 4);
    cp(ip + 16, dst_ip, 4);
    wr16(ip + 10, (~csum(ip, 20, 0)) & 0xffff);
    return ETH_LEN + 20;
}

static lkl_u32 icmp_reply(const struct lkl_nic_cfg *c, const lkl_u8 *f, lkl_u32 len, lkl_u8 *out, lkl_u32 cap)
{
    const lkl_u8 *ip = f + ETH_LEN;
    lkl_u32 ihl = (ip[0] & 15) * 4u, tot = rd16(ip + 2), n, off;

    if (tot < ihl + 8 || tot > len - ETH_LEN || ip[ihl] != 8 || ip[ihl + 1] != 0 || !eq(ip + 16, c->gw_ip, 4))
        return 0;
    n = tot - ihl;
    if (ETH_LEN + 20 + n > cap)
        return 0;
    off = ip_header(out, f + 6, c->gw_mac, c->gw_ip, ip + 12, IP_ICMP, n);
    cp(out + off, ip + ihl, n);
    out[off] = 0;                       /* echo reply */
    wr16(out + off + 2, 0);
    wr16(out + off + 2, (~csum(out + off, n, 0)) & 0xffff);
    return off + n;
}

/* ---- IPv6: neighbour discovery and router advertisements ---- */

static const lkl_u8 all_nodes[16] = { [0] = 0xff, [1] = 0x02, [15] = 1 };

/* Ethernet + IPv6 header and checksum around the n-byte ICMPv6 message already at out + 54. */
static lkl_u32 icmp6_frame(const struct lkl_nic_cfg *c, const lkl_u8 *dst_mac, const lkl_u8 *src, const lkl_u8 *dst, lkl_u32 n, lkl_u8 *out)
{
    lkl_u8 *ip = out + ETH_LEN, *m = ip + 40;

    cp(out, dst_mac, 6);
    cp(out + 6, c->gw_mac, 6);
    wr16(out + 12, ETH_IP6);
    zero(ip, 8);
    ip[0] = 0x60;
    wr16(ip + 4, n);
    ip[6] = IP_ICMP6;
    ip[7] = 255;
    cp(ip + 8, src, 16);
    cp(ip + 24, dst, 16);
    wr16(m + 2, 0);
    wr16(m + 2, (~csum(m, n, csum(ip + 8, 32, n + IP_ICMP6))) & 0xffff);
    return ETH_LEN + 40 + n;
}

lkl_u32 lkl_nic_advertise(const struct lkl_nic_cfg *c, lkl_u32 lifetime, lkl_u8 *out, lkl_u32 cap)
{
    static const lkl_u8 mac[6] = { 0x33, 0x33, 0, 0, 0, 1 };
    lkl_u8 *m = out + ETH_LEN + 40;

    if (cap < ETH_LEN + 40 + 56)
        return 0;
    zero(m, 56);
    m[0] = 134;                         /* router advertisement */
    m[4] = 64;                          /* hop limit; no DHCPv6 */
    wr16(m + 6, lifetime);
    m[16] = 1; m[17] = 1;               /* source link-layer address */
    cp(m + 18, c->gw_mac, 6);
    m[24] = 3; m[25] = 4; m[26] = 64; m[27] = 0xc0;     /* prefix: on-link, addresses may be made from it */
    wr32(m + 28, lifetime);
    wr32(m + 32, lifetime);
    cp(m + 40, c->net6, 16);
    return icmp6_frame(c, mac, c->gw6_link, all_nodes, 56, out);
}

static lkl_u32 icmp6_reply(const struct lkl_nic_cfg *c, const lkl_u8 *f, lkl_u32 len, lkl_u8 *out, lkl_u32 cap)
{
    const lkl_u8 *ip = f + ETH_LEN, *m = ip + 40;
    lkl_u32 n = rd16(ip + 4);
    lkl_u8 *r = out + ETH_LEN + 40;

    if (!c->v6_up || n < 8 || n > len - ETH_LEN - 40 || m[1] != 0)
        return 0;
    if (m[0] == 133)
        return lkl_nic_advertise(c, LKL_NIC_RA_LIFETIME, out, cap);
    if (m[0] == 135 && n >= 24 && !is_zero(ip + 8, 16) && (eq(m + 8, c->gw6, 16) || eq(m + 8, c->gw6_link, 16))) {
        zero(r, 32);
        r[0] = 136;
        r[4] = 0xe0;                    /* a router, asked for, override */
        cp(r + 8, m + 8, 16);
        r[24] = 2; r[25] = 1;
        cp(r + 26, c->gw_mac, 6);
        return icmp6_frame(c, f + 6, m + 8, ip + 8, 32, out);
    }
    if (m[0] == 128 && (eq(ip + 24, c->gw6, 16) || eq(ip + 24, c->gw6_link, 16)) && ETH_LEN + 40 + n <= cap) {
        cp(r, m, n);
        r[0] = 129;                     /* echo reply */
        return icmp6_frame(c, f + 6, ip + 24, ip + 8, n, out);
    }
    return 0;
}

/* ---- ICMP echo to other hosts (see dev_net_nic.h) ---- */

/* An address no echo is sent to: 0/8, loopback, anything inside the guest's subnet (the guest itself, the gateway answers for itself), multicast and class E (which includes the limited broadcast). */
static int fwd_refused_dst(const struct lkl_nic_cfg *c, const lkl_u8 *d)
{
    lkl_u32 i;
    int same = 1;

    if (d[0] == 0 || d[0] == 127 || d[0] >= 224)
        return 1;
    for (i = 0; i < 4; i++)
        if ((d[i] & c->mask[i]) != (c->guest_ip[i] & c->mask[i]))
            same = 0;
    return same;
}

int lkl_nic_icmp_classify(const struct lkl_nic_cfg *c, const lkl_u8 *f, lkl_u32 len, struct lkl_nic_echo *e)
{
    const lkl_u8 *ip;
    lkl_u32 ihl, tot, n;

    if (len < ETH_LEN + 20 || rd16(f + 12) != ETH_IP4 || !eq(f, c->gw_mac, 6))
        return LKL_NIC_ECHO_NONE;
    ip = f + ETH_LEN;
    if ((ip[0] >> 4) != 4 || ip[9] != IP_ICMP || eq(ip + 16, c->gw_ip, 4))
        return LKL_NIC_ECHO_NONE;
    ihl = (ip[0] & 15) * 4u;
    tot = rd16(ip + 2);
    if (ihl < 20 || tot < ihl + 8 || tot > len - ETH_LEN)
        return LKL_NIC_ECHO_NONE;                       /* malformed: not an echo we can name (the guest's stack does not emit these) */
    if (ip[ihl] != 8 || ip[ihl + 1] != 0)
        return LKL_NIC_ECHO_NONE;                       /* not an echo request */
    if ((rd16(ip + 6) & 0x3fff) != 0)
        return LKL_NIC_ECHO_REFUSE_FRAG;
    n = tot - ihl;
    if (n > LKL_NIC_ICMP_MAX)
        return LKL_NIC_ECHO_REFUSE_SIZE;
    if (fwd_refused_dst(c, ip + 16))
        return LKL_NIC_ECHO_REFUSE_DST;
    if (ip[8] <= 1)
        return LKL_NIC_ECHO_REFUSE_TTL;
    cp(e->dst, ip + 16, 4);
    e->ttl = ip[8];
    e->icmp = ip + ihl;
    e->icmp_len = n;
    return LKL_NIC_ECHO_FORWARD;
}

lkl_u32 lkl_nic_icmp_frame(const struct lkl_nic_cfg *c, const lkl_u8 *guest_mac, const lkl_u8 *src_ip, lkl_u8 ttl, const lkl_u8 *icmp, lkl_u32 n, lkl_u8 *out, lkl_u32 cap)
{
    lkl_u32 off;
    lkl_u8 *ip = out + ETH_LEN;

    if (n > LKL_NIC_ICMP_MAX || n < 8 || cap < ETH_LEN + 20 + n)
        return 0;
    off = ip_header(out, guest_mac, c->gw_mac, src_ip, c->guest_ip, IP_ICMP, n);
    ip[8] = ttl;                                        /* the host's remaining TTL: the checksum follows */
    wr16(ip + 10, 0);
    wr16(ip + 10, (~csum(ip, 20, 0)) & 0xffff);
    cp(out + off, icmp, n);
    return off + n;
}

/* ---- DHCP ---- */

enum { D_DISCOVER = 1, D_OFFER = 2, D_REQUEST = 3, D_DECLINE = 4, D_ACK = 5, D_NAK = 6, D_RELEASE = 7, D_INFORM = 8 };

static lkl_u32 dhcp_reply(const struct lkl_nic_cfg *c, const lkl_u8 *f, lkl_u32 len, lkl_u8 *out, lkl_u32 cap)
{
    const lkl_u8 *ip = f + ETH_LEN, *udp, *b, *o, *end;
    lkl_u32 ihl = (ip[0] & 15) * 4u, ulen, type = 0, reply, optlen, i, k, off;
    lkl_u8 opt[64];
    const lkl_u8 *want_ip = 0, *server_id = 0;
    lkl_u8 *p;
    int bcast;

    if (ETH_LEN + ihl + 8 > len)
        return 0;
    udp = ip + ihl;
    ulen = rd16(udp + 4);
    if (rd16(udp) != 68 || rd16(udp + 2) != 67 || ulen < 8 + DHCP_FIXED + 4 || ETH_LEN + ihl + ulen > len)
        return 0;
    b = udp + 8;
    if (b[0] != 1 || b[1] != 1 || b[2] != 6 || rd32(b + DHCP_FIXED) != DHCP_COOKIE)
        return 0;
    o = b + DHCP_FIXED + 4;
    end = udp + ulen;
    while (o < end && *o != 255) {
        lkl_u32 code = o[0], l;

        if (code == 0) {
            o++;
            continue;
        }
        if (o + 2 > end || o + 2 + o[1] > end)
            return 0;
        l = o[1];
        if (code == 53 && l == 1)
            type = o[2];
        else if (code == 50 && l == 4)
            want_ip = o + 2;
        else if (code == 54 && l == 4)
            server_id = o + 2;
        o += 2 + l;
    }
    if (type == D_DISCOVER)
        reply = D_OFFER;
    else if (type == D_INFORM)
        reply = D_ACK;
    else if (type == D_REQUEST) {
        if (server_id != 0 && !eq(server_id, c->gw_ip, 4))
            return 0;                   /* the client picked another server */
        {
            const lkl_u8 *asked = want_ip != 0 ? want_ip : b + 12;     /* requested-address option, else ciaddr (renewal) */

            reply = eq(asked, c->guest_ip, 4) ? D_ACK : D_NAK;
        }
    } else
        return 0;                       /* RELEASE, DECLINE, unknown */

    /* options first: their length sizes the reply */
    i = 0;
    opt[i++] = 53; opt[i++] = 1; opt[i++] = (lkl_u8)reply;
    opt[i++] = 54; opt[i++] = 4; cp(opt + i, c->gw_ip, 4); i += 4;
    if (reply != D_NAK) {
        if (type != D_INFORM) {
            opt[i++] = 51; opt[i++] = 4; wr32(opt + i, c->lease_s); i += 4;
            opt[i++] = 58; opt[i++] = 4; wr32(opt + i, c->lease_s / 2); i += 4;
            opt[i++] = 59; opt[i++] = 4; wr32(opt + i, c->lease_s / 8 * 7); i += 4;
        }
        opt[i++] = 1; opt[i++] = 4; cp(opt + i, c->mask, 4); i += 4;
        opt[i++] = 3; opt[i++] = 4; cp(opt + i, c->gw_ip, 4); i += 4;
        opt[i++] = 6; opt[i++] = 8; cp(opt + i, c->dns[0], 4); cp(opt + i + 4, c->dns[1], 4); i += 8;
        if (type != D_INFORM) {
            opt[i++] = 28; opt[i++] = 4;
            for (k = 0; k < 4; k++)
                opt[i + k] = (lkl_u8)(c->guest_ip[k] | (lkl_u8)~c->mask[k]);
            i += 4;
            opt[i++] = 26; opt[i++] = 2; wr16(opt + i, 1500); i += 2;
        }
    }
    opt[i++] = 255;
    optlen = i;
    if (ETH_LEN + 20 + 8 + DHCP_FIXED + 4 + optlen > cap)
        return 0;
    bcast = (rd16(b + 10) & 0x8000) != 0 || is_zero(b + 12, 4);
    off = ip_header(out, bcast ? (const lkl_u8 *)"\xff\xff\xff\xff\xff\xff" : b + 28, c->gw_mac, c->gw_ip,
                    bcast ? (const lkl_u8 *)"\xff\xff\xff\xff" : b + 12, IP_UDP, 8 + DHCP_FIXED + 4 + optlen);
    p = out + off;
    wr16(p, 67); wr16(p + 2, 68); wr16(p + 4, 8 + DHCP_FIXED + 4 + optlen); wr16(p + 6, 0);     /* UDP checksum 0: absent (legal for IPv4) */
    p += 8;
    zero(p, DHCP_FIXED);
    p[0] = 2; p[1] = 1; p[2] = 6; p[3] = 0;
    cp(p + 4, b + 4, 4);                /* xid */
    cp(p + 10, b + 10, 2);              /* flags */
    if (type == D_INFORM)
        cp(p + 12, b + 12, 4);          /* ciaddr echoed, no yiaddr */
    else if (reply != D_NAK)
        cp(p + 16, c->guest_ip, 4);     /* yiaddr */
    if (reply != D_NAK)
        cp(p + 20, c->gw_ip, 4);        /* siaddr */
    cp(p + 28, b + 28, 16);             /* chaddr */
    wr32(p + DHCP_FIXED, DHCP_COOKIE);
    cp(p + DHCP_FIXED + 4, opt, optlen);
    return off + 8 + DHCP_FIXED + 4 + optlen;
}

/* ---- entry ---- */

lkl_u32 lkl_nic_handle(const struct lkl_nic_cfg *c, const lkl_u8 *f, lkl_u32 len, lkl_u8 *out, lkl_u32 cap)
{
    lkl_u32 type;

    if (len < ETH_LEN || cap < LKL_NIC_MAX_REPLY)
        return 0;
    type = rd16(f + 12);
    if (type == ETH_ARP)
        return arp_reply(c, f, len, out);
    if (type == ETH_IP4 && len >= ETH_LEN + 20 && (f[ETH_LEN] >> 4) == 4 && (f[ETH_LEN] & 15) >= 5) {
        const lkl_u8 *ip = f + ETH_LEN;

        if (ip[9] == IP_UDP)
            return dhcp_reply(c, f, len, out, cap);
        if (ip[9] == IP_ICMP)
            return icmp_reply(c, f, len, out, cap);
    }
    if (type == ETH_IP6 && len >= ETH_LEN + 48 && (f[ETH_LEN] >> 4) == 6 && f[ETH_LEN + 6] == IP_ICMP6)
        return icmp6_reply(c, f, len, out, cap);
    return 0;
}
