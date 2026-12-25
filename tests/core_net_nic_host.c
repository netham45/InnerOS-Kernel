/*
 * core_net_nic_host.c - host test of the frames the guest's virtual router answers itself (core/dev/dev_net_nic.c): DHCP DISCOVER/REQUEST/INFORM/RELEASE, ARP, ICMP echo,
 * IPv6 router and neighbour discovery, malformed and foreign frames; and of the virtio-net card in front of the router (core/dev/dev_net.c): who holds a buffer when.
 * Mock virtio transport and router; the real sources are linked.  The router itself: tests/core_net_nat_host.py.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dev_internal.h"
#include "dev_net_nic.h"
#include "lkl_net.h"
#include "net_nat.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---- mock environment of dev_net.c ---- */
const struct lkl_kimports *dev_ki = (const struct lkl_kimports *)1;
struct lkl_dev_stats dev_stats;
void *dev_alloc(unsigned long n) { return calloc(1, n); }
void dev_free(void *p) { free(p); }
void dev_memset(void *p, int c, unsigned long n) { memset(p, c, n); }
void dev_memcpy(void *d, const void *s, unsigned long n) { memcpy(d, s, n); }
void *lkl_host_hlock_alloc(void) { return calloc(1, 8); }
void lkl_host_hlock_free(void *l) { free(l); }
void lkl_host_hlock_lock(void *l) { (void)l; }
void lkl_host_hlock_unlock(void *l) { (void)l; }
int lkl_host_is_dead(void) { return 0; }
static struct dev_vdev *g_dev;
static int g_completed, g_complete_len[64];
static struct dev_vreq *g_complete_req[64];
int dev_virtio_setup(struct dev_vdev *dev, u32 nq, u32 num) { CHECK(nq == 2 && num == 256); g_dev = dev; return 0; }
void dev_virtio_cleanup(struct dev_vdev *dev) { dev->release(dev); }
void dev_virtio_req_complete(struct dev_vreq *req, u32 len) { g_complete_req[g_completed % 64] = req; g_complete_len[g_completed % 64] = (int)len; g_completed++; }
static int g_irq_here = -1;
void dev_virtio_interrupt(struct dev_vdev *dev, int here) { CHECK(dev == g_dev); g_irq_here = here; }
int dev_virtio_req_complete_all(struct dev_vreq *const *req, u32 n, u32 len)
{
    for (u32 i = 0; i < n; i++) {
        u32 k = len < req[i]->total_len ? len : req[i]->total_len;

        dev_virtio_req_complete(req[i], k);
        len -= k;
    }
    CHECK(len == 0);
    return n == 2;                                                              /* the driver asks for some interrupts only */
}
int lkl_host_wait_ms_teardown(lkl_u32 *word, lkl_u32 val, lkl_u32 ms) { CHECK(!"nobody holds a buffer"); (void)word; (void)val; (void)ms; return 0; }
void lkl_host_wake(const void *word) { (void)word; }

/* the router (core/net/net_nat.c) as the card sees it */
static struct dev_vreq *g_sent;
static int g_rx_ready, g_resets;
void lkl_nat_tx(struct dev_vreq *req) { g_sent = req; }
void lkl_nat_rx_ready(void) { g_rx_ready++; }
void lkl_nat_reset(void) { g_resets++; }

/* ---- frame builders ---- */
static const u8 CMAC[6] = { 0x02, 0x4c, 0x4b, 0x4c, 0x00, 0x01 };
static const u8 GW[4] = { 10, 0, 2, 2 }, GUEST[4] = { 10, 0, 2, 15 };

static void w16(u8 *p, unsigned v) { p[0] = v >> 8; p[1] = v; }
static unsigned r16(const u8 *p) { return (p[0] << 8) | p[1]; }
static unsigned csum_ok(const u8 *p, unsigned n)   /* 0 when the Internet checksum of the n bytes verifies */
{
    unsigned s = 0;
    for (unsigned i = 0; i + 1 < n; i += 2) s += r16(p + i);
    if (n & 1) s += p[n - 1] << 8;
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    return (~s) & 0xffff;
}

static unsigned dhcp_frame(u8 *f, int type, const u8 *want, const u8 *server, const u8 *ciaddr, unsigned flags, const u8 *mac)
{
    memset(f, 0, 400);
    memset(f, 0xff, 6); memcpy(f + 6, mac, 6); w16(f + 12, 0x0800);
    u8 *ip = f + 14, *udp = ip + 20, *b = udp + 8;
    ip[0] = 0x45; ip[8] = 64; ip[9] = 17; memset(ip + 16, 0xff, 4);
    w16(udp, 68); w16(udp + 2, 67);
    b[0] = 1; b[1] = 1; b[2] = 6; b[4] = 0xde; b[5] = 0xad; b[6] = 0xbe; b[7] = 0xef;
    w16(b + 10, flags);
    if (ciaddr) { memcpy(ip + 12, ciaddr, 4); memcpy(b + 12, ciaddr, 4); }
    memcpy(b + 28, mac, 6);
    b[236] = 0x63; b[237] = 0x82; b[238] = 0x53; b[239] = 0x63;
    u8 *o = b + 240; unsigned i = 0;
    o[i++] = 53; o[i++] = 1; o[i++] = type;
    if (want) { o[i++] = 50; o[i++] = 4; memcpy(o + i, want, 4); i += 4; }
    if (server) { o[i++] = 54; o[i++] = 4; memcpy(o + i, server, 4); i += 4; }
    o[i++] = 55; o[i++] = 3; o[i++] = 1; o[i++] = 3; o[i++] = 6;
    o[i++] = 255;
    unsigned ulen = 8 + 240 + i;
    w16(udp + 4, ulen); w16(ip + 2, 20 + ulen);
    return 14 + 20 + ulen;
}

/* find option `code` in a reply DHCP frame; NULL if absent */
static const u8 *opt(const u8 *r, unsigned len, unsigned code, unsigned *l)
{
    const u8 *o = r + 14 + 20 + 8 + 240, *end = r + len;
    while (o < end && *o != 255) {
        if (o[0] == code) { if (l) *l = o[1]; return o + 2; }
        o += 2 + o[1];
    }
    return NULL;
}

static void test_dhcp(const struct lkl_nic_cfg *c)
{
    u8 f[400], r[LKL_NIC_MAX_REPLY];
    unsigned n, l;
    const u8 *p;

    n = dhcp_frame(f, 1, NULL, NULL, NULL, 0, CMAC);
    unsigned rl = lkl_nic_handle(c, f, n, r, sizeof(r));
    CHECK(rl > 14 + 20 + 8 + 240);
    CHECK(!memcmp(r, "\xff\xff\xff\xff\xff\xff", 6));                       /* no ciaddr: broadcast */
    CHECK(!memcmp(r + 6, c->gw_mac, 6));
    CHECK(r16(r + 12) == 0x0800 && csum_ok(r + 14, 20) == 0);
    CHECK(r[14 + 9] == 17 && !memcmp(r + 14 + 12, GW, 4) && !memcmp(r + 14 + 16, "\xff\xff\xff\xff", 4));
    CHECK(r16(r + 14 + 2) == rl - 14);
    CHECK(r16(r + 34) == 67 && r16(r + 36) == 68 && r16(r + 38) == rl - 34);
    const u8 *b = r + 42;
    CHECK(b[0] == 2 && b[1] == 1 && b[2] == 6 && !memcmp(b + 4, "\xde\xad\xbe\xef", 4) && !memcmp(b + 16, GUEST, 4) && !memcmp(b + 28, CMAC, 6));
    CHECK(b[236] == 0x63 && b[239] == 0x63);
    p = opt(r, rl, 53, &l); CHECK(p && l == 1 && *p == 2);                    /* OFFER */
    p = opt(r, rl, 54, &l); CHECK(p && !memcmp(p, GW, 4));
    p = opt(r, rl, 51, &l); CHECK(p && l == 4 && p[0] == 0 && p[1] == 1 && p[2] == 0x51 && p[3] == 0x80);   /* 86400 */
    p = opt(r, rl, 1, &l); CHECK(p && !memcmp(p, "\xff\xff\xff\x00", 4));
    p = opt(r, rl, 3, &l); CHECK(p && !memcmp(p, GW, 4));
    p = opt(r, rl, 6, &l); CHECK(p && l == 8 && !memcmp(p, "\x01\x01\x01\x01\x08\x08\x08\x08", 8));
    p = opt(r, rl, 28, &l); CHECK(p && !memcmp(p, "\x0a\x00\x02\xff", 4));
    p = opt(r, rl, 26, &l); CHECK(p && l == 2 && r16(p) == 1500);
    CHECK(rl <= LKL_NIC_MAX_REPLY && r[rl - 1] == 255);

    n = dhcp_frame(f, 3, GUEST, GW, NULL, 0x8000, CMAC);                   /* REQUEST for the offer, broadcast flag */
    rl = lkl_nic_handle(c, f, n, r, sizeof(r));
    p = opt(r, rl, 53, &l); CHECK(rl && p && *p == 5);                       /* ACK */
    CHECK(!memcmp(r + 42 + 16, GUEST, 4));

    n = dhcp_frame(f, 3, (const u8 *)"\x0a\x00\x02\x63", GW, NULL, 0, CMAC);     /* another address: NAK */
    rl = lkl_nic_handle(c, f, n, r, sizeof(r));
    p = opt(r, rl, 53, &l); CHECK(rl && p && *p == 6);
    CHECK(!memcmp(r + 42 + 16, "\0\0\0\0", 4));
    CHECK(opt(r, rl, 3, NULL) == NULL);

    n = dhcp_frame(f, 3, NULL, NULL, GUEST, 0, CMAC);                      /* renewal: ciaddr, no requested-address: ACK, unicast */
    rl = lkl_nic_handle(c, f, n, r, sizeof(r));
    p = opt(r, rl, 53, &l); CHECK(rl && p && *p == 5);
    CHECK(!memcmp(r, CMAC, 6) && !memcmp(r + 14 + 16, GUEST, 4));

    n = dhcp_frame(f, 3, GUEST, (const u8 *)"\x0a\x00\x02\x09", 0, 0, CMAC);    /* the client chose another server */
    CHECK(lkl_nic_handle(c, f, n, r, sizeof(r)) == 0);

    n = dhcp_frame(f, 8, NULL, NULL, GUEST, 0, CMAC);                      /* INFORM: ACK without a lease or yiaddr */
    rl = lkl_nic_handle(c, f, n, r, sizeof(r));
    p = opt(r, rl, 53, &l); CHECK(rl && p && *p == 5 && opt(r, rl, 51, NULL) == NULL && opt(r, rl, 6, NULL) != NULL);
    CHECK(!memcmp(r + 42 + 12, GUEST, 4) && !memcmp(r + 42 + 16, "\0\0\0\0", 4));

    n = dhcp_frame(f, 7, NULL, NULL, GUEST, 0, CMAC);                      /* RELEASE, DECLINE */
    CHECK(lkl_nic_handle(c, f, n, r, sizeof(r)) == 0);
    n = dhcp_frame(f, 4, GUEST, GW, NULL, 0, CMAC);
    CHECK(lkl_nic_handle(c, f, n, r, sizeof(r)) == 0);

    /* malformed: truncated at every length, bad cookie, wrong ports, option overrun */
    n = dhcp_frame(f, 1, NULL, NULL, NULL, 0, CMAC);
    for (unsigned k = 0; k < n; k++)
        (void)lkl_nic_handle(c, f, k, r, sizeof(r));                          /* must not read past k (ASAN/valgrind-checked by the build) */
    u8 g[400]; memcpy(g, f, n); g[14 + 20 + 8 + 236] = 0; CHECK(lkl_nic_handle(c, g, n, r, sizeof(r)) == 0);
    memcpy(g, f, n); w16(g + 14 + 20 + 2, 80); CHECK(lkl_nic_handle(c, g, n, r, sizeof(r)) == 0);
    memcpy(g, f, n); g[14 + 20 + 8 + 240 + 1] = 200; CHECK(lkl_nic_handle(c, g, n, r, sizeof(r)) == 0);
    CHECK(lkl_nic_handle(c, f, n, r, 100) == 0);                              /* output too small */
}

/* An echo request frame to `dst` with the given ttl and flags/fragment field, `icmp_len` ICMP bytes (>= 8). */
static unsigned echo_frame(u8 *f, const struct lkl_nic_cfg *c, const u8 *dst, unsigned ttl, unsigned fragfield, unsigned icmp_len, unsigned type)
{
    u8 *ip = f + 14, *ic = ip + 20;

    memset(f, 0, 14 + 20 + icmp_len);
    memcpy(f, c->gw_mac, 6); memcpy(f + 6, CMAC, 6); w16(f + 12, 0x0800);
    ip[0] = 0x45; w16(ip + 2, 20 + icmp_len); w16(ip + 6, fragfield); ip[8] = (u8)ttl; ip[9] = 1; memcpy(ip + 12, GUEST, 4); memcpy(ip + 16, dst, 4);
    ic[0] = (u8)type; w16(ic + 4, 0x4242); w16(ic + 6, 9);
    for (unsigned i = 8; i < icmp_len; i++) ic[i] = (u8)i;
    w16(ic + 2, csum_ok(ic, icmp_len));
    return 14 + 20 + icmp_len;
}

static void test_icmp_classify(const struct lkl_nic_cfg *c)
{
    static u8 f[14 + 20 + 1600];
    struct lkl_nic_echo e;
    unsigned n;
    static const u8 far[4] = { 8, 8, 4, 4 };

    n = echo_frame(f, c, far, 64, 0x4000, 56, 8);                              /* DF set, offset 0: whole */
    CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_FORWARD && !memcmp(e.dst, far, 4) && e.icmp_len == 56 && e.ttl == 64);
    n = echo_frame(f, c, far, 2, 0, LKL_NIC_ICMP_MAX, 8);                      /* ttl 2 is the least a router forwards; the largest unfragmented message */
    CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_FORWARD && e.icmp_len == LKL_NIC_ICMP_MAX && e.ttl == 2);
    n = echo_frame(f, c, far, 64, 0, LKL_NIC_ICMP_MAX + 1, 8);                 /* one byte more: only possible as a fragmented packet */
    CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_REFUSE_SIZE);
    n = echo_frame(f, c, far, 1, 0, 56, 8);
    CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_REFUSE_TTL);
    n = echo_frame(f, c, far, 0, 0, 56, 8);
    CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_REFUSE_TTL);
    n = echo_frame(f, c, far, 64, 0x2000, 56, 8);                              /* MF */
    CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_REFUSE_FRAG);
    n = echo_frame(f, c, far, 64, 0x0007, 56, 8);                              /* a later fragment */
    CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_REFUSE_FRAG);
    {
        static const u8 bad[][4] = { { 10, 0, 2, 15 }, { 10, 0, 2, 99 }, { 10, 0, 2, 255 }, { 10, 0, 2, 0 }, { 127, 0, 0, 1 }, { 0, 0, 0, 0 }, { 224, 0, 0, 1 },
                                      { 239, 255, 255, 250 }, { 240, 0, 0, 1 }, { 255, 255, 255, 255 } };

        for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            n = echo_frame(f, c, bad[i], 64, 0x4000, 56, 8);
            CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_REFUSE_DST);
        }
        n = echo_frame(f, c, (const u8 *)"\x0a\x00\x03\x01", 64, 0x4000, 56, 8);       /* 10.0.3.1 is outside the guest's /24 */
        CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_FORWARD);
    }
    n = echo_frame(f, c, far, 64, 0x4000, 56, 0);                              /* an echo REPLY, not a request */
    CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_NONE);
    n = echo_frame(f, c, far, 64, 0x4000, 56, 3);                              /* destination unreachable */
    CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_NONE);
    n = echo_frame(f, c, far, 64, 0x4000, 56, 8);
    f[0] ^= 1;                                                                 /* not addressed to the router's MAC */
    CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_NONE);
    f[0] ^= 1;
    f[14 + 9] = 17;                                                            /* UDP */
    CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_NONE);
    f[14 + 9] = 1;
    f[14] = 0x44;                                                              /* IHL below 5 */
    CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_NONE);
    f[14] = 0x65;                                                              /* version 6 */
    CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_NONE);
    f[14] = 0x45;
    w16(f + 14 + 2, 20 + 4);                                                   /* total length shorter than an ICMP header */
    CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_NONE);
    w16(f + 14 + 2, 20 + 56 + 400);                                            /* total length beyond the frame */
    CHECK(lkl_nic_icmp_classify(c, f, n, &e) == LKL_NIC_ECHO_NONE);
    n = echo_frame(f, c, far, 64, 0x4000, 56, 8);                              /* with IP options (IHL 6): the ICMP message starts after them */
    memmove(f + 14 + 24, f + 14 + 20, 56); memset(f + 14 + 20, 0, 4); f[14] = 0x46; w16(f + 14 + 2, 24 + 56);
    CHECK(lkl_nic_icmp_classify(c, f, n + 4, &e) == LKL_NIC_ECHO_FORWARD && e.icmp == f + 14 + 24 && e.icmp_len == 56 && e.icmp[0] == 8);

    /* the reply frame to the guest */
    {
        u8 ic[64], out[LKL_NIC_MAX_FRAME];
        unsigned fl;

        memset(ic, 0, sizeof(ic)); ic[0] = 0; w16(ic + 4, 0x4242); w16(ic + 6, 9);
        w16(ic + 2, csum_ok(ic, 64));
        fl = lkl_nic_icmp_frame(c, CMAC, far, 51, ic, 64, out, sizeof(out));
        CHECK(fl == 14 + 20 + 64 && !memcmp(out, CMAC, 6) && !memcmp(out + 6, c->gw_mac, 6) && r16(out + 12) == 0x0800);
        CHECK(out[14] == 0x45 && out[14 + 8] == 51 && out[14 + 9] == 1 && r16(out + 14 + 2) == 20 + 64 && !memcmp(out + 14 + 12, far, 4) && !memcmp(out + 14 + 16, GUEST, 4));
        CHECK(csum_ok(out + 14, 20) == 0 && !memcmp(out + 34, ic, 64) && csum_ok(out + 34, 64) == 0);
        CHECK(lkl_nic_icmp_frame(c, CMAC, far, 51, ic, 64, out, 14 + 20 + 63) == 0);          /* output too small */
        CHECK(lkl_nic_icmp_frame(c, CMAC, far, 51, ic, 7, out, sizeof(out)) == 0);            /* shorter than an ICMP header */
        CHECK(lkl_nic_icmp_frame(c, CMAC, far, 51, f, LKL_NIC_ICMP_MAX + 1, out, sizeof(out)) == 0);
        CHECK(lkl_nic_icmp_frame(c, CMAC, far, 51, f, LKL_NIC_ICMP_MAX, out, sizeof(out)) == LKL_NIC_MAX_FRAME);   /* a full frame fits */
    }
}

static void test_arp_icmp(const struct lkl_nic_cfg *c)
{
    u8 f[64], r[LKL_NIC_MAX_REPLY];
    memset(f, 0, sizeof(f));
    memset(f, 0xff, 6); memcpy(f + 6, CMAC, 6); w16(f + 12, 0x0806);
    u8 *a = f + 14; w16(a, 1); w16(a + 2, 0x0800); a[4] = 6; a[5] = 4; w16(a + 6, 1);
    memcpy(a + 8, CMAC, 6); memcpy(a + 14, GUEST, 4); memcpy(a + 24, GW, 4);
    unsigned rl = lkl_nic_handle(c, f, 42, r, sizeof(r));
    CHECK(rl == 42 && !memcmp(r, CMAC, 6) && !memcmp(r + 6, c->gw_mac, 6) && r16(r + 12) == 0x0806 && r16(r + 20) == 2);
    CHECK(!memcmp(r + 22, c->gw_mac, 6) && !memcmp(r + 28, GW, 4) && !memcmp(r + 32, CMAC, 6) && !memcmp(r + 38, GUEST, 4));
    memcpy(a + 24, GUEST, 4);                                                 /* a probe of the guest's own address: unanswered */
    CHECK(lkl_nic_handle(c, f, 42, r, sizeof(r)) == 0);
    memcpy(a + 24, "\x0a\x00\x02\x63", 4);                                    /* someone else */
    CHECK(lkl_nic_handle(c, f, 42, r, sizeof(r)) == 0);
    CHECK(lkl_nic_handle(c, f, 41, r, sizeof(r)) == 0);

    /* ICMP echo to the gateway */
    u8 p[64]; memset(p, 0, sizeof(p));
    memcpy(p, c->gw_mac, 6); memcpy(p + 6, CMAC, 6); w16(p + 12, 0x0800);
    u8 *ip = p + 14; ip[0] = 0x45; w16(ip + 2, 20 + 12); ip[8] = 64; ip[9] = 1; memcpy(ip + 12, GUEST, 4); memcpy(ip + 16, GW, 4);
    u8 *ic = ip + 20; ic[0] = 8; w16(ic + 4, 0x1234); w16(ic + 6, 7); memcpy(ic + 8, "ping", 4);
    w16(ic + 2, csum_ok(ic, 12));
    rl = lkl_nic_handle(c, p, 14 + 32, r, sizeof(r));
    CHECK(rl == 14 + 32 && !memcmp(r, CMAC, 6) && r[14 + 9] == 1 && !memcmp(r + 14 + 12, GW, 4) && !memcmp(r + 14 + 16, GUEST, 4));
    CHECK(csum_ok(r + 14, 20) == 0 && r[34] == 0 && csum_ok(r + 34, 12) == 0 && !memcmp(r + 34 + 8, "ping", 4) && r16(r + 38) == 0x1234);
    memcpy(ip + 16, "\x01\x01\x01\x01", 4);                                   /* echo to another host: the router itself does not answer ... */
    CHECK(lkl_nic_handle(c, p, 14 + 32, r, sizeof(r)) == 0);
    {                                                                         /* ... it is classified for the caller */
        struct lkl_nic_echo e;

        memset(&e, 0, sizeof(e));
        CHECK(lkl_nic_icmp_classify(c, p, 14 + 32, &e) == LKL_NIC_ECHO_FORWARD);
        CHECK(!memcmp(e.dst, "\x01\x01\x01\x01", 4) && e.ttl == 64 && e.icmp_len == 12 && e.icmp == ip + 20 && e.icmp[0] == 8);
        memcpy(ip + 16, GW, 4);                                               /* the gateway's own echo is lkl_nic_handle's, not the proxy's */
        CHECK(lkl_nic_icmp_classify(c, p, 14 + 32, &e) == LKL_NIC_ECHO_NONE);
        memcpy(ip + 16, "\x01\x01\x01\x01", 4);
        for (unsigned k = 0; k < 14 + 32; k++)                                  /* truncated at every length: never forwards, never reads past k (ASAN) */
            CHECK(lkl_nic_icmp_classify(c, p, k, &e) != LKL_NIC_ECHO_FORWARD || k == 14 + 32);
    }
    test_icmp_classify(c);
    /* IPv6 / junk */
    w16(p + 12, 0x86dd); CHECK(lkl_nic_handle(c, p, 14 + 32, r, sizeof(r)) == 0);
    CHECK(lkl_nic_handle(c, p, 5, r, sizeof(r)) == 0);
}

/* ---- the device: queues ---- */
static struct dev_vreq *mk_req(int n_buf, const unsigned *lens, int write, unsigned char **mem_out)
{
    struct dev_vreq *req = calloc(1, sizeof(*req));
    for (int i = 0; i < n_buf; i++) {
        mem_out[i] = calloc(1, lens[i]);
        req->buf[i].iov_base = mem_out[i];
        req->buf[i].iov_len = lens[i];
        req->buf_write[i] = write;
        req->total_len += lens[i];
    }
    req->buf_count = n_buf;
    return req;
}

static struct dev_vreq *post(struct dev_vdev *d, unsigned bytes)
{
    unsigned char *mem[1];
    struct dev_vreq *req = mk_req(1, &bytes, 1, mem);

    CHECK(d->ops->enqueue(d, 0, req) == 0);
    return req;
}

static void test_device(void)
{
    CHECK(lkl_dev_net_add() == 0 && g_dev != NULL);
    CHECK(lkl_dev_net_add() != 0);                                              /* one card */
    struct dev_vdev *d = g_dev;
    CHECK(d->device_id == DEV_VIRTIO_ID_NET && d->async == 1);
    CHECK(!memcmp(dev_net_mac(), CMAC, 6));

    /* a driver without checksum offload and mergeable buffers cannot take what the router sends */
    d->driver_features = d->device_features;
    CHECK(d->ops->check_features(d) == 0);
    d->driver_features = d->device_features & ~(1ull << 1);
    CHECK(d->ops->check_features(d) != 0);
    d->driver_features = d->device_features & ~(1ull << 15);
    CHECK(d->ops->check_features(d) != 0);
    d->driver_features = d->device_features | 1ull << 16;
    CHECK(d->ops->check_features(d) != 0);

    /* a transmitted frame is the router's until it says so */
    unsigned txl = 12 + 60;
    unsigned char *txm[1];
    struct dev_vreq *tx = mk_req(1, &txl, 0, txm);
    CHECK(d->ops->enqueue(d, 1, tx) == 0 && g_sent == tx && g_completed == 0);
    CHECK(dev_net_tx_done(tx) == 0);
    CHECK(g_completed == 1 && g_complete_req[0] == tx && g_complete_len[0] == 0);

    /* a received frame takes as many buffers as it needs, or none */
    struct nat_rx rx;
    CHECK(dev_net_rx_get(&rx, 100) == 0 && rx.n == 0 && !dev_net_rx_have(1));
    for (int i = 0; i < 3; i++)
        post(d, 1536);
    CHECK(g_rx_ready == 3 && g_completed == 1);
    CHECK(dev_net_rx_have(3 * 1536) && !dev_net_rx_have(3 * 1536 + 1));
    CHECK(dev_net_rx_get(&rx, 3 * 1536 + 1) == 0 && rx.n == 0 && dev_net_rx_have(3 * 1536));
    CHECK(dev_net_rx_get(&rx, 1537) == 1 && rx.n == 2 && rx.req[0] != rx.req[1]);
    CHECK(dev_net_rx_have(1536) && !dev_net_rx_have(1537));                     /* the third is still there for another worker */
    CHECK(dev_net_rx_put(&rx, 1537) != 0 && g_irq_here == -1);                  /* whoever filled it says when */
    dev_net_irq(1);
    CHECK(g_irq_here == 1);
    CHECK(g_completed == 3 && g_complete_len[1] == 1536 && g_complete_len[2] == 1);
    CHECK(dev_net_rx_get(&rx, 1536) == 1 && rx.n == 1);
    dev_net_rx_put(&rx, 1536);

    /* buffers so small that one frame would need more of them than a frame may have: refused, and all are there afterwards */
    for (unsigned i = 0; i < NAT_RX_BUFS + 1; i++)
        post(d, 64);
    CHECK(dev_net_rx_get(&rx, 64 * (NAT_RX_BUFS + 1)) == 0 && rx.n == 0);
    CHECK(dev_net_rx_have(64 * (NAT_RX_BUFS + 1)));
    CHECK(dev_net_rx_get(&rx, 64 * NAT_RX_BUFS) == 1 && rx.n == NAT_RX_BUFS);
    dev_net_rx_put(&rx, 64 * NAT_RX_BUFS);

    /* the driver starts over: its buffers are void, and the router hears of it */
    int before = g_completed;
    d->ops->reset(d);
    CHECK(g_resets == 1 && !dev_net_rx_have(1) && dev_net_rx_get(&rx, 1) == 0 && g_completed == before);
    post(d, 1536);
    CHECK(dev_net_rx_get(&rx, 1000) == 1);
    dev_net_rx_put(&rx, 1000);

    dev_net_fini();
    CHECK(lkl_dev_net_add() == 0);                                              /* the next BOOT */
    dev_net_fini();
}

/* An IPv6 frame: ICMPv6 from `src` to `dst` with a checksum. */
static unsigned icmp6_frame(u8 *f, const u8 *src, const u8 *dst, const u8 *msg, unsigned n)
{
    u8 ph[40 + 128];

    memset(f, 0, 14 + 40 + n);
    f[0] = f[1] = 0x33; f[5] = 2; memcpy(f + 6, CMAC, 6); w16(f + 12, 0x86dd);
    f[14] = 0x60; w16(f + 18, n); f[20] = 58; f[21] = 255; memcpy(f + 22, src, 16); memcpy(f + 38, dst, 16);
    memcpy(f + 54, msg, n);
    memcpy(ph, src, 16); memcpy(ph + 16, dst, 16); memset(ph + 32, 0, 8); w16(ph + 34, n); ph[39] = 58; memcpy(ph + 40, msg, n);
    w16(f + 56, csum_ok(ph, 40 + n));
    return 54 + n;
}

static unsigned csum6_ok(const u8 *f, unsigned len)
{
    u8 ph[40 + 400];
    unsigned n = len - 54;

    memcpy(ph, f + 22, 32); memset(ph + 32, 0, 8); w16(ph + 34, n); ph[39] = 58; memcpy(ph + 40, f + 54, n);
    return csum_ok(ph, 40 + n);
}

static void test_ipv6(struct lkl_nic_cfg c)
{
    static const u8 self[16] = { 0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 9 }, routers[16] = { 0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2 };
    u8 f[256], r[LKL_NIC_MAX_REPLY], rs[8] = { 133 }, ns[24] = { 135 }, group[16];
    unsigned n = icmp6_frame(f, self, routers, rs, 8), l;

    c.v6_up = 0;
    CHECK(lkl_nic_handle(&c, f, n, r, sizeof(r)) == 0);                       /* the host has no IPv6: the guest is not told of a router */
    c.v6_up = 1;
    l = lkl_nic_handle(&c, f, n, r, sizeof(r));
    CHECK(l > 54 + 16 && r16(r + 12) == 0x86dd && r[54] == 134 && !memcmp(r + 22, c.gw6_link, 16) && r[21] == 255 && csum6_ok(r, l) == 0);
    CHECK(r16(r + 60) == LKL_NIC_RA_LIFETIME);
    memcpy(ns + 8, c.gw6, 16);                                                 /* who has the router's address? */
    memcpy(group, "\xff\x02\0\0\0\0\0\0\0\0\0\x01\xff", 13); memcpy(group + 13, c.gw6 + 13, 3);
    n = icmp6_frame(f, self, group, ns, 24);
    l = lkl_nic_handle(&c, f, n, r, sizeof(r));
    CHECK(l && r[54] == 136 && !memcmp(r + 62, c.gw6, 16) && !memcmp(r + 38, self, 16) && csum6_ok(r, l) == 0);
    ns[23] ^= 1;                                                               /* somebody else's: silence, or the guest finds a duplicate */
    n = icmp6_frame(f, self, group, ns, 24);
    CHECK(lkl_nic_handle(&c, f, n, r, sizeof(r)) == 0);
    for (unsigned k = 0; k < n; k++)
        (void)lkl_nic_handle(&c, f, k, r, sizeof(r));                         /* must not read past k */
    l = lkl_nic_advertise(&c, 0, r, sizeof(r));
    CHECK(l && r[54] == 134 && r16(r + 60) == 0 && csum6_ok(r, l) == 0);      /* the host's IPv6 is gone */
}

int main(void)
{
    struct lkl_nic_cfg c, c2;
    lkl_nic_cfg_default(&c, NULL);
    CHECK(!memcmp(c.guest_ip, GUEST, 4) && !memcmp(c.gw_ip, GW, 4));
    lkl_nic_cfg_default(&c2, (const u8 *)"\xc0\xa8\x01\x07");
    CHECK(!memcmp(c2.guest_ip, "\xc0\xa8\x01\x07", 4));
    lkl_nic_cfg_default(&c2, (const u8 *)"\0\0\0\0");
    CHECK(!memcmp(c2.guest_ip, GUEST, 4));
    test_dhcp(&c);
    test_arp_icmp(&c);
    test_device();
    test_ipv6(c);
    printf("core_net_nic_host: %d checks, %d failures\n", checks, fails);
    return fails != 0;
}
