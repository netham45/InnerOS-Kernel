/*
 * bridge_client.c - client of the socket bridge tests (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md phase (a)).  Portable POSIX: built static for
 * Linux (runs as a guest process through the core) and natively for FreeBSD (the control run against the same peer).  Talks to
 * fixtures/bridge_peer.c's echo server over a path-named AF_UNIX stream socket and verifies every byte.
 *
 *   bridge_client PATH echo BYTES [SEED]     one connection, BYTES of pattern in random chunks, echoed back bit-exact, then a half close
 *   bridge_client PATH churn N               N sequential connections, 64-byte exchange each
 *   bridge_client PATH reset-expect          connect, send, read: the server side is gone, the read must fail with ECONNRESET (never EOF, never hang)
 *   bridge_client PATH hold SECONDS          one connection exchanging a ping every 20 ms until it breaks; reports how it broke
 *   bridge_client PATH chaos SECONDS [SEED]  reconnecting echo loop for SECONDS against a server that is killed and restarted underneath it
 *   bridge_client PATH many N                N simultaneous connections, each exchanged once (endpoint connection cap test)
 *
 * One JSON line on stdout per run: {"fixture":"bridge_client","mode":...,"ok":true|false,...}.  Exit status 0 iff ok.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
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

static const char *path;
static uint32_t seed = 1;

static double now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static unsigned char pat(uint64_t i)
{
    uint64_t x = (i + seed) * 0x9e3779b97f4a7c15ull;

    return (unsigned char)(x >> 53);
}

static uint32_t rng_state = 12345;
static uint32_t rnd(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

static int dial(int *err)
{
    struct sockaddr_un un;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);

    if (fd < 0) {
        *err = errno;
        return -1;
    }
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    strncpy(un.sun_path, path, sizeof(un.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&un, sizeof(un)) != 0) {
        *err = errno;
        close(fd);
        return -1;
    }
    (void)fcntl(fd, F_SETFL, O_NONBLOCK);
    return fd;
}

enum { R_OK_, R_EOF, R_RESET, R_ERR, R_TIMEOUT, R_BAD };

/*
 * Echo `total` bytes of pattern starting at stream offset `base` over fd with random chunking.  *done counts verified echoed bytes.
 * Returns how it ended: R_OK_ (all echoed), R_EOF (read returned 0), R_RESET (ECONNRESET/EPIPE), R_ERR, R_TIMEOUT (nothing moved for 8 s), R_BAD (corruption).
 */
static int echo_bytes(int fd, uint64_t base, uint64_t total, uint64_t *done, int *err)
{
    unsigned char out[65536], in[65536];
    uint64_t sent = 0, got = 0;
    double last = now();

    while (got < total) {
        struct pollfd p = { fd, POLLIN, 0 };
        int moved = 0;

        if (sent < total && sent - got < 200000)
            p.events |= POLLOUT;
        if (poll(&p, 1, 1000) < 0 && errno != EINTR) {
            *err = errno;
            return R_ERR;
        }
        if (p.revents & POLLOUT) {
            size_t n = 1 + rnd() % sizeof(out), i;
            ssize_t w;

            if (n > total - sent)
                n = (size_t)(total - sent);
            for (i = 0; i < n; i++)
                out[i] = pat(base + sent + i);
            w = send(fd, out, n, MSG_NOSIGNAL);
            if (w > 0) {
                sent += (uint64_t)w;
                moved = 1;
            } else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                *err = errno;
                return errno == ECONNRESET || errno == EPIPE ? R_RESET : R_ERR;
            }
        }
        if (p.revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t r = recv(fd, in, sizeof(in), 0);

            if (r > 0) {
                ssize_t i;

                for (i = 0; i < r; i++)
                    if (in[i] != pat(base + got + (uint64_t)i)) {
                        *done = got + (uint64_t)i;
                        return R_BAD;
                    }
                got += (uint64_t)r;
                moved = 1;
            } else if (r == 0) {
                *done = got;
                return R_EOF;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                *done = got;
                *err = errno;
                return errno == ECONNRESET || errno == EPIPE ? R_RESET : R_ERR;
            }
        }
        if (moved)
            last = now();
        else if (now() - last > 8.0) {
            *done = got;
            return R_TIMEOUT;
        }
    }
    *done = got;
    return R_OK_;
}

static const char *what(int r)
{
    static const char *n[] = { "ok", "eof", "reset", "error", "timeout", "corrupt" };

    return n[r];
}

/* After our half close, the server echoes nothing more and closes: a clean EOF is the expected end of an orderly exchange. */
static int drain_eof(int fd, int *err)
{
    double t0 = now();
    unsigned char b[256];

    shutdown(fd, SHUT_WR);
    while (now() - t0 < 8.0) {
        struct pollfd p = { fd, POLLIN, 0 };
        ssize_t r;

        poll(&p, 1, 500);
        r = recv(fd, b, sizeof(b), 0);
        if (r == 0)
            return R_EOF;
        if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            *err = errno;
            return errno == ECONNRESET ? R_RESET : R_ERR;
        }
    }
    return R_TIMEOUT;
}

static int run_echo(uint64_t bytes)
{
    int err = 0, fd = dial(&err), r, e2 = 0, tail;
    uint64_t done = 0;
    double t0 = now(), dt;

    if (fd < 0) {
        printf("{\"fixture\":\"bridge_client\",\"mode\":\"echo\",\"ok\":false,\"stage\":\"connect\",\"errno\":%d}\n", err);
        return 1;
    }
    r = echo_bytes(fd, 0, bytes, &done, &err);
    dt = now() - t0;
    tail = r == R_OK_ ? drain_eof(fd, &e2) : r;
    printf("{\"fixture\":\"bridge_client\",\"mode\":\"echo\",\"ok\":%s,\"bytes\":%llu,\"echoed\":%llu,\"result\":\"%s\",\"errno\":%d,\"after_half_close\":\"%s\",\"seconds\":%.3f,\"mib_per_s\":%.1f}\n",
        r == R_OK_ && tail == R_EOF ? "true" : "false", (unsigned long long)bytes, (unsigned long long)done, what(r), err, what(tail), dt,
        dt > 0 ? (double)done * 2.0 / (1024.0 * 1024.0) / dt : 0.0);
    close(fd);
    return r == R_OK_ && tail == R_EOF ? 0 : 1;
}

static int run_churn(int n)
{
    int i, bad = 0, first_err = 0;
    double t0 = now();

    for (i = 0; i < n; i++) {
        int err = 0, fd = dial(&err), r;
        uint64_t done = 0;

        if (fd < 0) {
            bad++;
            first_err = first_err ? first_err : err;
            continue;
        }
        r = echo_bytes(fd, (uint64_t)i * 64, 64, &done, &err);
        if (r != R_OK_) {
            bad++;
            first_err = first_err ? first_err : (err ? err : -r);
        }
        close(fd);
    }
    printf("{\"fixture\":\"bridge_client\",\"mode\":\"churn\",\"ok\":%s,\"connections\":%d,\"bad\":%d,\"first_error\":%d,\"seconds\":%.3f}\n",
        bad == 0 ? "true" : "false", n, bad, first_err, now() - t0);
    return bad != 0;
}

static int run_reset_expect(void)
{
    int err = 0, fd = dial(&err), r;
    uint64_t done = 0;
    unsigned char b[16];

    if (fd < 0) {
        printf("{\"fixture\":\"bridge_client\",\"mode\":\"reset-expect\",\"ok\":false,\"stage\":\"connect\",\"errno\":%d}\n", err);
        return 1;
    }
    memset(b, 7, sizeof(b));
    (void)!send(fd, b, sizeof(b), MSG_NOSIGNAL);
    r = echo_bytes(fd, 100, 16, &done, &err);
    printf("{\"fixture\":\"bridge_client\",\"mode\":\"reset-expect\",\"ok\":%s,\"result\":\"%s\",\"errno\":%d,\"echoed\":%llu}\n",
        r == R_RESET ? "true" : "false", what(r), err, (unsigned long long)done);
    close(fd);
    return r != R_RESET;
}

static int run_hold(double seconds)
{
    int err = 0, fd = dial(&err), r = R_OK_;
    uint64_t pings = 0, done;
    double t0 = now();

    if (fd < 0) {
        printf("{\"fixture\":\"bridge_client\",\"mode\":\"hold\",\"ok\":false,\"stage\":\"connect\",\"errno\":%d}\n", err);
        return 1;
    }
    while (now() - t0 < seconds) {
        r = echo_bytes(fd, pings * 8, 8, &done, &err);
        if (r != R_OK_)
            break;
        pings++;
        usleep(20000);
    }
    printf("{\"fixture\":\"bridge_client\",\"mode\":\"hold\",\"ok\":true,\"survived\":%s,\"pings\":%llu,\"end\":\"%s\",\"errno\":%d,\"seconds\":%.3f}\n",
        r == R_OK_ ? "true" : "false", (unsigned long long)pings, what(r), err, now() - t0);
    close(fd);
    return 0;
}

static int run_chaos(double seconds)
{
    unsigned long conns = 0, connect_fail = 0, ok_full = 0, reset = 0, eof = 0, timeouts = 0, corrupt = 0, other = 0, bytes = 0;
    double t0 = now();
    int err;

    while (now() - t0 < seconds) {
        int fd = dial(&err);
        uint64_t base = 0;

        if (fd < 0) {
            connect_fail++;
            usleep(20000);
            continue;
        }
        conns++;
        for (;;) {
            uint64_t n = 1 + rnd() % 150000, done = 0;
            int r = echo_bytes(fd, base, n, &done, &err);

            bytes += (unsigned long)done;
            if (r == R_OK_) {
                ok_full++;
                base += n;
                if (now() - t0 >= seconds)
                    break;
                continue;
            }
            if (r == R_RESET) reset++;
            else if (r == R_EOF) eof++;
            else if (r == R_TIMEOUT) timeouts++;
            else if (r == R_BAD) corrupt++;
            else other++;
            break;
        }
        close(fd);
    }
    /* ok: no corruption and no hang.  EOF is counted separately: the server died mid-exchange and the bridge must have said ECONNRESET. */
    printf("{\"fixture\":\"bridge_client\",\"mode\":\"chaos\",\"ok\":%s,\"connections\":%lu,\"connect_fail\":%lu,\"exchanges\":%lu,\"reset\":%lu,\"eof\":%lu,\"timeouts\":%lu,\"corrupt\":%lu,\"other\":%lu,\"bytes\":%lu}\n",
        corrupt == 0 && timeouts == 0 && eof == 0 && conns > 0 ? "true" : "false", conns, connect_fail, ok_full, reset, eof, timeouts, corrupt, other, bytes);
    return !(corrupt == 0 && timeouts == 0 && eof == 0 && conns > 0);
}

static int run_many(int n)
{
    int *fds = calloc((size_t)n, sizeof(int)), i, good = 0, reset = 0, other = 0, err;

    for (i = 0; i < n; i++) {
        fds[i] = dial(&err);
        if (fds[i] < 0)
            other++;
    }
    for (i = 0; i < n; i++) {
        uint64_t done = 0;
        int r;

        if (fds[i] < 0)
            continue;
        r = echo_bytes(fds[i], (uint64_t)i, 32, &done, &err);
        if (r == R_OK_)
            good++;
        else if (r == R_RESET)
            reset++;
        else
            other++;
    }
    for (i = 0; i < n; i++)
        if (fds[i] >= 0)
            close(fds[i]);
    printf("{\"fixture\":\"bridge_client\",\"mode\":\"many\",\"ok\":true,\"requested\":%d,\"good\":%d,\"reset\":%d,\"other\":%d}\n", n, good, reset, other);
    free(fds);
    return 0;
}

int main(int argc, char **argv)
{
    const char *mode;

    if (argc < 3) {
        fprintf(stderr, "usage: bridge_client PATH {echo BYTES|churn N|reset-expect|hold SEC|chaos SEC|many N} [SEED]\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    path = argv[1];
    mode = argv[2];
    rng_state = 12345u + (uint32_t)getpid();
    if (!strcmp(mode, "echo") && argc >= 4) {
        if (argc >= 5)
            seed = (uint32_t)strtoul(argv[4], NULL, 0);
        return run_echo(strtoull(argv[3], NULL, 0));
    }
    if (!strcmp(mode, "churn") && argc >= 4)
        return run_churn(atoi(argv[3]));
    if (!strcmp(mode, "reset-expect"))
        return run_reset_expect();
    if (!strcmp(mode, "hold") && argc >= 4)
        return run_hold(atof(argv[3]));
    if (!strcmp(mode, "chaos") && argc >= 4) {
        if (argc >= 5)
            seed = (uint32_t)strtoul(argv[4], NULL, 0);
        return run_chaos(atof(argv[3]));
    }
    if (!strcmp(mode, "many") && argc >= 4)
        return run_many(atoi(argv[3]));
    fprintf(stderr, "bad arguments\n");
    return 2;
}
