/*
 * wayland_shm_client.c - a minimal wl_shm client over the raw Wayland wire protocol (no libwayland), for the socket bridge's memfd path.  It creates a memfd
 * (a FreeBSD shared-memory object when the bridge is configured), fills it with a solid colour, hands the descriptor to the compositor as a wl_shm pool,
 * attaches the buffer to an xdg_toplevel and keeps the surface alive for --hold-ms, switching to a second colour (same pool, written in place, damaged and
 * committed) halfway.  A screenshot taken by the compositor's own tooling then shows the colours: the pixels crossed to the FreeBSD compositor through shared
 * memory, not through the socket.
 *
 *   wayland_shm_client SOCKET_PATH [--hold-ms N] [--width W] [--height H] [--color1 0xRRGGBB] [--color2 0xRRGGBB] [--no-memfd]
 *
 * One JSON line at the end; exit 0 iff the compositor accepted the surface (a configure arrived) and no protocol error came back.  --no-memfd uses a plain
 * unlinked file in /tmp (the control: a descriptor the bridge cannot translate; it must be refused cleanly).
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
#include <sys/mman.h>
#include <sys/socket.h>
#ifndef __FreeBSD__
#include <sys/syscall.h>
#endif
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1u
#endif

enum { ID_DISPLAY = 1, ID_REGISTRY = 2, ID_SYNC = 3, ID_COMPOSITOR = 4, ID_SHM = 5, ID_WM = 6, ID_SURFACE = 7, ID_XSURFACE = 8, ID_TOPLEVEL = 9, ID_POOL = 10, ID_BUFFER = 11 };

struct msgbuf { uint8_t b[512]; size_t n; };

static void put32(struct msgbuf *m, uint32_t v) { memcpy(m->b + m->n, &v, 4); m->n += 4; }
static void put_str(struct msgbuf *m, const char *s)
{
    uint32_t len = (uint32_t)strlen(s) + 1, pad = (4 - (len & 3)) & 3;

    put32(m, len);
    memcpy(m->b + m->n, s, len);
    memset(m->b + m->n + len, 0, pad);
    m->n += len + pad;
}

static int send_msg(int fd, uint32_t obj, uint32_t opcode, const struct msgbuf *args, int pass_fd)
{
    uint8_t hdr[8], cb[CMSG_SPACE(sizeof(int))];
    uint32_t size = (uint32_t)(8 + (args ? args->n : 0)), w1 = (size << 16) | opcode;
    struct iovec v[2];
    struct msghdr mh;

    memcpy(hdr, &obj, 4);
    memcpy(hdr + 4, &w1, 4);
    v[0].iov_base = hdr; v[0].iov_len = 8;
    v[1].iov_base = (void *)(args ? args->b : NULL); v[1].iov_len = args ? args->n : 0;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = v;
    mh.msg_iovlen = args && args->n ? 2 : 1;
    if (pass_fd >= 0) {
        struct cmsghdr *cm;

        memset(cb, 0, sizeof(cb));
        mh.msg_control = cb;
        mh.msg_controllen = sizeof(cb);
        cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &pass_fd, sizeof(int));
    }
    return sendmsg(fd, &mh, MSG_NOSIGNAL) == (ssize_t)size ? 0 : -1;
}

static uint8_t rx[65536];
static size_t rxn;

static long long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

struct state {
    uint32_t wl_compositor, wl_shm, xdg_wm_base;
    int configured, serial_pending, done_sync, error, error_code, pings, closed;
    uint32_t serial;
};

/* Read what is available (waiting up to `wait_ms`) and dispatch whole events. */
static int pump(int fd, struct state *st, int wait_ms)
{
    struct pollfd p = { fd, POLLIN, 0 };
    ssize_t r;
    size_t off = 0;

    if (poll(&p, 1, wait_ms) > 0) {
        r = recv(fd, rx + rxn, sizeof(rx) - rxn, 0);
        if (r == 0) { st->closed = 1; return -1; }
        if (r < 0) { if (errno != EINTR && errno != EAGAIN) { st->closed = 1; return -1; } }
        else rxn += (size_t)r;
    }
    while (rxn - off >= 8) {
        uint32_t obj, w1, size, op;
        const uint8_t *a;

        memcpy(&obj, rx + off, 4);
        memcpy(&w1, rx + off + 4, 4);
        size = w1 >> 16;
        op = w1 & 0xffff;
        if (size < 8 || size > sizeof(rx))
            return -2;
        if (rxn - off < size)
            break;
        a = rx + off + 8;
        if (obj == ID_DISPLAY && op == 0) {                           /* error(object, code, message) */
            uint32_t code;

            memcpy(&code, a + 4, 4);
            st->error = 1;
            st->error_code = (int)code;
        } else if (obj == ID_REGISTRY && op == 0) {                  /* global(name, interface, version) */
            uint32_t name, len, ver;
            const char *iface;

            memcpy(&name, a, 4);
            memcpy(&len, a + 4, 4);
            iface = (const char *)(a + 8);
            memcpy(&ver, a + 8 + ((len + 3) & ~3u), 4);
            if (!strcmp(iface, "wl_compositor")) st->wl_compositor = name;
            else if (!strcmp(iface, "wl_shm")) st->wl_shm = name;
            else if (!strcmp(iface, "xdg_wm_base")) st->xdg_wm_base = name;
        } else if (obj == ID_SYNC && op == 0) {
            st->done_sync = 1;
        } else if (obj == ID_WM && op == 0) {                         /* ping(serial) */
            struct msgbuf m = { .n = 0 };
            uint32_t serial;

            memcpy(&serial, a, 4);
            put32(&m, serial);
            send_msg(fd, ID_WM, 3, &m, -1);                           /* pong */
            st->pings++;
        } else if (obj == ID_XSURFACE && op == 0) {                   /* configure(serial) */
            memcpy(&st->serial, a, 4);
            st->serial_pending = 1;
            st->configured = 1;
        }
        off += size;
    }
    if (off) {
        memmove(rx, rx + off, rxn - off);
        rxn -= off;
    }
    return 0;
}

static void fill(uint32_t *px, size_t n, uint32_t rgb)
{
    size_t i;

    for (i = 0; i < n; i++)
        px[i] = 0xff000000u | rgb;
}

int main(int argc, char **argv)
{
    struct sockaddr_un un;
    struct state st;
    int fd, i, memfd_fd = -1, use_memfd = 1, width = 640, height = 480, ok = 0, mapped = 0, sent_pool = 0, phase2 = 0;
    long long hold_ms = 6000, t0, t_end;
    uint32_t c1 = 0x00c832, c2 = 0xc83200, *px = NULL;
    size_t size;
    struct msgbuf m;
    const char *stage = "connect";

    if (argc < 2)
        return 2;
    for (i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--hold-ms") && i + 1 < argc) hold_ms = atoll(argv[++i]);
        else if (!strcmp(argv[i], "--width") && i + 1 < argc) width = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--height") && i + 1 < argc) height = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--color1") && i + 1 < argc) c1 = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--color2") && i + 1 < argc) c2 = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--no-memfd")) use_memfd = 0;
        else return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    memset(&st, 0, sizeof(st));
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    strncpy(un.sun_path, argv[1], sizeof(un.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&un, sizeof(un)) != 0)
        goto report;

    stage = "registry";
    m.n = 0; put32(&m, ID_REGISTRY);
    send_msg(fd, ID_DISPLAY, 1, &m, -1);                              /* get_registry */
    m.n = 0; put32(&m, ID_SYNC);
    send_msg(fd, ID_DISPLAY, 0, &m, -1);                              /* sync */
    t0 = now_ms();
    while (!st.done_sync && !st.closed && now_ms() - t0 < 8000 && pump(fd, &st, 200) == 0)
        ;
    if (!st.done_sync || !st.wl_compositor || !st.wl_shm || !st.xdg_wm_base)
        goto report;

    stage = "bind";
    m.n = 0; put32(&m, st.wl_compositor); put_str(&m, "wl_compositor"); put32(&m, 4); put32(&m, ID_COMPOSITOR);
    send_msg(fd, ID_REGISTRY, 0, &m, -1);
    m.n = 0; put32(&m, st.wl_shm); put_str(&m, "wl_shm"); put32(&m, 1); put32(&m, ID_SHM);
    send_msg(fd, ID_REGISTRY, 0, &m, -1);
    m.n = 0; put32(&m, st.xdg_wm_base); put_str(&m, "xdg_wm_base"); put32(&m, 1); put32(&m, ID_WM);
    send_msg(fd, ID_REGISTRY, 0, &m, -1);
    m.n = 0; put32(&m, ID_SURFACE);
    send_msg(fd, ID_COMPOSITOR, 0, &m, -1);                           /* create_surface */
    m.n = 0; put32(&m, ID_XSURFACE); put32(&m, ID_SURFACE);
    send_msg(fd, ID_WM, 2, &m, -1);                                   /* get_xdg_surface */
    m.n = 0; put32(&m, ID_TOPLEVEL);
    send_msg(fd, ID_XSURFACE, 1, &m, -1);                             /* get_toplevel */
    m.n = 0; put_str(&m, "lkl-wl-shm");
    send_msg(fd, ID_TOPLEVEL, 2, &m, -1);                             /* set_title */
    send_msg(fd, ID_SURFACE, 6, NULL, -1);                            /* commit: the compositor answers with configure */

    stage = "configure";
    t0 = now_ms();
    while (!st.configured && !st.closed && !st.error && now_ms() - t0 < 8000 && pump(fd, &st, 200) == 0)
        ;
    if (!st.configured)
        goto report;
    m.n = 0; put32(&m, st.serial);
    send_msg(fd, ID_XSURFACE, 4, &m, -1);                             /* ack_configure */

    stage = "memfd";
    size = (size_t)width * (size_t)height * 4;
    if (use_memfd) {
#ifdef __FreeBSD__
        memfd_fd = shm_open(SHM_ANON, O_RDWR, 0600);                 /* the control: the compositor's own platform */
#else
        memfd_fd = (int)syscall(__NR_memfd_create, "lkl-wl-shm", MFD_CLOEXEC);
#endif
    } else {
        char tmpl[] = "/tmp/lklwlXXXXXX";

        memfd_fd = mkstemp(tmpl);
        if (memfd_fd >= 0)
            unlink(tmpl);
    }
    if (memfd_fd < 0 || ftruncate(memfd_fd, (off_t)size) != 0)
        goto report;
    px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, memfd_fd, 0);
    if (px == MAP_FAILED)
        goto report;
    mapped = 1;
    fill(px, size / 4, c1);

    stage = "pool";
    m.n = 0; put32(&m, ID_POOL); put32(&m, (uint32_t)size);
    send_msg(fd, ID_SHM, 0, &m, memfd_fd);                            /* create_pool(new_id, fd, size) */
    sent_pool = 1;
    m.n = 0; put32(&m, ID_BUFFER); put32(&m, 0); put32(&m, (uint32_t)width); put32(&m, (uint32_t)height); put32(&m, (uint32_t)width * 4); put32(&m, 1);
    send_msg(fd, ID_POOL, 0, &m, -1);                                 /* create_buffer(new_id, offset, w, h, stride, XRGB8888) */
    m.n = 0; put32(&m, ID_BUFFER); put32(&m, 0); put32(&m, 0);
    send_msg(fd, ID_SURFACE, 1, &m, -1);                              /* attach */
    m.n = 0; put32(&m, 0); put32(&m, 0); put32(&m, (uint32_t)width); put32(&m, (uint32_t)height);
    send_msg(fd, ID_SURFACE, 2, &m, -1);                              /* damage */
    send_msg(fd, ID_SURFACE, 6, NULL, -1);                            /* commit */

    stage = "hold";
    t0 = now_ms();
    t_end = t0 + hold_ms;
    while (now_ms() < t_end && !st.closed && !st.error) {
        if (!phase2 && now_ms() - t0 > hold_ms / 2) {                 /* the second colour, in place in the same shared pages */
            fill(px, size / 4, c2);
            m.n = 0; put32(&m, 0); put32(&m, 0); put32(&m, (uint32_t)width); put32(&m, (uint32_t)height);
            send_msg(fd, ID_SURFACE, 2, &m, -1);
            send_msg(fd, ID_SURFACE, 6, NULL, -1);
            phase2 = 1;
        }
        if (pump(fd, &st, 100) != 0)
            break;
    }
    ok = st.configured && !st.error && !st.closed && phase2;
report:
    printf("{\"fixture\":\"wayland_shm_client\",\"ok\":%s,\"stage\":\"%s\",\"configured\":%d,\"error\":%d,\"error_code\":%d,\"closed\":%d,\"pings\":%d,\"mapped\":%d,\"sent_pool\":%d,"
           "\"memfd\":%d,\"phase2\":%d,\"width\":%d,\"height\":%d,\"errno\":%d}\n",
           ok ? "true" : "false", stage, st.configured, st.error, st.error_code, st.closed, st.pings, mapped, sent_pool, use_memfd, phase2, width, height, errno);
    return ok ? 0 : 1;
}
