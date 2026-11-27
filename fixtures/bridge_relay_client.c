/*
 * bridge_relay_client.c - guest client of fixtures/bridge_relay_peer.c: pipes over the socket bridge (B9b pipe relay).  Static Linux binary in the guest;
 * the descriptors it sends or receives are real Linux pipe ends, the bridge copies the bytes to / from the FreeBSD server (see the protocol in bridge_relay_peer.c).
 *
 *   bridge_relay_client PATH MODE [--size BYTES] [--seed N] [--rounds N] [--hold-ms MS] [--idle-ms MS] [--tolerate]
 *
 * MODE
 *   tg      send the WRITE end of a Linux pipe ("TG"), read the READ end to EOF: byte-exact against pat(seed, i), EOF, SHA-256 (bytes flow server -> guest)
 *   rd      send the READ end of a Linux pipe ("RD"), write --size bytes into the write end, close; the server reads to EOF (bytes flow guest -> server)
 *   ts      ask the server for a pipe ("TS"): it sends its FreeBSD pipe WRITE end, we get a Linux pipe write end, write --size bytes, close; the server reads to EOF
 *   both    --rounds rounds on ONE connection of two concurrent relays each ("BOTH": a guest-sent pipe written by the server while a server-sent pipe is written by
 *           us; one poll loop, both directions in flight at once)
 *   rclose  `ts` against a server that closes its read end after --limit bytes (peer flag): we must get EPIPE (SIGPIPE is ignored: nothing may kill us or hang),
 *           print the event row "epipe", hold the connection idle --hold-ms, then the same connection must still work (PING/PONG and a byte-exact 4096-byte `ts`)
 *   nine    send NINE pipe write ends in one message: the bridge must reset the connection (per-connection relay limit 8)
 *   bad     connect and wait: the server sends a descriptor of a shape the bridge refuses (socket / regular file with content): the connection must be reset, no descriptor arrives
 * --tolerate: the run is expected to end early (peer killed / stalled): ok means only "did not hang" (no idle timeout); the numbers say what happened.
 * One JSON row per run (fixture bridge_relay_client).  Never hangs: every poll has --idle-ms (default 25000) of patience.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define NOBAD UINT64_MAX
#define MAXFDS 16

static int opt_idle_ms = 25000;

static void close_all_fds(const int *fds, int n)
{
    int i;

    for (i = 0; i < n; i++)
        close(fds[i]);
}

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
    uint64_t wsize, wdone, rexp, rdone, bad_at;
    uint32_t wseed, rseed;
    struct sha ws, rs;
    int werr, rerr, reof, timed_out;
};

static void xs_init(struct xs *x)
{
    memset(x, 0, sizeof(*x));
    x->wfd = x->rfd = -1;
    x->rexp = NOBAD;
    x->bad_at = NOBAD;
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
        int wact = x->wfd >= 0 && !x->werr && x->wdone < x->wsize;
        int ract = x->rfd >= 0 && !x->rerr && !x->reof;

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
            ssize_t g = read(x->rfd, buf, sizeof(buf));

            if (g > 0) {
                ssize_t i;

                for (i = 0; i < g && x->bad_at == NOBAD; i++)
                    if (buf[i] != pat(x->rseed, x->rdone + (uint64_t)i))
                        x->bad_at = x->rdone + (uint64_t)i;
                sha_update(&x->rs, buf, (size_t)g);
                x->rdone += (uint64_t)g;
            } else if (g == 0) {
                x->reof = 1;
            } else if (errno != EAGAIN && errno != EINTR) {
                x->rerr = errno;
            }
        }
    }
}

static long long bad_json(const struct xs *x) { return x->bad_at == NOBAD ? -1LL : (long long)x->bad_at; }
static int rx_ok(const struct xs *x) { return x->reof && !x->rerr && !x->timed_out && x->bad_at == NOBAD && (x->rexp == NOBAD || x->rdone == x->rexp); }

/* close whatever the engine left open (it closes a write descriptor itself the moment its last byte is written: that is the EOF the other side waits for) */
static void xs_close(struct xs *x)
{
    if (x->wfd >= 0)
        close(x->wfd);
    if (x->rfd >= 0)
        close(x->rfd);
    x->wfd = x->rfd = -1;
}

/* ---------- the connection ---------- */

static int s_fd = -1;
static unsigned long long opt_size = 1 << 20, opt_seed = 1, opt_rounds = 3, opt_hold_ms;
static int opt_tolerate;

static void row_open(const char *mode)
{
    printf("{\"fixture\":\"bridge_relay_client\",\"mode\":\"%s\",", mode);
}

static void row_close(void)
{
    printf("}\n");
    fflush(stdout);
}

static void event(const char *name, unsigned long long a, unsigned long long b, int err)
{
    printf("{\"fixture\":\"bridge_relay_event\",\"event\":\"%s\",\"a\":%llu,\"b\":%llu,\"errno\":%d}\n", name, a, b, err);
    fflush(stdout);
}

static int fail_row(const char *mode, const char *stage, int err)
{
    row_open(mode);
    printf("\"ok\":false,\"stage\":\"%s\",\"errno\":%d", stage, err);
    row_close();
    return 1;
}

/* the peer's one reply line "WORD a b c ..." (pointer to the text after the word) */
static int peer_reply(const char *word, char *l, size_t cap, const char **rest, int ms)
{
    int fds[MAXFDS], nf, n = recv_line(s_fd, l, cap, fds, &nf, ms);
    size_t k = strlen(word);

    close_all_fds(fds, nf);
    if (n < 0 || strncmp(l, word, k) || l[k] != ' ')
        return 0;
    *rest = l + k + 1;
    return 1;
}

static int mode_tg(void)
{
    struct xs x;
    int p[2];
    char l[200], sha[65], psha[65] = "";
    const char *rest;
    unsigned long long pw = 0;
    int perr = -1, peer, ok, match;
    uint64_t t0 = now_ms();

    if (pipe(p) != 0)
        return fail_row("tg", "pipe", errno);
    snprintf(l, sizeof(l), "TG %llu %llu\n", opt_size, opt_seed);
    if (send_fds(s_fd, l, strlen(l), &p[1], 1) != 0)
        return fail_row("tg", "send", errno);
    close(p[1]);
    xs_init(&x);
    x.rfd = p[0];
    x.rexp = opt_size;
    x.rseed = (uint32_t)opt_seed;
    xfer(&x);
    xs_close(&x);
    sha_hex(&x.rs, sha);
    peer = peer_reply("TGDONE", l, sizeof(l), &rest, x.timed_out ? 2000 : 20000) && sscanf(rest, "%llu %64s %d", &pw, psha, &perr) == 3;
    match = peer && !strcmp(sha, psha) && pw == x.rdone;
    ok = opt_tolerate ? !x.timed_out : rx_ok(&x) && match && perr == 0;
    row_open("tg");
    printf("\"ok\":%s,\"size\":%llu,\"bytes\":%llu,\"eof\":%d,\"errno\":%d,\"mismatch_at\":%lld,\"sha256\":\"%s\",\"peer\":%d,\"peer_written\":%llu,\"peer_sha256\":\"%s\",\"peer_errno\":%d,\"sha_match\":%d,\"timed_out\":%d,\"ms\":%llu",
           ok ? "true" : "false", opt_size, (unsigned long long)x.rdone, x.reof, x.rerr, bad_json(&x), sha, peer, pw, psha, perr, match, x.timed_out, (unsigned long long)(now_ms() - t0));
    row_close();
    return 0;
}

/* we write into a descriptor, the peer reads it: mode rd (our own pipe's write end, the read end was sent) and ts (the pipe the peer sent) */
static int finish_write(const char *mode, struct xs *x, const char *word, uint64_t t0)
{
    char l[200], sha[65], psha[65] = "";
    const char *rest;
    unsigned long long pr = 0;
    int pok = 0, pbad = 0, peof = 0, perr = 0, peer, ok, match;

    sha_hex(&x->ws, sha);
    peer = peer_reply(word, l, sizeof(l), &rest, x->timed_out || x->werr ? 3000 : 20000) && sscanf(rest, "%llu %64s %d %d %d %d", &pr, psha, &pok, &pbad, &peof, &perr) == 6;
    match = peer && !strcmp(sha, psha) && pr == x->wdone;
    ok = opt_tolerate ? !x->timed_out : !x->werr && !x->timed_out && x->wdone == opt_size && peer && pok == 1 && match && peof == 1;
    row_open(mode);
    printf("\"ok\":%s,\"size\":%llu,\"bytes\":%llu,\"errno\":%d,\"sha256\":\"%s\",\"peer\":%d,\"peer_read\":%llu,\"peer_sha256\":\"%s\",\"peer_ok\":%d,\"peer_bad_at\":%d,\"peer_eof\":%d,\"peer_errno\":%d,\"sha_match\":%d,\"timed_out\":%d,\"ms\":%llu",
           ok ? "true" : "false", opt_size, (unsigned long long)x->wdone, x->werr, sha, peer, pr, psha, pok, pbad, peof, perr, match, x->timed_out, (unsigned long long)(now_ms() - t0));
    row_close();
    return 0;
}

static int mode_rd(void)
{
    struct xs x;
    int p[2];
    char l[200];
    uint64_t t0 = now_ms();

    if (pipe(p) != 0)
        return fail_row("rd", "pipe", errno);
    snprintf(l, sizeof(l), "RD %llu %llu\n", opt_size, opt_seed);
    if (send_fds(s_fd, l, strlen(l), &p[0], 1) != 0)
        return fail_row("rd", "send", errno);
    close(p[0]);
    xs_init(&x);
    x.wfd = p[1];
    x.wsize = opt_size;
    x.wseed = (uint32_t)opt_seed;
    xfer(&x);
    xs_close(&x);
    return finish_write("rd", &x, "RDDONE", t0);
}

/* ask for a pipe: returns the write end (>= 0) or -errno-ish (-1) */
static int get_pipe(const char *req, unsigned long long size, unsigned long long seed, const char *word)
{
    char l[200];
    int fds[MAXFDS], nf, n, i, fd = -1;

    snprintf(l, sizeof(l), "%s %llu %llu\n", req, size, seed);
    if (send_fds(s_fd, l, strlen(l), NULL, 0) != 0)
        return -1;
    n = recv_line(s_fd, l, sizeof(l), fds, &nf, 20000);
    if (n >= 0 && !strcmp(l, word) && nf >= 1)
        fd = fds[0];
    for (i = (fd >= 0); i < nf; i++)
        close(fds[i]);
    return fd;
}

static int mode_ts(void)
{
    struct xs x;
    int w;
    uint64_t t0 = now_ms();

    w = get_pipe("TS", opt_size, opt_seed, "TSPIPE");
    if (w < 0)
        return fail_row("ts", "pipe-from-peer", errno);
    xs_init(&x);
    x.wfd = w;
    x.wsize = opt_size;
    x.wseed = (uint32_t)opt_seed;
    xfer(&x);
    xs_close(&x);
    return finish_write("ts", &x, "TSDONE", t0);
}

static int mode_both(void)
{
    unsigned long long r, ok_rounds = 0, bytes_rx = 0, bytes_tx = 0;
    uint64_t t0 = now_ms();
    int first_err = 0;

    for (r = 0; r < opt_rounds; r++) {
        struct xs x;
        int p[2], w, fds[MAXFDS], nf, n, ok = 0;
        char l[256], rsha[65], wsha[65], prsha[65] = "", pwsha[65] = "";
        unsigned long long pr = 0, pw = 0, S = opt_seed + 7 * r;
        int pok = 0;

        if (pipe(p) != 0)
            return fail_row("both", "pipe", errno);
        snprintf(l, sizeof(l), "BOTH %llu %llu\n", opt_size, S);
        if (send_fds(s_fd, l, strlen(l), &p[1], 1) != 0)
            return fail_row("both", "send", errno);
        close(p[1]);
        n = recv_line(s_fd, l, sizeof(l), fds, &nf, 20000);
        if (n < 0 || strcmp(l, "BOTHPIPE") || nf < 1) {
            close(p[0]);
            return fail_row("both", "pipe-from-peer", n < 0 ? -n : 0);
        }
        w = fds[0];
        xs_init(&x);
        x.wfd = w;
        x.wsize = opt_size;
        x.wseed = (uint32_t)S + 1;
        x.rfd = p[0];
        x.rexp = opt_size;
        x.rseed = (uint32_t)S;
        xfer(&x);
        xs_close(&x);
        sha_hex(&x.rs, rsha);
        sha_hex(&x.ws, wsha);
        n = recv_line(s_fd, l, sizeof(l), fds, &nf, x.timed_out || x.werr ? 3000 : 20000);
        close_all_fds(fds, nf);
        if (n >= 0 && !strncmp(l, "BOTHDONE ", 9) && sscanf(l + 9, "%llu %64s %llu %64s %d", &pr, prsha, &pw, pwsha, &pok) == 5)
            ok = rx_ok(&x) && !x.werr && x.wdone == opt_size && pok == 1 && pr == opt_size && pw == opt_size && !strcmp(prsha, wsha) && !strcmp(pwsha, rsha);
        if (ok)
            ok_rounds++;
        else if (!first_err)
            first_err = x.timed_out ? 1 : x.werr ? x.werr : x.rerr ? x.rerr : (int)(r + 100);
        bytes_rx += x.rdone;
        bytes_tx += x.wdone;
    }
    row_open("both");
    printf("\"ok\":%s,\"rounds\":%llu,\"rounds_ok\":%llu,\"size\":%llu,\"bytes_rx\":%llu,\"bytes_tx\":%llu,\"first_err\":%d,\"ms\":%llu",
           ok_rounds == opt_rounds ? "true" : "false", opt_rounds, ok_rounds, opt_size, bytes_rx, bytes_tx, first_err, (unsigned long long)(now_ms() - t0));
    row_close();
    return 0;
}

static int mode_rclose(void)
{
    struct xs x, y;
    int w, w2, pong = 0, fok = 0, fds[MAXFDS], nf, n;
    char l[200], sha[65], psha[65] = "";
    const char *rest = NULL;
    unsigned long long closed_at = 0, pr = 0;
    int pok = 0, pbad = 0, peof = 0, perr = 0, closed_line;
    uint64_t t0 = now_ms(), waited = 0;

    w = get_pipe("TS", opt_size, opt_seed, "TSPIPE");
    if (w < 0)
        return fail_row("rclose", "pipe-from-peer", errno);
    xs_init(&x);
    x.wfd = w;
    x.wsize = opt_size;
    x.wseed = (uint32_t)opt_seed;
    xfer(&x);
    xs_close(&x);
    closed_line = peer_reply("TSCLOSED", l, sizeof(l), &rest, 15000) && sscanf(rest, "%llu", &closed_at) == 1;
    event("epipe", x.wdone, closed_at, x.werr);
    while (waited < opt_hold_ms) {
        poll(NULL, 0, 100);
        waited += 100;
    }
    /* the connection must still work */
    if (send_fds(s_fd, "PING\n", 5, NULL, 0) == 0) {
        n = recv_line(s_fd, l, sizeof(l), fds, &nf, 15000);
        close_all_fds(fds, nf);
        pong = n >= 0 && !strcmp(l, "PONG");
    }
    w2 = pong ? get_pipe("TS", 4096, opt_seed + 1, "TSPIPE") : -1;
    if (w2 >= 0) {
        xs_init(&y);
        y.wfd = w2;
        y.wsize = 4096;
        y.wseed = (uint32_t)opt_seed + 1;
        xfer(&y);
        xs_close(&y);
        sha_hex(&y.ws, sha);
        if (peer_reply("TSDONE", l, sizeof(l), &rest, 15000) && sscanf(rest, "%llu %64s %d %d %d %d", &pr, psha, &pok, &pbad, &peof, &perr) == 6)
            fok = !y.werr && y.wdone == 4096 && pr == 4096 && pok == 1 && !strcmp(sha, psha);
    }
    (void)!write(s_fd, "BYE\n", 4);
    row_open("rclose");
    printf("\"ok\":%s,\"size\":%llu,\"written\":%llu,\"epipe\":%d,\"errno\":%d,\"timed_out\":%d,\"peer_closed\":%d,\"peer_closed_at\":%llu,\"pong\":%d,\"follow_ok\":%d,\"ms\":%llu",
           !x.timed_out && x.werr == EPIPE && closed_line && pong && fok ? "true" : "false", opt_size, (unsigned long long)x.wdone, x.werr == EPIPE, x.werr, x.timed_out,
           closed_line, closed_at, pong, fok, (unsigned long long)(now_ms() - t0));
    row_close();
    return 0;
}

static int mode_nine(void)
{
    int p[9][2], fds[9], i, rc, send_errno = 0, n, nf, rfds[MAXFDS];
    char l[64];

    for (i = 0; i < 9; i++) {
        if (pipe(p[i]) != 0)
            return fail_row("nine", "pipe", errno);
        fds[i] = p[i][1];
    }
    rc = send_fds(s_fd, "NINE\n", 5, fds, 9);
    send_errno = rc ? errno : 0;
    n = recv_line(s_fd, l, sizeof(l), rfds, &nf, 10000);
    close_all_fds(rfds, nf);
    for (i = 0; i < 9; i++) {
        close(p[i][0]);
        close(p[i][1]);
    }
    row_open("nine");
    printf("\"ok\":%s,\"send_rc\":%d,\"send_errno\":%d,\"recv\":%d,\"recv_errno\":%d,\"reset\":%d", n == -1 || n == -3 ? "true" : "false", rc, send_errno, n, n == -3 ? errno : 0,
           n == -1 || n == -3);
    row_close();
    return 0;
}

static int mode_bad(void)
{
    char l[64];
    int fds[MAXFDS], nf, n, err;

    n = recv_line(s_fd, l, sizeof(l), fds, &nf, 12000);
    err = n == -3 ? errno : 0;
    close_all_fds(fds, nf);
    row_open("bad");
    printf("\"ok\":%s,\"recv\":%d,\"recv_errno\":%d,\"got_fd\":%d,\"reset\":%d", n == -1 || n == -3 ? "true" : "false", n, err, nf, n == -1 || n == -3);
    row_close();
    return 0;
}

int main(int argc, char **argv)
{
    struct sockaddr_un un;
    const char *mode;
    int i, rc;

    if (argc < 3) {
        fprintf(stderr, "usage: bridge_relay_client PATH MODE [--size N] [--seed N] [--rounds N] [--hold-ms MS] [--idle-ms MS] [--tolerate]\n");
        return 2;
    }
    mode = argv[2];
    for (i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--size") && i + 1 < argc) opt_size = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc) opt_seed = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--rounds") && i + 1 < argc) opt_rounds = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--hold-ms") && i + 1 < argc) opt_hold_ms = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--idle-ms") && i + 1 < argc) opt_idle_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--tolerate")) opt_tolerate = 1;
        else return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    s_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    snprintf(un.sun_path, sizeof(un.sun_path), "%s", argv[1]);
    if (connect(s_fd, (struct sockaddr *)&un, sizeof(un)) != 0)
        return fail_row(mode, "connect", errno);
    if (!strcmp(mode, "tg")) rc = mode_tg();
    else if (!strcmp(mode, "rd")) rc = mode_rd();
    else if (!strcmp(mode, "ts")) rc = mode_ts();
    else if (!strcmp(mode, "both")) rc = mode_both();
    else if (!strcmp(mode, "rclose")) rc = mode_rclose();
    else if (!strcmp(mode, "nine")) rc = mode_nine();
    else if (!strcmp(mode, "bad")) rc = mode_bad();
    else return 2;
    if (rc == 0 && strcmp(mode, "rclose"))
        (void)!write(s_fd, "BYE\n", 4);
    close(s_fd);
    return 0;
}
