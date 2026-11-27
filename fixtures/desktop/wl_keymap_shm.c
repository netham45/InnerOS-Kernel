/*
 * wl_keymap_shm.c - an SHM-touching Wayland client over the raw wire protocol (no libwayland), static x86-64.  The shared memory it touches is IMPORTED by the bridge: the compositor
 * sends wl_keyboard.keymap (a file descriptor, an shm object) to every client that asks for the seat's keyboard, the bridge turns it into a window slot, and this program maps it
 * read-only and keeps reading every page.  When the OUTER compositor dies the bridge revokes the slot and resets the connection (plan 3.14 (2)): the next touch must take SIGBUS and the
 * socket must report ECONNRESET (never a plain EOF).
 *
 *   wl_keymap_shm SOCKET_PATH [--hold-ms N] [--wait-ms N]     bind wl_seat, get the keyboard, mmap the keymap, touch it until SIGBUS (or N ms: exit 3 "survived")
 *   wl_keymap_shm SOCKET_PATH --probe [--wait-ms N]           connect + wl_display.get_registry + sync: one JSON line, exit 0 iff the round trip worked within N ms (default 2000)
 *
 * JSON lines (fixture wl_keymap_shm): {"event":"ready","size":N,"sum":S,"connect_ms":M} once the keymap is mapped and read; {"event":"conn_error","errno":"ECONNRESET"|"EOF"} when
 * the socket reports an error; {"event":"sigbus","reset_seen":0|1,"eof_seen":0|1,"sock_errno":"..","after_ms":N} from the SIGBUS handler (which then re-raises the signal: the exit status is 128+7);
 * {"event":"no_keymap"} (exit 4: the seat has no keyboard, nothing to import), {"event":"mmap_failed","errno":N} (exit 5), {"event":"survived",...} (exit 3).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_reset_seen, g_eof_seen;
static volatile int g_fd = -1;
static volatile uint64_t g_ready_ms;

static uint64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static const char *errname(int e)
{
    switch (e) {
    case ECONNRESET: return "ECONNRESET";
    case ECONNREFUSED: return "ECONNREFUSED";
    case ENOENT: return "ENOENT";
    case EPIPE: return "EPIPE";
    case ETIMEDOUT: return "ETIMEDOUT";
    case 0: return "EOF";
    default: return "EOTHER";
    }
}

static void on_sigbus(int sig)
{
    char buf[200], drain[4096];
    int n, i, err = 0;

    /* the bridge revokes the window slots and resets the connection in one teardown: the fault can come before this program polled the socket, so ask the socket now (async-signal-safe) */
    for (i = 0; i < 64 && !g_reset_seen && !g_eof_seen && g_fd >= 0; i++) {
        ssize_t r = recv(g_fd, drain, sizeof(drain), MSG_DONTWAIT);

        if (r == 0) {
            g_eof_seen = 1;
        } else if (r < 0) {
            err = errno;
            if (err == ECONNRESET)
                g_reset_seen = 1;
            if (err != EINTR)
                break;
        }
    }
    n = snprintf(buf, sizeof(buf), "{\"fixture\":\"wl_keymap_shm\",\"event\":\"sigbus\",\"reset_seen\":%d,\"eof_seen\":%d,\"sock_errno\":\"%s\",\"after_ms\":%llu}\n", (int)g_reset_seen,
                 (int)g_eof_seen, errname(err), (unsigned long long)(now_ms() - g_ready_ms));

    if (n > 0 && write(1, buf, (size_t)n) < 0)
        _exit(99);
    signal(sig, SIG_DFL);
    raise(sig);
}

struct stream { int fd; uint8_t buf[8192]; size_t len; int fds[8]; int nfds; };

/* One recvmsg: appends bytes and any passed descriptors.  Returns bytes (> 0), 0 on EOF, -errno on error, -EAGAIN when nothing is there. */
static ssize_t pull(struct stream *s, int flags)
{
    uint8_t cb[CMSG_SPACE(sizeof(int) * 8)];
    struct iovec v = { s->buf + s->len, sizeof(s->buf) - s->len };
    struct msghdr mh;
    struct cmsghdr *c;
    ssize_t n;

    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &v; mh.msg_iovlen = 1; mh.msg_control = cb; mh.msg_controllen = sizeof(cb);
    n = recvmsg(s->fd, &mh, flags | MSG_CMSG_CLOEXEC);
    if (n < 0)
        return -errno;
    for (c = CMSG_FIRSTHDR(&mh); c != NULL; c = CMSG_NXTHDR(&mh, c))
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            size_t k, cnt = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);

            for (k = 0; k < cnt && s->nfds < 8; k++)
                memcpy(&s->fds[s->nfds++], CMSG_DATA(c) + k * sizeof(int), sizeof(int));
        }
    s->len += (size_t)n;
    return n;
}

static void put32(uint8_t *p, size_t *n, uint32_t v) { memcpy(p + *n, &v, 4); *n += 4; }

static int send_req(int fd, uint32_t obj, uint32_t opcode, const uint8_t *args, size_t alen)
{
    uint8_t m[256];
    size_t n = 0;

    put32(m, &n, obj);
    put32(m, &n, (uint32_t)((8 + alen) << 16) | opcode);
    memcpy(m + n, args, alen);
    return send(fd, m, 8 + alen, MSG_NOSIGNAL) == (ssize_t)(8 + alen) ? 0 : -1;
}

static int connect_to(const char *path, int *err)
{
    struct sockaddr_un a;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, path, sizeof(a.sun_path) - 1);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
        *err = errno;
        if (fd >= 0)
            close(fd);
        return -1;
    }
    return fd;
}

struct events { uint32_t seat_name, seat_version, caps; int have_seat, have_caps, done, keymap_fd_pending; uint32_t keymap_size; int keymap_fd; };

/* Parse every complete message in the stream buffer; the object ids are fixed by this program: 2 registry, 3 sync callback, 4 seat, 5 keyboard. */
static void parse(struct stream *s, struct events *ev)
{
    size_t off = 0;

    while (s->len - off >= 8) {
        uint32_t obj, w1, size, op;

        memcpy(&obj, s->buf + off, 4);
        memcpy(&w1, s->buf + off + 4, 4);
        size = w1 >> 16; op = w1 & 0xffff;
        if (size < 8 || size > sizeof(s->buf) || s->len - off < size)
            break;
        if (obj == 2 && op == 0 && size >= 20) {            /* wl_registry.global(name, interface, version) */
            uint32_t name, slen, version;

            memcpy(&name, s->buf + off + 8, 4);
            memcpy(&slen, s->buf + off + 12, 4);
            if (slen > 0 && 16 + slen + 4 <= size) {
                memcpy(&version, s->buf + off + 16 + ((slen + 3) & ~3u), 4);
                if (!strncmp((const char *)s->buf + off + 16, "wl_seat", slen) && !ev->have_seat) {
                    ev->seat_name = name; ev->seat_version = version; ev->have_seat = 1;
                }
            }
        } else if (obj == 3 && op == 0) {
            ev->done = 1;
        } else if (obj == 4 && op == 0 && size >= 12) {     /* wl_seat.capabilities */
            memcpy(&ev->caps, s->buf + off + 8, 4);
            ev->have_caps = 1;
        } else if (obj == 5 && op == 0 && size >= 16) {     /* wl_keyboard.keymap(format, fd, size) */
            memcpy(&ev->keymap_size, s->buf + off + 12, 4);
            if (s->nfds > 0) {
                ev->keymap_fd = s->fds[0];
                memmove(s->fds, s->fds + 1, sizeof(int) * (size_t)(s->nfds - 1));
                s->nfds--;
                ev->keymap_fd_pending = 1;
            }
        }
        off += size;
    }
    memmove(s->buf, s->buf + off, s->len - off);
    s->len -= off;
}

static int wait_readable(int fd, int ms)
{
    struct pollfd p = { fd, POLLIN, 0 };

    return poll(&p, 1, ms);
}

static int send_registry_and_sync(int fd)
{
    uint8_t a[8];
    size_t n = 0;

    put32(a, &n, 2);                                        /* wl_display.get_registry(new_id 2) */
    if (send_req(fd, 1, 1, a, n))
        return -1;
    n = 0;
    put32(a, &n, 3);                                        /* wl_display.sync(new_id 3) */
    return send_req(fd, 1, 0, a, n);
}

static int bind_seat(int fd, const struct events *ev)
{
    uint8_t a[64];
    size_t n = 0;
    uint32_t version = ev->seat_version > 5 ? 5 : ev->seat_version;

    put32(a, &n, ev->seat_name);
    put32(a, &n, 8);                                        /* "wl_seat\0" */
    memcpy(a + n, "wl_seat\0", 8); n += 8;
    put32(a, &n, version);
    put32(a, &n, 4);                                        /* the seat is object 4 */
    return send_req(fd, 2, 0, a, n);
}

int main(int argc, char **argv)
{
    struct stream s;
    struct events ev;
    const char *path = argc > 1 ? argv[1] : NULL;
    int probe = 0, wait_ms = 2000, hold_ms = 60000, fd, err = 0, got_keyboard = 0, i;
    uint64_t t0 = now_ms(), deadline;
    uint8_t *map;
    uint64_t connect_ms;

    if (path == NULL) {
        fprintf(stderr, "usage: wl_keymap_shm SOCKET_PATH [--probe] [--hold-ms N] [--wait-ms N]\n");
        return 64;
    }
    for (i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--probe"))
            probe = 1;
        else if (i + 1 < argc && !strcmp(argv[i], "--wait-ms"))
            wait_ms = atoi(argv[++i]);
        else if (i + 1 < argc && !strcmp(argv[i], "--hold-ms"))
            hold_ms = atoi(argv[++i]);
    }
    if (!probe && wait_ms == 2000)
        wait_ms = 30000;                                    /* the seat may gain its keyboard (the controller's virtual keyboard) after this client connected */
    memset(&s, 0, sizeof(s));
    memset(&ev, 0, sizeof(ev));
    fd = connect_to(path, &err);
    connect_ms = now_ms() - t0;
    if (fd < 0) {
        printf("{\"fixture\":\"wl_keymap_shm\",\"mode\":\"%s\",\"ok\":false,\"stage\":\"connect\",\"errno\":\"%s\",\"connect_ms\":%llu}\n", probe ? "probe" : "hold", errname(err),
               (unsigned long long)connect_ms);
        return 2;
    }
    s.fd = fd;
    g_fd = fd;
    if (send_registry_and_sync(fd)) {
        printf("{\"fixture\":\"wl_keymap_shm\",\"mode\":\"%s\",\"ok\":false,\"stage\":\"send\",\"errno\":\"%s\",\"connect_ms\":%llu}\n", probe ? "probe" : "hold", errname(errno),
               (unsigned long long)connect_ms);
        return 2;
    }
    deadline = t0 + (uint64_t)wait_ms;
    while (!ev.done && now_ms() < deadline) {
        ssize_t n;

        if (wait_readable(fd, 100) <= 0)
            continue;
        n = pull(&s, 0);
        if (n <= 0) {
            printf("{\"fixture\":\"wl_keymap_shm\",\"mode\":\"%s\",\"ok\":false,\"stage\":\"roundtrip\",\"errno\":\"%s\",\"connect_ms\":%llu,\"elapsed_ms\":%llu}\n", probe ? "probe" : "hold",
                   errname(n == 0 ? 0 : (int)-n), (unsigned long long)connect_ms, (unsigned long long)(now_ms() - t0));
            return 2;
        }
        parse(&s, &ev);
    }
    if (probe) {
        printf("{\"fixture\":\"wl_keymap_shm\",\"mode\":\"probe\",\"ok\":%s,\"connect_ms\":%llu,\"roundtrip_ms\":%llu,\"seat\":%d}\n", ev.done ? "true" : "false", (unsigned long long)connect_ms,
               (unsigned long long)(now_ms() - t0), ev.have_seat);
        return ev.done ? 0 : 2;
    }
    if (!ev.have_seat || bind_seat(fd, &ev)) {
        printf("{\"event\":\"no_keymap\",\"fixture\":\"wl_keymap_shm\",\"why\":\"no wl_seat\"}\n");
        return 4;
    }
    /* seat capabilities, then the keyboard (asked once, as soon as the seat has one), then its keymap */
    while (!ev.keymap_fd_pending && now_ms() < deadline) {
        ssize_t n;

        if (ev.have_caps && (ev.caps & 2u) && !got_keyboard) {
            uint8_t a[4];
            size_t k = 0;

            put32(a, &k, 5);                                /* wl_seat.get_keyboard(new_id 5) */
            if (send_req(fd, 4, 1, a, k) == 0)
                got_keyboard = 1;
        }
        if (wait_readable(fd, 100) <= 0)
            continue;
        n = pull(&s, 0);
        if (n <= 0)
            break;
        parse(&s, &ev);
    }
    if (!ev.keymap_fd_pending) {
        printf("{\"fixture\":\"wl_keymap_shm\",\"event\":\"no_keymap\",\"why\":\"no keyboard on the seat or no keymap\",\"caps\":%u,\"elapsed_ms\":%llu}\n", ev.caps, (unsigned long long)(now_ms() - t0));
        return 4;
    }
    map = mmap(NULL, ev.keymap_size, PROT_READ, MAP_SHARED, ev.keymap_fd, 0);
    if (map == MAP_FAILED) {
        printf("{\"fixture\":\"wl_keymap_shm\",\"event\":\"mmap_failed\",\"errno\":%d}\n", errno);
        return 5;
    }
    {
        uint64_t sum = 0;
        size_t off;

        signal(SIGBUS, on_sigbus);
        for (off = 0; off < ev.keymap_size; off += 1)
            sum += map[off];
        g_ready_ms = now_ms();
        printf("{\"fixture\":\"wl_keymap_shm\",\"event\":\"ready\",\"size\":%u,\"sum\":%llu,\"connect_ms\":%llu}\n", ev.keymap_size, (unsigned long long)sum, (unsigned long long)connect_ms);
        fflush(stdout);
        deadline = now_ms() + (uint64_t)hold_ms;
        while (now_ms() < deadline) {
            struct timespec nap = { 0, 20 * 1000 * 1000 };
            volatile uint8_t sink = 0;
            size_t pg;

            if (!g_reset_seen && !g_eof_seen && wait_readable(fd, 0) > 0) {
                ssize_t n = pull(&s, MSG_DONTWAIT);

                if (n == 0) {
                    g_eof_seen = 1;
                    printf("{\"fixture\":\"wl_keymap_shm\",\"event\":\"conn_error\",\"errno\":\"EOF\"}\n");
                    fflush(stdout);
                } else if (n < 0 && n != -EAGAIN) {
                    g_reset_seen = (-n == ECONNRESET);
                    printf("{\"fixture\":\"wl_keymap_shm\",\"event\":\"conn_error\",\"errno\":\"%s\"}\n", errname((int)-n));
                    fflush(stdout);
                } else if (n > 0) {
                    s.len = 0;                              /* discard further events (keys, enter/leave) */
                    s.nfds = 0;
                }
            }
            for (pg = 0; pg < ev.keymap_size; pg += 4096)
                sink ^= map[pg];
            nanosleep(&nap, NULL);
        }
    }
    printf("{\"fixture\":\"wl_keymap_shm\",\"event\":\"survived\",\"reset_seen\":%d,\"eof_seen\":%d}\n", (int)g_reset_seen, (int)g_eof_seen);
    return 3;
}
