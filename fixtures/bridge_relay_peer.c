/*
 * bridge_relay_peer.c - FreeBSD-side stand-in server for the pipe relay of the socket bridge (B9b, clipboard: wl_data_offer.receive / wl_data_source.send).
 * Runs natively in the VM (portable to FreeBSD 11.0/11.4/14.4; the Linux build only checks the protocol logic).  Pipes cross the bridge as RELAYs: bytes are
 * copied between a Linux pipe in the guest and a FreeBSD descriptor here; every transfer is checked byte-exact against a seeded pattern and hashed (SHA-256).
 *
 *   bridge_relay_peer DIR NAME [--mode MODE] [--slow-us US] [--limit BYTES] [--stall-at BYTES] [--idle-ms MS]
 *
 * Request/reply protocol, client -> server first (one request line per round, "\n" terminated; a descriptor rides on the first byte of its line):
 *   C -> S  "TG <size> <seed>\n" + fd   the guest's Linux pipe WRITE end (arrives here as a socket end: bytes flow server -> guest).  S writes <size> bytes
 *                                       pat(seed, i), closes it.                      S -> C "TGDONE <written> <sha256> <errno>\n"
 *   C -> S  "RD <size> <seed>\n" + fd   the guest's Linux pipe READ end (bytes flow guest -> server): S reads to EOF, verifying pat(seed, i).
 *                                                                                     S -> C "RDDONE <read> <sha256> <ok> <bad_at|-1> <eof> <errno>\n"
 *   C -> S  "TS <size> <seed>\n"        S makes a FreeBSD pipe, sends its WRITE end ("TSPIPE\n" + fd, then closes its copy) and reads the read end to EOF.
 *                                                                                     S -> C "TSDONE <read> <sha256> <ok> <bad_at|-1> <eof> <errno>\n"
 *                                       (--limit N, one shot: S closes the read end after N bytes and replies "TSCLOSED <read>\n" instead;
 *                                        --stall-at N, one shot: S stops reading after N bytes and sleeps until killed; for TG it stops writing after N bytes)
 *   C -> S  "BOTH <size> <seed>\n" + fd  both at once on this connection: S writes pat(seed, i) into the guest's pipe and reads pat(seed + 1, i) from its own
 *                                       pipe, whose write end it sends ("BOTHPIPE\n" + fd), in one poll loop.
 *                                                                                     S -> C "BOTHDONE <read> <rsha> <written> <wsha> <ok>\n"
 *   C -> S  "PING\n"                    S -> C "PONG\n";   "BYE\n" or EOF ends the connection.
 * Modes: normal (default); slow (the pipe reader pulls --chunk 8192 bytes per 8 ms: the writer sees EAGAIN); fifo (`TS` makes a NAMED FIFO and sends its write end);
 * bad-socket | bad-file | bad-piperd | nine: per connection S sends one "SHAPE\n" line carrying a descriptor of that shape (a socketpair end, a regular file with
 * content, a pipe READ end) and waits for the connection to end (the bridge must reset a socket / file); `nine` sends nothing, it only waits for the guest to give up.
 * --slow-us applies to every pipe read of any mode.  Every request prints one JSON row (the same numbers) to stdout.  SIGTERM unlinks the socket, exits 0.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define NOBAD UINT64_MAX
#define MAXFDS 16

static volatile sig_atomic_t stop;
static void on_term(int s) { (void)s; stop = 1; }

static int opt_slow_us, opt_chunk = 65536, opt_idle_ms = 25000;
static uint64_t opt_limit, opt_stall;
static const char *opt_mode = "normal";
static int opt_fifo;

/* ---------- SHA-256 ---------- */

struct sha { uint32_t h[8]; uint64_t len; unsigned char buf[64]; size_t n; };

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_init(struct sha *s)
{
    static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };

    memcpy(s->h, iv, sizeof(iv));
    s->len = 0;
    s->n = 0;
}

static void sha_block(struct sha *s, const unsigned char *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, h;
    int i;

    for (i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);

        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3]; e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
    for (i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));

        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static void sha_update(struct sha *s, const void *data, size_t n)
{
    const unsigned char *p = data;

    s->len += n;
    while (n) {
        size_t k = 64 - s->n;

        if (k > n)
            k = n;
        memcpy(s->buf + s->n, p, k);
        s->n += k;
        p += k;
        n -= k;
        if (s->n == 64) {
            sha_block(s, s->buf);
            s->n = 0;
        }
    }
}

static void sha_hex(const struct sha *src, char out[65])
{
    struct sha s = *src;
    unsigned char pad[72] = { 0x80 };
    uint64_t bits = src->len * 8;
    size_t padn = (s.n < 56 ? 56 : 120) - s.n;
    int i;

    for (i = 0; i < 8; i++)
        pad[padn + i] = (unsigned char)(bits >> (56 - 8 * i));
    sha_update(&s, pad, padn + 8);
    for (i = 0; i < 8; i++)
        snprintf(out + 8 * i, 9, "%08x", s.h[i]);
}

/* ---------- pattern, JSON rows ---------- */

static unsigned char pat(uint32_t seed, uint64_t i) { return (unsigned char)(((i + seed) * 0x9e3779b97f4a7c15ull) >> 53); }

static void fillbuf(unsigned char *b, uint32_t seed, uint64_t off, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++)
        b[i] = pat(seed, off + i);
}

static uint64_t now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static void ev(const char *fmt, ...)
{
    va_list ap;

    printf("{\"fixture\":\"bridge_relay_peer\",");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("}\n");
    fflush(stdout);
}

/* ---------- descriptors on the wire ---------- */

static int send_fds(int s, const void *data, size_t n, const int *fds, int nf)
{
    struct iovec v = { (void *)data, n };
    char cb[CMSG_SPACE(sizeof(int) * MAXFDS)];
    struct msghdr mh;
    struct cmsghdr *cm;

    memset(&mh, 0, sizeof(mh));
    memset(cb, 0, sizeof(cb));
    mh.msg_iov = &v;
    mh.msg_iovlen = 1;
    if (nf > 0) {
        mh.msg_control = cb;
        mh.msg_controllen = CMSG_SPACE(sizeof(int) * nf);
        cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int) * nf);
        memcpy(CMSG_DATA(cm), fds, sizeof(int) * nf);
    }
    return sendmsg(s, &mh, MSG_NOSIGNAL) == (ssize_t)n ? 0 : -1;
}

static int send_text(int s, const char *fmt, ...)
{
    char b[256];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    return send_fds(s, b, (size_t)n, NULL, 0);
}

/* One "\n" terminated line, one byte per recvmsg so descriptors attach to their own line.  >= 0: length; -1 end of file; -2 timeout; -3 error (errno). */
static int recv_line(int s, char *b, size_t cap, int *fds, int *nfds, int ms)
{
    size_t n = 0;

    *nfds = 0;
    while (n + 1 < cap) {
        struct pollfd p = { s, POLLIN, 0 };
        char c, cb[CMSG_SPACE(sizeof(int) * MAXFDS)];
        struct iovec v = { &c, 1 };
        struct msghdr mh;
        struct cmsghdr *cm;
        int r;
        ssize_t got;

        r = poll(&p, 1, ms);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0)
            return -3;
        if (r == 0)
            return -2;
        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = &v;
        mh.msg_iovlen = 1;
        mh.msg_control = cb;
        mh.msg_controllen = sizeof(cb);
        got = recvmsg(s, &mh, 0);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0)
            return -3;
        for (cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm))
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                int k = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int)), j;

                for (j = 0; j < k; j++) {
                    int fd;

                    memcpy(&fd, CMSG_DATA(cm) + j * sizeof(int), sizeof(int));
                    if (*nfds < MAXFDS)
                        fds[(*nfds)++] = fd;
                    else
                        close(fd);
                }
            }
        if (got == 0)
            return -1;
        if (c == '\n')
            break;
        b[n++] = c;
    }
    b[n] = 0;
    return (int)n;
}

/* ---------- the transfer engine: one poll loop over (at most) one descriptor to write and one to read ---------- */

struct xs {
    int wfd, rfd;
    uint64_t wsize, wdone, wstop_at, rexp, rdone, rstop_at, bad_at;
    uint32_t wseed, rseed;
    struct sha ws, rs;
    int werr, rerr, reof, timed_out;
    size_t rchunk;
    unsigned slow_us;
};

static void xs_init(struct xs *x)
{
    memset(x, 0, sizeof(*x));
    x->wfd = x->rfd = -1;
    x->rexp = NOBAD;
    x->bad_at = NOBAD;
    x->rchunk = (size_t)opt_chunk;
    x->slow_us = (unsigned)opt_slow_us;
    sha_init(&x->ws);
    sha_init(&x->rs);
}

static void xfer(struct xs *x)
{
    static unsigned char buf[65536];

    if (x->wfd >= 0)
        fcntl(x->wfd, F_SETFL, fcntl(x->wfd, F_GETFL) | O_NONBLOCK);
    if (x->rfd >= 0)
        fcntl(x->rfd, F_SETFL, fcntl(x->rfd, F_GETFL) | O_NONBLOCK);
    for (;;) {
        if (x->wfd >= 0 && x->wdone >= x->wsize) {
            close(x->wfd);
            x->wfd = -1;
        }
        struct pollfd p[2];
        int np = 0, wi = -1, ri = -1, r;
        int wact = x->wfd >= 0 && !x->werr && x->wdone < x->wsize && !(x->wstop_at && x->wdone >= x->wstop_at);
        int ract = x->rfd >= 0 && !x->rerr && !x->reof && !(x->rstop_at && x->rdone >= x->rstop_at);

        if (!wact && !ract)
            break;
        if (wact) {
            wi = np;
            p[np].fd = x->wfd;
            p[np].events = POLLOUT;
            p[np++].revents = 0;
        }
        if (ract) {
            ri = np;
            p[np].fd = x->rfd;
            p[np].events = POLLIN;
            p[np++].revents = 0;
        }
        r = poll(p, (nfds_t)np, opt_idle_ms);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) {
            x->rerr = errno;
            break;
        }
        if (r == 0) {
            x->timed_out = 1;
            break;
        }
        if (wi >= 0 && p[wi].revents) {
            uint64_t left = x->wsize - x->wdone;
            size_t n = left < sizeof(buf) ? (size_t)left : sizeof(buf);
            ssize_t w;

            if (x->wstop_at && x->wstop_at - x->wdone < n)
                n = (size_t)(x->wstop_at - x->wdone);
            fillbuf(buf, x->wseed, x->wdone, n);
            w = write(x->wfd, buf, n);
            if (w > 0) {
                sha_update(&x->ws, buf, (size_t)w);
                x->wdone += (uint64_t)w;
            } else if (w < 0 && (errno == EAGAIN || errno == EINTR)) {
                /* retry */
            } else {
                x->werr = w < 0 ? errno : EIO;
            }
        }
        if (ri >= 0 && p[ri].revents) {
            size_t n = x->rchunk < sizeof(buf) ? x->rchunk : sizeof(buf);
            ssize_t g;

            if (x->rstop_at && x->rstop_at - x->rdone < n)
                n = (size_t)(x->rstop_at - x->rdone);
            g = read(x->rfd, buf, n);
            if (g > 0) {
                ssize_t i;

                for (i = 0; i < g && x->bad_at == NOBAD; i++)
                    if (buf[i] != pat(x->rseed, x->rdone + (uint64_t)i))
                        x->bad_at = x->rdone + (uint64_t)i;
                sha_update(&x->rs, buf, (size_t)g);
                x->rdone += (uint64_t)g;
                if (x->slow_us)
                    usleep(x->slow_us);
            } else if (g == 0) {
                x->reof = 1;
            } else if (errno != EAGAIN && errno != EINTR) {
                x->rerr = errno;
            }
        }
    }
}

static int xs_read_ok(const struct xs *x)
{
    return x->reof && !x->rerr && !x->timed_out && x->bad_at == NOBAD && (x->rexp == NOBAD || x->rdone == x->rexp);
}

/* close whatever the engine left open (it closes a write descriptor itself the moment its last byte is written: that is the EOF the other side waits for) */
static void xs_close(struct xs *x)
{
    if (x->wfd >= 0)
        close(x->wfd);
    if (x->rfd >= 0)
        close(x->rfd);
    x->wfd = x->rfd = -1;
}

static void hang(void)
{
    while (!stop)
        poll(NULL, 0, 200);
    exit(0);
}

static void close_all(int *fds, int n)
{
    int i;

    for (i = 0; i < n; i++)
        if (fds[i] >= 0)
            close(fds[i]);
}

static long long bad_json(const struct xs *x) { return x->bad_at == NOBAD ? -1LL : (long long)x->bad_at; }

/* ---------- request handlers ---------- */

static int do_tg(int c, const char *args, int *fds, int nf)
{
    unsigned long long size = 0, seed = 0;
    struct xs x;
    char sha[65];
    uint64_t t0 = now_ms();

    if (nf < 1 || sscanf(args, "%llu %llu", &size, &seed) != 2) {
        send_text(c, "ERR tg nf=%d\n", nf);
        return 1;
    }
    close_all(fds + 1, nf - 1);
    xs_init(&x);
    x.wfd = fds[0];
    x.wsize = size;
    x.wseed = (uint32_t)seed;
    x.wstop_at = opt_stall;
    xfer(&x);
    if (opt_stall && x.wdone >= opt_stall) {
        ev("\"event\":\"stalled\",\"req\":\"tg\",\"written\":%llu", (unsigned long long)x.wdone);
        hang();
    }
    xs_close(&x);
    sha_hex(&x.ws, sha);
    ev("\"event\":\"tg\",\"size\":%llu,\"written\":%llu,\"sha256\":\"%s\",\"errno\":%d,\"timed_out\":%d,\"ms\":%llu", size, (unsigned long long)x.wdone, sha, x.werr,
       x.timed_out, (unsigned long long)(now_ms() - t0));
    send_text(c, "TGDONE %llu %s %d\n", (unsigned long long)x.wdone, sha, x.werr);
    return x.werr || x.timed_out || x.wdone != size;
}

/* read a descriptor to EOF (pipe or the guest's pipe-end socket) and answer */
static int do_read(int c, const char *req, const char *reply, int rfd, uint64_t size, uint32_t seed, int *fds, int nf)
{
    struct xs x;
    char sha[65];
    uint64_t t0 = now_ms();
    int rc;

    xs_init(&x);
    x.rfd = rfd;
    x.rexp = size;
    x.rseed = seed;
    x.rstop_at = opt_limit ? opt_limit : opt_stall;
    xfer(&x);
    if (x.rstop_at && x.rdone >= x.rstop_at && !x.reof) {
        if (opt_limit) {                        /* the reader goes away: the guest's writer must get EPIPE, the connection stays */
            uint64_t got = x.rdone;

            opt_limit = 0;
            close_all(fds, nf);
            ev("\"event\":\"closed\",\"req\":\"%s\",\"read\":%llu", req, (unsigned long long)got);
            send_text(c, "TSCLOSED %llu\n", (unsigned long long)got);
            return 0;
        }
        ev("\"event\":\"stalled\",\"req\":\"%s\",\"read\":%llu", req, (unsigned long long)x.rdone);
        hang();
    }
    close_all(fds, nf);
    sha_hex(&x.rs, sha);
    rc = xs_read_ok(&x);
    ev("\"event\":\"%s\",\"size\":%llu,\"read\":%llu,\"sha256\":\"%s\",\"ok\":%d,\"bad_at\":%lld,\"eof\":%d,\"errno\":%d,\"timed_out\":%d,\"ms\":%llu", req,
       (unsigned long long)size, (unsigned long long)x.rdone, sha, rc, bad_json(&x), x.reof, x.rerr, x.timed_out, (unsigned long long)(now_ms() - t0));
    send_text(c, "%s %llu %s %d %lld %d %d\n", reply, (unsigned long long)x.rdone, sha, rc, bad_json(&x), x.reof, x.rerr);
    return !rc;
}

/* a NAMED FIFO instead of an anonymous pipe (--mode fifo): pp[0] reads, pp[1] is the write end; the name is gone again at once */
static int make_fifo(int pp[2])
{
    const char *path = "/tmp/bridge_relay_ts.fifo";

    unlink(path);
    if (mkfifo(path, 0600) != 0)
        return -1;
    pp[0] = open(path, O_RDONLY | O_NONBLOCK);          /* a reader first, then the write end is openable */
    pp[1] = pp[0] >= 0 ? open(path, O_WRONLY) : -1;
    unlink(path);
    if (pp[1] < 0) {
        if (pp[0] >= 0)
            close(pp[0]);
        return -1;
    }
    return 0;
}

static int do_ts(int c, const char *args)
{
    unsigned long long size = 0, seed = 0;
    int pp[2];

    if (sscanf(args, "%llu %llu", &size, &seed) != 2) {
        send_text(c, "ERR ts\n");
        return 1;
    }
    if ((opt_fifo ? make_fifo(pp) : pipe(pp)) != 0) {
        send_text(c, "ERR pipe %d\n", errno);
        return 1;
    }
    if (send_fds(c, "TSPIPE\n", 7, &pp[1], 1) != 0) {
        close(pp[0]);
        close(pp[1]);
        return 1;
    }
    close(pp[1]);                               /* the bridge's copy is now the only writer; the guest closing its pipe end gives EOF here */
    return do_read(c, "ts", "TSDONE", pp[0], size, (uint32_t)seed, &pp[0], 1);
}

static int do_both(int c, const char *args, int *fds, int nf)
{
    unsigned long long size = 0, seed = 0;
    struct xs x;
    char rsha[65], wsha[65];
    int pp[2], rc;
    uint64_t t0 = now_ms();

    if (nf < 1 || sscanf(args, "%llu %llu", &size, &seed) != 2 || pipe(pp) != 0) {
        send_text(c, "ERR both nf=%d\n", nf);
        return 1;
    }
    if (send_fds(c, "BOTHPIPE\n", 9, &pp[1], 1) != 0) {
        close(pp[0]);
        close(pp[1]);
        return 1;
    }
    close(pp[1]);
    close_all(fds + 1, nf - 1);
    xs_init(&x);
    x.wfd = fds[0];
    x.wsize = size;
    x.wseed = (uint32_t)seed;
    x.rfd = pp[0];
    x.rexp = size;
    x.rseed = (uint32_t)seed + 1;
    xfer(&x);
    xs_close(&x);
    sha_hex(&x.rs, rsha);
    sha_hex(&x.ws, wsha);
    rc = xs_read_ok(&x) && !x.werr && x.wdone == size;
    ev("\"event\":\"both\",\"size\":%llu,\"read\":%llu,\"rsha256\":\"%s\",\"written\":%llu,\"wsha256\":\"%s\",\"ok\":%d,\"bad_at\":%lld,\"errno_r\":%d,\"errno_w\":%d,\"timed_out\":%d,\"ms\":%llu",
       size, (unsigned long long)x.rdone, rsha, (unsigned long long)x.wdone, wsha, rc, bad_json(&x), x.rerr, x.werr, x.timed_out, (unsigned long long)(now_ms() - t0));
    send_text(c, "BOTHDONE %llu %s %llu %s %d\n", (unsigned long long)x.rdone, rsha, (unsigned long long)x.wdone, wsha, rc);
    return !rc;
}

static int serve(int c)
{
    int rc = 0, requests = 0;

    for (;;) {
        char l[160];
        int fds[MAXFDS], nf, n;

        n = recv_line(c, l, sizeof(l), fds, &nf, 60000);
        if (n < 0) {
            close_all(fds, nf);
            ev("\"event\":\"conn-end\",\"how\":\"%s\",\"errno\":%d,\"requests\":%d", n == -1 ? "eof" : n == -2 ? "timeout" : "error", n == -3 ? errno : 0, requests);
            return rc;
        }
        requests++;
        if (!strncmp(l, "TG ", 3)) rc |= do_tg(c, l + 3, fds, nf);
        else if (!strncmp(l, "RD ", 3) && nf >= 1) {
            unsigned long long size = 0, seed = 0;

            if (sscanf(l + 3, "%llu %llu", &size, &seed) != 2)
                return 1;
            rc |= do_read(c, "rd", "RDDONE", fds[0], size, (uint32_t)seed, fds, nf);
        }
        else if (!strncmp(l, "TS ", 3)) { close_all(fds, nf); rc |= do_ts(c, l + 3); }
        else if (!strncmp(l, "BOTH ", 5)) rc |= do_both(c, l + 5, fds, nf);
        else if (!strcmp(l, "PING")) { close_all(fds, nf); send_text(c, "PONG\n"); }
        else if (!strcmp(l, "BYE")) { close_all(fds, nf); ev("\"event\":\"conn-end\",\"how\":\"bye\",\"errno\":0,\"requests\":%d", requests); return rc; }
        else { close_all(fds, nf); ev("\"event\":\"unknown\",\"line\":\"%.40s\"", l); return 1; }
    }
}

/* ---------- descriptor shapes the bridge must refuse, and the nine-pipes wait ---------- */

static void wait_end(int c, const char *kind, int sent)
{
    uint64_t t0 = now_ms();
    char b[256];
    const char *how = "timeout";
    int err = 0;

    for (;;) {
        struct pollfd p = { c, POLLIN, 0 };
        ssize_t r;
        int pr = poll(&p, 1, 12000);

        if (pr < 0 && errno == EINTR)
            continue;
        if (pr <= 0)
            break;
        r = read(c, b, sizeof(b));
        if (r == 0) { how = "eof"; break; }
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) { how = "reset"; err = errno; break; }
    }
    ev("\"event\":\"shape\",\"kind\":\"%s\",\"sent\":%d,\"end\":\"%s\",\"errno\":%d,\"ms\":%llu", kind, sent, how, err, (unsigned long long)(now_ms() - t0));
}

static int serve_shape(int c, const char *kind)
{
    int keep = -1, fd = -1, pp[2] = { -1, -1 }, sv[2] = { -1, -1 }, sent;

    if (!strcmp(kind, "socket")) {
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
            return 1;
        fd = sv[0];
        keep = sv[1];
    } else if (!strcmp(kind, "file")) {
        const char *path = "/tmp/bridge_relay_shape.dat";
        char block[4096];

        memset(block, 'x', sizeof(block));
        fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
        unlink(path);
        if (fd < 0 || write(fd, block, sizeof(block)) != (ssize_t)sizeof(block))
            return 1;
    } else if (!strcmp(kind, "piperd")) {
        if (pipe(pp) != 0)
            return 1;
        fd = pp[0];
        keep = pp[1];
    }
    sent = send_fds(c, "SHAPE\n", 6, &fd, 1) == 0;
    wait_end(c, kind, sent);
    close(fd);
    if (keep >= 0)
        close(keep);
    return 0;
}

static int serve_nine(int c)
{
    wait_end(c, "nine", 0);
    return 0;
}

int main(int argc, char **argv)
{
    struct sockaddr_un un;
    char full[256];
    int lfd, i, conn = 0;

    if (argc < 3) {
        fprintf(stderr, "usage: bridge_relay_peer DIR NAME [--mode MODE] [--slow-us US] [--limit BYTES] [--stall-at BYTES] [--idle-ms MS]\n");
        return 2;
    }
    for (i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--mode") && i + 1 < argc) opt_mode = argv[++i];
        else if (!strcmp(argv[i], "--slow-us") && i + 1 < argc) opt_slow_us = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--chunk") && i + 1 < argc) opt_chunk = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--limit") && i + 1 < argc) opt_limit = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--stall-at") && i + 1 < argc) opt_stall = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--idle-ms") && i + 1 < argc) opt_idle_ms = atoi(argv[++i]);
        else return 2;
    }
    if (!strcmp(opt_mode, "slow")) {
        opt_chunk = 8192;
        opt_slow_us = 8000;
    }
    opt_fifo = !strcmp(opt_mode, "fifo");
    if (opt_chunk < 1 || opt_chunk > 65536)
        return 2;
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    snprintf(full, sizeof(full), "%s/%s", argv[1], argv[2]);
    unlink(full);
    lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    if (strlen(full) >= sizeof(un.sun_path)) {
        fprintf(stderr, "%s: path too long\n", full);
        return 1;
    }
    memcpy(un.sun_path, full, strlen(full));
    if (bind(lfd, (struct sockaddr *)&un, sizeof(un)) != 0 || listen(lfd, 16) != 0) {
        perror(full);
        return 1;
    }
    chmod(full, 0666);
    printf("{\"fixture\":\"bridge_relay_peer\",\"event\":\"listening\",\"path\":\"%s\",\"pid\":%d,\"mode\":\"%s\"}\n", full, (int)getpid(), opt_mode);
    fflush(stdout);
    while (!stop) {
        struct pollfd p = { lfd, POLLIN, 0 };
        int c, r;

        if (poll(&p, 1, 500) <= 0)
            continue;
        c = accept(lfd, NULL, NULL);
        if (c < 0)
            continue;
        conn++;
        if (!strncmp(opt_mode, "bad-", 4)) r = serve_shape(c, opt_mode + 4);
        else if (!strcmp(opt_mode, "nine")) r = serve_nine(c);
        else r = serve(c);
        ev("\"event\":\"served\",\"conn\":%d,\"rc\":%d", conn, r);
        close(c);
    }
    close(lfd);
    unlink(full);
    return 0;
}
