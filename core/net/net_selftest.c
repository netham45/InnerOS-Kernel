/*
 * net_selftest.c - see lkl_net_selftest.h.  Compiled out unless LKL_CORE_TEST=1.
 * Waits are bounded 1 ms pause_sbt() sleeps (test driver only, never a spin).
 */
#include <stddef.h>
#include "lkl_net.h"
#include "net_xlate.h"
#include "lkl_net_selftest.h"
#include "lkl_host.h"

#if defined(LKL_CORE_TEST) && LKL_CORE_TEST

extern struct lkl_kimports lkl_core_imports __attribute__((visibility("hidden")));
extern struct lkl_kabi lkl_core_kabi __attribute__((visibility("hidden")));

#define KI (&lkl_core_imports)
#define SBT_1MS 4294967ll

static lkl_u32 checks, fails, first_line, phase;
#define CHECK(c) do { __atomic_add_fetch(&checks, 1, __ATOMIC_RELAXED); \
    if (!(c)) { __atomic_add_fetch(&fails, 1, __ATOMIC_RELAXED); if (!first_line) first_line = (lkl_u32)__LINE__; } } while (0)

static int call(int op, struct lkl_host_socket_request *r) { return lkl_net_host_socket(NULL, op, r); }

static void ms(int n)
{
    while (n-- > 0)
        (void)KI->pause_sbt("lklnet", SBT_1MS, 0, 0);
}

static unsigned long mk(int fam, int type)
{
    struct lkl_host_socket_request r = { .family = fam, .type = type };

    return call(LKL_HOST_SOCKET_CREATE, &r) == 0 ? r.result_handle : 0;
}

static void a4(unsigned char *a, unsigned port, int loop)
{
    unsigned i;

    for (i = 0; i < 16; i++)
        a[i] = 0;
    a[0] = 2; a[2] = (unsigned char)(port >> 8); a[3] = (unsigned char)port;
    if (loop) { a[4] = 127; a[7] = 1; }
}

static int bind4(unsigned long h, unsigned char *a)
{
    struct lkl_host_socket_request r = { .handle = h, .address = a, .address_length = 16 };

    return call(LKL_HOST_SOCKET_BIND, &r);
}

/* retry an operation while it reports EAGAIN (bounded) */
static int wait_poll(unsigned long h, int ev, int timeout_ms)
{
    int i, got = 0;

    for (i = 0; i < timeout_ms; i++) {
        struct lkl_host_socket_request p = { .handle = h, .events = ev };

        got = call(LKL_HOST_SOCKET_POLL, &p);
        if (got > 0 && (got & (ev | LKL_HOST_SOCKET_HANGUP | LKL_HOST_SOCKET_ERROR)))
            return got;
        ms(1);
    }
    return got;
}

static int rx(unsigned long h, void *b, unsigned long n, int flags, unsigned char *from, unsigned *flen, int *rflags)
{
    struct lkl_host_socket_request r = { .handle = h, .buffer = b, .length = n, .flags = flags, .address = from,
                                         .address_length = flen ? *flen : 0 };
    int e;

    (void)wait_poll(h, LKL_HOST_SOCKET_READABLE, 2000);
    e = call(LKL_HOST_SOCKET_RECVMSG, &r);
    if (flen)
        *flen = r.address_length;
    if (rflags)
        *rflags = r.result_flags;
    return e;
}

static int tx(unsigned long h, const void *b, unsigned long n, unsigned char *to)
{
    struct lkl_host_socket_request r = { .handle = h, .buffer = (void *)b, .length = n, .address = to,
                                         .address_length = to ? 16 : 0 };

    return call(LKL_HOST_SOCKET_SENDMSG, &r);
}

static int cl(unsigned long h)
{
    struct lkl_host_socket_request r = { .handle = h };

    return call(LKL_HOST_SOCKET_CLOSE, &r);
}

static unsigned char ping[4096], pong[4096];

static void
test_tcp(struct lkl_ctl_test_net_args *a)
{
    unsigned long srv, cli, acc = 0;
    unsigned char ga[16], from[28];
    struct lkl_host_socket_request r;
    struct lkl_net_stats before, after;
    unsigned flen = 0;
    int e, i, n, rf;
    unsigned off;

    lkl_net_stats(&before);
    srv = mk(LX_AF_INET, LX_SOCK_STREAM);
    cli = mk(LX_AF_INET, LX_SOCK_STREAM);
    CHECK(srv && cli);
    if (!srv || !cli)
        return;
    a4(ga, 18999, 0);
    CHECK(bind4(srv, ga) == 0);
    r = (struct lkl_host_socket_request){ .handle = srv, .backlog = 4 };
    CHECK(call(LKL_HOST_SOCKET_LISTEN, &r) == 0);
    {
        unsigned char nm[28];
        struct lkl_host_socket_request q = { .handle = srv, .address = nm, .address_length = 28 };

        CHECK(call(LKL_HOST_SOCKET_GETSOCKNAME, &q) == 0 && q.address_length == 16 && nm[2] == (18999 >> 8) && nm[3] == (18999 & 255));
    }
    a4(ga, 18999, 1);                              /* guest connects to guest 127.0.0.1:18999 */
    e = 0;
    r = (struct lkl_host_socket_request){ .handle = cli, .address = ga, .address_length = 16 };
    e = call(LKL_HOST_SOCKET_CONNECT, &r);
    CHECK(e == 0 || e == -LX_EINPROGRESS);
    CHECK((wait_poll(srv, LKL_HOST_SOCKET_READABLE, 2000) & LKL_HOST_SOCKET_READABLE) != 0);
    r = (struct lkl_host_socket_request){ .handle = srv };
    CHECK(call(LKL_HOST_SOCKET_ACCEPT, &r) == 0);
    acc = r.result_handle;
    CHECK(acc != 0);
    if (!acc)
        return;
    CHECK((wait_poll(cli, LKL_HOST_SOCKET_WRITABLE, 2000) & LKL_HOST_SOCKET_WRITABLE) != 0);
    {
        int err = -1;
        struct lkl_host_socket_request g = { .handle = cli, .option = &err, .option_length = 4 };

        CHECK(call(LKL_HOST_SOCKET_GET_ERROR, &g) == 0 && err == 0);
    }
    /* echo 64 KiB in 4 KiB chunks, content-checked */
    for (i = 0; i < (int)sizeof(ping); i++)
        ping[i] = (unsigned char)(i * 7 + 3);
    for (i = 0; i < 16; i++) {
        ping[0] = (unsigned char)i;
        CHECK(tx(cli, ping, sizeof(ping), NULL) == (int)sizeof(ping));
        off = 0;
        while (off < sizeof(pong) && (n = rx(acc, pong + off, sizeof(pong) - off, 0, NULL, NULL, NULL)) > 0)
            off += (unsigned)n;
        CHECK(off == sizeof(pong) && pong[0] == (unsigned char)i && pong[4095] == ping[4095]);
        CHECK(tx(acc, pong, sizeof(pong), NULL) == (int)sizeof(pong));
        off = 0;
        while (off < sizeof(pong) && (n = rx(cli, pong + off, sizeof(pong) - off, 0, NULL, NULL, NULL)) > 0)
            off += (unsigned)n;
        CHECK(off == sizeof(pong) && pong[0] == (unsigned char)i && pong[100] == ping[100]);
        a->bytes_echoed += 2 * sizeof(ping);
    }
    CHECK(rx(acc, pong, 16, 0, NULL, NULL, NULL) == -LX_EAGAIN);       /* nothing left: EAGAIN, never blocks */
    {
        struct lkl_host_socket_request g = { .handle = acc, .address = from, .address_length = 28 };

        CHECK(call(LKL_HOST_SOCKET_GETPEERNAME, &g) == 0 && g.address_length == 16 && from[0] == LX_AF_INET);
    }
    {
        int cnt = 0;
        struct lkl_host_socket_request q = { .handle = acc, .command = LX_SIOCINQ, .option = &cnt };

        CHECK(tx(cli, "abc", 3, NULL) == 3);
        (void)wait_poll(acc, LKL_HOST_SOCKET_READABLE, 2000);
        CHECK(call(LKL_HOST_SOCKET_IOCTL, &q) == 0 && cnt == 3);
        CHECK(rx(acc, pong, 3, 0, NULL, &flen, &rf) == 3);
    }
    /* shutdown(WR) from the client: the server reads EOF */
    r = (struct lkl_host_socket_request){ .handle = cli, .how = 1 };
    CHECK(call(LKL_HOST_SOCKET_SHUTDOWN, &r) == 0);
    CHECK(rx(acc, pong, 16, 0, NULL, NULL, NULL) == 0);
    CHECK(cl(cli) == 0);
    (void)wait_poll(acc, LKL_HOST_SOCKET_HANGUP | LKL_HOST_SOCKET_READABLE, 2000);
    CHECK(cl(acc) == 0);
    CHECK(cl(srv) == 0);
    CHECK(cl(srv) == -LX_EBADF);
    lkl_net_stats(&after);
    CHECK(after.irq_raises > before.irq_raises);                       /* socket upcalls fired and only raised the irq source */
    CHECK(after.sockets_live == before.sockets_live && after.upcalls_armed == before.upcalls_armed);
    a->irq_raises = after.irq_raises;
}

static void
test_udp(void)
{
    unsigned long u1 = mk(LX_AF_INET, LX_SOCK_DGRAM), u2 = mk(LX_AF_INET, LX_SOCK_DGRAM);
    unsigned char a1[16], to[16], from[28], buf[256];
    unsigned flen = 28;
    int rf, n;

    CHECK(u1 && u2);
    if (!u1 || !u2)
        return;
    a4(a1, 15353, 0);
    CHECK(bind4(u1, a1) == 0);
    a4(to, 0, 0);
    CHECK(bind4(u2, to) == 0);
    {
        unsigned char nm[28];
        struct lkl_host_socket_request q = { .handle = u2, .address = nm, .address_length = 28 };

        CHECK(call(LKL_HOST_SOCKET_GETSOCKNAME, &q) == 0);
        to[2] = nm[2]; to[3] = nm[3];
    }
    a4(a1, 15353, 1);
    CHECK(tx(u2, "ping", 4, a1) == 4);
    n = rx(u1, buf, sizeof(buf), 0, from, &flen, &rf);
    CHECK(n == 4 && buf[0] == 'p' && flen == 16 && from[2] == to[2] && from[3] == to[3]);   /* source rewritten to u2's guest port */
    {
        unsigned char big[100];
        unsigned i;

        for (i = 0; i < sizeof(big); i++)
            big[i] = 0x5a;
        CHECK(tx(u2, big, sizeof(big), a1) == 100);
        flen = 28;
        n = rx(u1, buf, 10, LX_MSG_TRUNC, from, &flen, &rf);
        CHECK(n == 100 && (rf & LX_MSG_TRUNC));                        /* full datagram length + MSG_TRUNC */
    }
    CHECK(cl(u1) == 0 && cl(u2) == 0);
}

static void
test_errors(void)
{
    unsigned long s = mk(LX_AF_INET, LX_SOCK_STREAM);
    unsigned char ga[16];
    struct lkl_host_socket_request r;
    int v = 0;

    CHECK(s != 0);
    a4(ga, 9, 1);                                                      /* nothing listens on discard */
    r = (struct lkl_host_socket_request){ .handle = s, .address = ga, .address_length = 16 };
    {
        int e = call(LKL_HOST_SOCKET_CONNECT, &r);

        CHECK(e == -LX_ECONNREFUSED || e == -LX_EINPROGRESS);          /* nonblocking loopback: immediate or via SO_ERROR */
        if (e == -LX_EINPROGRESS) {
            struct lkl_host_socket_request g = { .handle = s, .option = &v, .option_length = 4 };

            (void)wait_poll(s, LKL_HOST_SOCKET_WRITABLE, 2000);
            CHECK(call(LKL_HOST_SOCKET_GET_ERROR, &g) == 0 && v == LX_ECONNREFUSED);
        }
    }
    CHECK(cl(s) == 0);
    CHECK(mk(1, LX_SOCK_STREAM) == 0);
    CHECK(mk(LX_AF_INET, 3) == 0);
    r = (struct lkl_host_socket_request){ .handle = 12345 };
    CHECK(call(LKL_HOST_SOCKET_POLL, &r) == -LX_EBADF);
    s = mk(LX_AF_INET, LX_SOCK_STREAM);
    r = (struct lkl_host_socket_request){ .handle = s, .level = LX_SOL_SOCKET, .option_name = 99, .option = &v, .option_length = 4 };
    CHECK(call(LKL_HOST_SOCKET_GETSOCKOPT, &r) == -LX_ENOPROTOOPT);
    r.option_name = 2;
    v = 1;
    CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &r) == 0);
    r.level = LX_IPPROTO_TCP; r.option_name = 1; v = 1;
    CHECK(call(LKL_HOST_SOCKET_SETSOCKOPT, &r) == 0);
    CHECK(call(LKL_HOST_SOCKET_GETSOCKOPT, &r) == 0 && v != 0);       /* TCP_NODELAY took */
    CHECK(cl(s) == 0);
}

int
lkl_net_selftest(struct lkl_ctl_test_net_args *a)
{
    struct lkl_host_cfg cfg = { .kthread_pages = 0 };
    /* This scratch net layer has no Linux IRQ handler. Keep its mailbox
     * valid even if teardown refuses to drop the native upcalls. */
    static struct lkl_host_socket_ready ready;
    struct lkl_host_socket_request reg = { .buffer = &ready, .length = sizeof(ready) };
    struct lkl_net_stats st;
    int err;

    if (a->size < sizeof(*a))
        return LKL_EINVAL;
    checks = fails = first_line = phase = 0;
    err = lkl_host_init(&lkl_core_imports, &lkl_core_kabi, &cfg);
    a->init_err = (lkl_u32)err;
    if (err != 0)
        goto out;
    err = lkl_net_init(NULL);
    if (err != 0) {
        a->init_err = (lkl_u32)err | 0x10000u;
        (void)lkl_host_fini();
        goto out;
    }
    a->elapsed_ns = lkl_core_host_ops.time();
    ready.words = 0;
    for (unsigned int i = 0; i < LKL_HOST_SOCKET_READY_WORDS; i++) {
        ready.slots[i] = 0;
        ready.rcv_arm[i] = ~0ull;                  /* the scratch layer has no guest to arm: every direction is armed once, which is all the raise check needs */
        ready.snd_arm[i] = ~0ull;
    }
    CHECK(lkl_net_host_socket(NULL, LKL_HOST_SOCKET_REGISTER_IRQ, &reg) == 0);
    phase = 1; test_tcp(a);
    phase = 2; test_udp();
    phase = 3; test_errors();
    phase = 4;
    lkl_net_stats(&st);
    a->fds_open_after = st.sockets_live;
    CHECK(st.sockets_live == 0 && st.upcalls_armed == 0);
    CHECK(st.closed == st.created + st.accepted);
    a->elapsed_ns = lkl_core_host_ops.time() - a->elapsed_ns;
    lkl_host_thread_forget();
    err = lkl_net_fini();
    CHECK(err == 0);
    a->fini_err = (lkl_u32)err;
    err = lkl_host_fini();
    CHECK(err == 0);
    a->fini_err |= (lkl_u32)err << 16;
out:
    a->checks = checks;
    a->failures = fails;
    a->first_fail_line = first_line;
    a->phase = phase;
    return 0;
}

#endif /* LKL_CORE_TEST */
