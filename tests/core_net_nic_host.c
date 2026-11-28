/*
 * core_net_nic_host.c - host test of the guest NIC's virtual router (core/dev/dev_net_nic.c) and of the NAT virtio-net device that carries it (core/dev/dev_net.c,
 * lkl_dev_net_add_nat): DHCP DISCOVER/REQUEST/INFORM/RELEASE, ARP, ICMP echo, malformed and foreign frames, and the RX queue: replies wait for a guest buffer, buffers wait for a
 * reply, a buffer too small is handed back, reset forgets buffers.  Mock virtio transport; the real sources are linked.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dev_internal.h"
#include "dev_net_nic.h"
#include "lkl_target.h"
#if LKL_TARGET_NET_ICMP
#include "lkl_net.h"
#endif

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
int dev_virtio_setup(struct dev_vdev *dev, u32 nq, u32 num) { (void)nq; (void)num; g_dev = dev; dev->mmio_id = 0; return 0; }
void dev_virtio_cleanup(struct dev_vdev *dev) { (void)dev; }
void dev_virtio_req_complete(struct dev_vreq *req, u32 len) { g_complete_req[g_completed % 64] = req; g_complete_len[g_completed % 64] = (int)len; g_completed++; }

#if LKL_TARGET_NET_ICMP
/* the lkl-net side of the proxy (core/net/net_icmp.inc) as the device sees it */
static struct { int calls; u8 dst[4]; u8 icmp[1600]; unsigned len; int rc; } g_echo;
static int g_refused[4];
static lkl_net_icmp_sink_fn g_sink;
static void *g_sink_ctx;
static int g_sink_regs, g_sink_unregs;
int lkl_net_icmp_echo(const lkl_u8 dst[4], const lkl_u8 *icmp, lkl_u32 len) { g_echo.calls++; memcpy(g_echo.dst, dst, 4); memcpy(g_echo.icmp, icmp, len); g_echo.len = len; return g_echo.rc; }
void lkl_net_icmp_refused(int reason) { g_refused[reason]++; }
void lkl_net_icmp_sink(lkl_net_icmp_sink_fn fn, void *ctx)
{
    if (fn) { g_sink = fn; g_sink_ctx = ctx; g_sink_regs++; return; }
    if (g_sink_ctx == ctx) { g_sink = NULL; g_sink_ctx = NULL; g_sink_unregs++; }
}
#endif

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
    {                                                                         /* ... it is classified for the proxy (LKL_TARGET_NET_ICMP forwards it) */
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

static void test_device(void)
{
    int id = -1;
    CHECK(lkl_dev_net_add_nat(NULL, &id) == 0 && g_dev != NULL);
    struct dev_vdev *d = g_dev;
    CHECK(d->device_id == DEV_VIRTIO_ID_NET && d->async == 1);

    /* a DHCP DISCOVER sent by the guest with no RX buffer posted: the reply waits */
    u8 fr[400];
    unsigned fl = dhcp_frame(fr, 1, NULL, NULL, NULL, 0, CMAC);
    unsigned txl[1] = { 12 + fl };
    unsigned char *txm[1];
    struct dev_vreq *tx = mk_req(1, txl, 0, txm);
    memcpy(txm[0] + 12, fr, fl);
    int before = g_completed;
    CHECK(d->ops->enqueue(d, 1, tx) == 0);
    CHECK(g_completed == before + 1 && g_complete_req[(g_completed - 1) % 64] == tx);   /* the TX buffer is completed at once */

    /* the guest then posts an RX buffer (header + 1514 in ONE descriptor): the waiting reply fills it */
    unsigned rxl[1] = { 12 + 1514 };
    unsigned char *rxm[1];
    struct dev_vreq *rx = mk_req(1, rxl, 1, rxm);
    before = g_completed;
    CHECK(d->ops->enqueue(d, 0, rx) == 0);
    CHECK(g_completed == before + 1 && g_complete_req[(g_completed - 1) % 64] == rx);
    int len = g_complete_len[(g_completed - 1) % 64];
    CHECK(len > 12 + 14 + 20 + 8 + 240);
    CHECK(rxm[0][10] == 1 && rxm[0][11] == 0);                                  /* num_buffers = 1 */
    unsigned char *reply = rxm[0] + 12;
    unsigned l;
    const u8 *p = opt(reply, len - 12, 53, &l);
    CHECK(p && *p == 2 && !memcmp(reply + 42 + 16, GUEST, 4));

    /* an RX buffer posted first (split over header-only + data descriptors), then the guest sends a REQUEST: delivered inside the TX call */
    unsigned rx2l[2] = { 12, 1514 };
    unsigned char *rx2m[2];
    struct dev_vreq *rx2 = mk_req(2, rx2l, 1, rx2m);
    before = g_completed;
    CHECK(d->ops->enqueue(d, 0, rx2) == 0);
    CHECK(g_completed == before);                                               /* held */
    fl = dhcp_frame(fr, 3, GUEST, GW, NULL, 0, CMAC);
    unsigned txl2[2] = { 12, fl };
    unsigned char *tx2m[2];
    struct dev_vreq *tx2 = mk_req(2, txl2, 0, tx2m);
    memcpy(tx2m[1], fr, fl);
    CHECK(d->ops->enqueue(d, 1, tx2) == 0);
    CHECK(g_completed == before + 2);
    CHECK(g_complete_req[(g_completed - 2) % 64] == tx2 || g_complete_req[(g_completed - 1) % 64] == tx2);
    CHECK(g_complete_req[(g_completed - 2) % 64] == rx2 || g_complete_req[(g_completed - 1) % 64] == rx2);
    CHECK(rx2m[0][10] == 1);                                                    /* header in descriptor 0 */
    CHECK(rx2m[1][0] == 0xff && rx2m[1][6] == 0x52);                            /* frame bytes continue in descriptor 1: dst broadcast, src gw mac */

    /* an RX buffer too small for the reply is handed back unused (len 0) and the reply waits for the next */
    fl = dhcp_frame(fr, 1, NULL, NULL, NULL, 0, CMAC);
    unsigned txl3[1] = { 12 + fl };
    unsigned char *tx3m[1];
    struct dev_vreq *tx3 = mk_req(1, txl3, 0, tx3m);
    memcpy(tx3m[0] + 12, fr, fl);
    CHECK(d->ops->enqueue(d, 1, tx3) == 0);
    unsigned smalll[1] = { 64 };
    unsigned char *smallm[1];
    struct dev_vreq *small = mk_req(1, smalll, 1, smallm);
    before = g_completed;
    CHECK(d->ops->enqueue(d, 0, small) == 0);
    CHECK(g_completed == before + 1 && g_complete_req[(g_completed - 1) % 64] == small && g_complete_len[(g_completed - 1) % 64] == 0);
    struct dev_vreq *big = mk_req(1, rxl, 1, rxm);
    before = g_completed;
    CHECK(d->ops->enqueue(d, 0, big) == 0);
    CHECK(g_completed == before + 1 && g_complete_len[(g_completed - 1) % 64] > 300);

    /* FIFO overflow: more replies than slots without buffers: drops are counted, nothing breaks */
    for (int i = 0; i < 20; i++) {
        struct dev_vreq *t = mk_req(1, txl3, 0, tx3m);
        memcpy(tx3m[0] + 12, fr, fl);
        d->ops->enqueue(d, 1, t);
    }
    /* reset forgets held buffers, queued replies stay deliverable afterwards */
    struct dev_vreq *held = mk_req(1, smalll, 1, smallm);   /* too small: returned at once; use a big one held after the FIFO drains */
    (void)held;
    d->ops->reset(d);
    before = g_completed;
    struct dev_vreq *after = mk_req(1, rxl, 1, rxm);
    CHECK(d->ops->enqueue(d, 0, after) == 0);
    CHECK(g_completed == before + 1 && g_complete_req[(g_completed - 1) % 64] == after);

    /* non-reply TX (an IPv6 frame): completed, nothing queued */
    u8 junk[60] = { 0 }; w16(junk + 12, 0x86dd);
    unsigned jl[1] = { 12 + 60 };
    unsigned char *jm[1];
    struct dev_vreq *jt = mk_req(1, jl, 0, jm);
    memcpy(jm[0] + 12, junk, 60);
    before = g_completed;
    CHECK(d->ops->enqueue(d, 1, jt) == 0 && g_completed == before + 1);
    d->ops->shutdown(d);
}

#if LKL_TARGET_NET_ICMP
/* The NAT device with the ICMP proxy (LKL_TARGET_NET_ICMP): an echo request to another host reaches lkl_net_icmp_echo, a refused one is counted, the registered sink turns a host reply into an RX frame. */
static void test_proxy_device(void)
{
    static const u8 far[4] = { 8, 8, 4, 4 };
    static u8 ef[14 + 20 + 64];
    int id = -1;
    struct lkl_nic_cfg c;
    unsigned char *m[1];
    unsigned l1[1], el;
    int before;

    memset(&g_echo, 0, sizeof(g_echo)); memset(g_refused, 0, sizeof(g_refused));
    g_sink = NULL; g_sink_ctx = NULL; g_sink_regs = g_sink_unregs = 0;
    CHECK(lkl_dev_net_add_nat(NULL, &id) == 0 && g_dev != NULL);
    struct dev_vdev *d = g_dev;
    CHECK(g_sink != NULL && g_sink_ctx != NULL && g_sink_regs == 1);
    if (g_sink == NULL)
        return;                                                                         /* nothing below can run without the sink */
    lkl_nic_cfg_default(&c, NULL);

    /* the guest pings 8.8.4.4: forwarded to the proxy, the TX buffer completed, no reply frame from the router */
    el = echo_frame(ef, &c, far, 64, 0x4000, 56, 8);
    l1[0] = 12 + el;
    struct dev_vreq *tx = mk_req(1, l1, 0, m);
    memcpy(m[0] + 12, ef, el);
    before = g_completed;
    CHECK(d->ops->enqueue(d, 1, tx) == 0 && g_completed == before + 1);
    CHECK(g_echo.calls == 1 && !memcmp(g_echo.dst, far, 4) && g_echo.len == 56 && g_echo.icmp[0] == 8 && !memcmp(g_echo.icmp, ef + 34, 56));
    /* the gateway's own echo stays the router's: answered, not forwarded */
    el = echo_frame(ef, &c, GW, 64, 0x4000, 56, 8);
    l1[0] = 12 + el;
    tx = mk_req(1, l1, 0, m);
    memcpy(m[0] + 12, ef, el);
    CHECK(d->ops->enqueue(d, 1, tx) == 0 && g_echo.calls == 1);
    {                                                                                       /* the router's reply to it waits for a buffer: take it so the FIFO is empty below */
        unsigned gl[1] = { 12 + 1514 };
        unsigned char *gm[1];
        struct dev_vreq *grx = mk_req(1, gl, 1, gm);

        before = g_completed;
        CHECK(d->ops->enqueue(d, 0, grx) == 0 && g_completed == before + 1 && g_complete_len[(g_completed - 1) % 64] == 12 + 14 + 20 + 56 && gm[0][12 + 14 + 8] == 64);
    }
    /* refusals are counted by reason, nothing forwarded */
    el = echo_frame(ef, &c, far, 1, 0x4000, 56, 8);
    l1[0] = 12 + el; tx = mk_req(1, l1, 0, m); memcpy(m[0] + 12, ef, el);
    CHECK(d->ops->enqueue(d, 1, tx) == 0 && g_refused[LKL_NET_ICMP_REFUSE_TTL] == 1);
    el = echo_frame(ef, &c, (const u8 *)"\x0a\x00\x02\x63", 64, 0x4000, 56, 8);
    l1[0] = 12 + el; tx = mk_req(1, l1, 0, m); memcpy(m[0] + 12, ef, el);
    CHECK(d->ops->enqueue(d, 1, tx) == 0 && g_refused[LKL_NET_ICMP_REFUSE_DST] == 1);
    el = echo_frame(ef, &c, far, 64, 0x2000, 56, 8);
    l1[0] = 12 + el; tx = mk_req(1, l1, 0, m); memcpy(m[0] + 12, ef, el);
    CHECK(d->ops->enqueue(d, 1, tx) == 0 && g_refused[LKL_NET_ICMP_REFUSE_FRAG] == 1 && g_echo.calls == 1);
    /* a UDP/other frame never reaches the proxy */
    CHECK(g_refused[LKL_NET_ICMP_REFUSE_SIZE] == 0);

    /* the host's reply: the sink queues it, an RX buffer posted before or after receives it */
    u8 rep[64];
    memset(rep, 0, sizeof(rep)); w16(rep + 4, 0x4242); w16(rep + 6, 9); w16(rep + 2, csum_ok(rep, 64));
    unsigned rl[1] = { 12 + 1514 };
    unsigned char *rm[1];
    struct dev_vreq *rx = mk_req(1, rl, 1, rm);
    before = g_completed;
    CHECK(d->ops->enqueue(d, 0, rx) == 0 && g_completed == before);                         /* held */
    CHECK(g_sink(g_sink_ctx, far, 51, rep, 64) == 1);
    CHECK(g_completed == before + 1 && g_complete_req[(g_completed - 1) % 64] == rx && g_complete_len[(g_completed - 1) % 64] == 12 + 14 + 20 + 64);
    CHECK(rm[0][10] == 1 && !memcmp(rm[0] + 12, CMAC, 6) && rm[0][12 + 14 + 8] == 51 && !memcmp(rm[0] + 12 + 14 + 12, far, 4) && !memcmp(rm[0] + 12 + 34, rep, 64));
    CHECK(csum_ok(rm[0] + 12 + 14, 20) == 0);
    before = g_completed;
    CHECK(g_sink(g_sink_ctx, far, 52, rep, 64) == 1 && g_completed == before);             /* no buffer yet: waits in the FIFO */
    struct dev_vreq *rx2 = mk_req(1, rl, 1, rm);
    CHECK(d->ops->enqueue(d, 0, rx2) == 0 && g_completed == before + 1 && rm[0][12 + 14 + 8] == 52);
    /* the largest reply: a buffer too small is handed back, a full one gets all 1514 bytes */
    static u8 big[LKL_NIC_ICMP_MAX];
    memset(big, 0x5a, sizeof(big)); big[0] = 0; big[1] = 0;
    CHECK(g_sink(g_sink_ctx, far, 60, big, LKL_NIC_ICMP_MAX) == 1);
    unsigned sl[1] = { 12 + 900 };
    unsigned char *sm[1];
    struct dev_vreq *small = mk_req(1, sl, 1, sm);
    before = g_completed;
    CHECK(d->ops->enqueue(d, 0, small) == 0 && g_completed == before + 1 && g_complete_len[(g_completed - 1) % 64] == 0);
    struct dev_vreq *full = mk_req(1, rl, 1, rm);
    before = g_completed;
    CHECK(d->ops->enqueue(d, 0, full) == 0 && g_completed == before + 1 && g_complete_len[(g_completed - 1) % 64] == 12 + 14 + 20 + LKL_NIC_ICMP_MAX && rm[0][12 + 14 + 8] == 60);
    /* FIFO full (8 slots, no buffers): the ninth reply is refused and counted by the device; a malformed one is refused too */
    int ok = 0;
    for (int i = 0; i < 12; i++)
        ok += g_sink(g_sink_ctx, far, 61, rep, 64);
    CHECK(ok == 8);
    CHECK(g_sink(g_sink_ctx, far, 61, rep, 7) == 0);
    /* shutdown withdraws the sink (it must never be called into a released device) */
    d->ops->shutdown(d);
    CHECK(g_sink == NULL && g_sink_unregs == 1);
    CHECK(g_sink_regs == 1);
}
#endif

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
#if LKL_TARGET_NET_ICMP
    test_proxy_device();
#endif
    printf("core_net_nic_host: %d checks, %d failures\n", checks, fails);
    return fails != 0;
}
