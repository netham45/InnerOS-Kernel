/*
 * outer_wl.c - a minimal OUTER Wayland compositor for FreeBSD tiers that have no sway / grim packages (11.4, 11.0: the pkg repositories of FreeBSD:11 are gone).
 *
 * It serves exactly what the core's Wayland surface presenter (core/dev/dev_gpu_wl.c, `lklctl boot --gpu-display DIR NAME`) speaks: wl_display / wl_registry, wl_compositor, wl_shm (real
 * shared-memory pools), xdg_wm_base / xdg_surface / xdg_toplevel (configured to the output's size, fullscreen), wl_seat with a keyboard and a pointer, wl_output; frame callbacks at 60 Hz
 * and buffer releases like a real compositor.  The newest presented buffer is the "screen".  It is NOT a general compositor.
 *
 * Invoked as `sway -c CONF` (what core-bridge.py start_sway runs; the output size is read from a `resolution WxH` line of CONF, default 1920x1080) it listens on
 * $XDG_RUNTIME_DIR/wayland-0 and on $XDG_RUNTIME_DIR/outer-wl.ctl; invoked as `grim -t ppm FILE` it asks that control socket for the screen and writes a binary PPM (P6).
 * Control socket commands (one per connection, text): "dump" -> the PPM bytes (or "err ...\n"), "info" -> one JSON line.
 *
 *   cc -O2 -Wall -o outer_wl outer_wl.c && ln -s outer_wl sway && ln -s outer_wl grim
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
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;

#define MAXID 4096
enum { K_NONE, K_DISPLAY, K_REGISTRY, K_COMPOSITOR, K_SHM, K_WMBASE, K_SEAT, K_OUTPUT, K_SURFACE, K_XDG, K_TOPLEVEL, K_POOL, K_BUFFER, K_CALLBACK, K_POINTER, K_KEYBOARD };

struct pool { int used; u32 id; void *map; size_t size; int fd; };
struct buf { int used; u32 id; int pool; u32 off, w, h, stride, format; };

static struct {
    int lfd, cfd, ctl;
    u32 out_w, out_h;
    u8 kind[MAXID];
    u32 compositor_id, shm_id, wm_id, seat_id, output_id;
    u32 main_surface, xdg_id, toplevel_id, pointer_id, keyboard_id;
    u32 serial;
    int configured;
    struct pool pool[32];
    struct buf buf[64];
    u32 attached[MAXID];
    u32 frame_cb;
    long long frame_due;
    u32 shown, old;
    u8 rbuf[1 << 16];
    u32 rlen;
    int rfds[16], nrfds;
    unsigned long long frames, conns;
} W;

static long long now_ms(void)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static void logf_(const char *what, const char *detail)
{
    fprintf(stderr, "outer_wl %lld: %s%s%s (conns %llu, frames %llu)\n", now_ms(), what, detail ? " " : "", detail ? detail : "", W.conns, W.frames);
    fflush(stderr);
}

/* ---- sending ------------------------------------------------------------------------------------------------------------------------------------- */
static void wsend(const void *b, size_t n, int fd)
{
    const u8 *p = b;

    while (n != 0 && W.cfd >= 0) {
        struct iovec iov = { (void *)p, n };
        struct msghdr mh;
        char cb[CMSG_SPACE(sizeof(int))];
        ssize_t r;

        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        if (fd >= 0) {
            struct cmsghdr *cm;

            memset(cb, 0, sizeof(cb));
            mh.msg_control = cb;
            mh.msg_controllen = sizeof(cb);
            cm = CMSG_FIRSTHDR(&mh);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(cm), &fd, sizeof(int));
            fd = -1;
        }
        r = sendmsg(W.cfd, &mh, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EAGAIN || errno == EINTR) {
                usleep(200);
                continue;
            }
            return;
        }
        p += r;
        n -= (size_t)r;
    }
}

struct msg { u8 b[1024]; u32 len; };
static void mbegin(struct msg *m, u32 obj, u32 op) { memset(m, 0, sizeof(*m)); memcpy(m->b, &obj, 4); m->b[4] = (u8)op; m->b[5] = (u8)(op >> 8); m->len = 8; }
static void mu32(struct msg *m, u32 v) { memcpy(m->b + m->len, &v, 4); m->len += 4; }
static void mstr(struct msg *m, const char *s)
{
    u32 n = (u32)strlen(s) + 1, pad = (n + 3) & ~3u;

    mu32(m, n);
    memcpy(m->b + m->len, s, n);
    m->len += pad;
}
static void marray(struct msg *m, const u32 *w, u32 nwords)
{
    mu32(m, nwords * 4);
    memcpy(m->b + m->len, w, nwords * 4);
    m->len += nwords * 4;
}
static void msend(struct msg *m, int fd)
{
    u32 h = (m->len << 16) | (u32)(m->b[4] | m->b[5] << 8);

    memcpy(m->b + 4, &h, 4);
    wsend(m->b, m->len, fd);
}
static void ev(u32 obj, u32 op, int n, u32 a, u32 b, u32 c, u32 d)
{
    struct msg m;
    u32 args[4] = { a, b, c, d };
    int i;

    mbegin(&m, obj, op);
    for (i = 0; i < n; i++)
        mu32(&m, args[i]);
    msend(&m, -1);
}

static void send_configure(void)
{
    struct msg m;
    u32 states[1] = { 2 };                  /* XDG_TOPLEVEL_STATE_FULLSCREEN */

    mbegin(&m, W.toplevel_id, 0);
    mu32(&m, W.out_w);
    mu32(&m, W.out_h);
    marray(&m, states, 1);
    msend(&m, -1);
    ev(W.xdg_id, 0, 1, ++W.serial, 0, 0, 0);
}

static void send_keymap(u32 kbd)
{
    static const char km[] = "xkb_keymap {};\n";
    char tmpl[] = "/tmp/outer_wl_km.XXXXXX";
    int fd = mkstemp(tmpl);
    struct msg m;

    if (fd < 0)
        return;
    unlink(tmpl);
    if (write(fd, km, sizeof(km)) < 0) {
        close(fd);
        return;
    }
    mbegin(&m, kbd, 0);
    mu32(&m, 1);                            /* XKB_V1; the descriptor is ancillary data */
    mu32(&m, (u32)sizeof(km));
    msend(&m, fd);
    close(fd);
    ev(kbd, 5, 2, 25, 600, 0, 0);           /* repeat_info */
}

/* ---- requests ------------------------------------------------------------------------------------------------------------------------------------ */
static struct buf *buf_by_id(u32 id)
{
    int i;

    for (i = 0; i < 64; i++)
        if (W.buf[i].used && W.buf[i].id == id)
            return &W.buf[i];
    return NULL;
}

static void handle(u32 obj, u32 op, const u8 *a, u32 n)
{
    int k = obj < MAXID ? W.kind[obj] : 0;
    u32 w[8] = { 0 };

    memcpy(w, a, n < 32 ? n : 32);
    switch (k) {
    case K_DISPLAY:
        if (op == 0) {                       /* sync(cb) */
            ev(w[0], 0, 1, 0, 0, 0, 0);
            ev(1, 1, 1, w[0], 0, 0, 0);      /* delete_id */
        } else if (op == 1) {                /* get_registry(id) */
            static const struct { const char *i; u32 v; } g[] = { { "wl_compositor", 4 }, { "wl_shm", 1 }, { "xdg_wm_base", 3 }, { "wl_seat", 5 }, { "wl_output", 3 } };
            u32 i;

            if (w[0] < MAXID)
                W.kind[w[0]] = K_REGISTRY;
            for (i = 0; i < 5; i++) {
                struct msg m;

                mbegin(&m, w[0], 0);
                mu32(&m, i + 1);
                mstr(&m, g[i].i);
                mu32(&m, g[i].v);
                msend(&m, -1);
            }
        }
        return;
    case K_REGISTRY:
        if (op == 0) {                       /* bind(name, interface, version, id) */
            u32 name = w[0], len = w[1], off = 8 + ((len + 3) & ~3u), id;
            static const u8 kinds[] = { 0, K_COMPOSITOR, K_SHM, K_WMBASE, K_SEAT, K_OUTPUT };

            if (off + 8 > n)
                return;
            memcpy(&id, a + off + 4, 4);
            if (id < MAXID)
                W.kind[id] = name >= 1 && name <= 5 ? kinds[name] : 0;
            if (name == 1) W.compositor_id = id;
            if (name == 2) {
                W.shm_id = id;
                ev(id, 0, 1, 1, 0, 0, 0);    /* format XRGB8888 */
                ev(id, 0, 1, 0, 0, 0, 0);    /* ARGB8888 */
            }
            if (name == 3) W.wm_id = id;
            if (name == 4) {
                W.seat_id = id;
                ev(id, 0, 1, 3, 0, 0, 0);    /* capabilities: pointer | keyboard */
            }
            if (name == 5) {
                W.output_id = id;
                ev(id, 1, 4, 1, W.out_w, W.out_h, 60000);   /* mode: current */
                ev(id, 2, 0, 0, 0, 0, 0);                   /* done */
            }
        }
        return;
    case K_COMPOSITOR:
        if (op == 0 && w[0] < MAXID) {       /* create_surface(id) */
            W.kind[w[0]] = K_SURFACE;
            if (W.main_surface == 0)
                W.main_surface = w[0];
        }
        return;
    case K_WMBASE:
        if (op == 2 && w[0] < MAXID) {       /* get_xdg_surface(id, surface) */
            W.kind[w[0]] = K_XDG;
            W.xdg_id = w[0];
        }
        return;
    case K_XDG:
        if (op == 1 && w[0] < MAXID) {       /* get_toplevel(id) */
            W.kind[w[0]] = K_TOPLEVEL;
            W.toplevel_id = w[0];
        }
        return;
    case K_SHM:
        if (op == 0) {                       /* create_pool(id, size) + fd */
            int i, fd = W.nrfds > 0 ? W.rfds[0] : -1;

            if (W.nrfds > 0) {
                memmove(W.rfds, W.rfds + 1, sizeof(int) * (size_t)(W.nrfds - 1));
                W.nrfds--;
            }
            for (i = 0; i < 32; i++)
                if (!W.pool[i].used)
                    break;
            if (i < 32 && fd >= 0 && w[0] < MAXID) {
                W.kind[w[0]] = K_POOL;
                W.pool[i].used = 1;
                W.pool[i].id = w[0];
                W.pool[i].size = w[1];
                W.pool[i].fd = fd;
                W.pool[i].map = mmap(NULL, w[1], PROT_READ, MAP_SHARED, fd, 0);
                if (W.pool[i].map == MAP_FAILED)
                    W.pool[i].map = NULL;
            } else if (fd >= 0) {
                close(fd);
            }
        }
        return;
    case K_POOL:
        if (op == 0) {                       /* create_buffer(id, offset, w, h, stride, format) */
            int i, p = -1;

            for (i = 0; i < 32; i++)
                if (W.pool[i].used && W.pool[i].id == obj)
                    p = i;
            for (i = 0; i < 64 && p >= 0; i++)
                if (!W.buf[i].used) {
                    W.buf[i] = (struct buf){ 1, w[0], p, w[1], w[2], w[3], w[4], w[5] };
                    if (w[0] < MAXID)
                        W.kind[w[0]] = K_BUFFER;
                    break;
                }
        } else if (op == 1) {                /* destroy */
            int i;

            for (i = 0; i < 32; i++)
                if (W.pool[i].used && W.pool[i].id == obj) {
                    W.pool[i].used = 0;
                    if (W.pool[i].map != NULL)
                        munmap(W.pool[i].map, W.pool[i].size);
                    close(W.pool[i].fd);
                    W.pool[i].map = NULL;
                }
            W.kind[obj] = 0;
            ev(1, 1, 1, obj, 0, 0, 0);
        }
        return;
    case K_BUFFER:
        if (op == 0) {                       /* destroy */
            struct buf *b = buf_by_id(obj);

            if (b != NULL)
                b->used = 0;
            W.kind[obj] = 0;
            ev(1, 1, 1, obj, 0, 0, 0);
        }
        return;
    case K_SURFACE:
        if (op == 1)                         /* attach(buffer, x, y) */
            W.attached[obj] = w[0];
        if (op == 3 && w[0] < MAXID) {       /* frame(cb) */
            W.kind[w[0]] = K_CALLBACK;
            if (obj == W.main_surface)
                W.frame_cb = w[0];
        }
        if (op == 6) {                       /* commit */
            if (obj == W.main_surface && !W.configured && W.toplevel_id != 0) {
                W.configured = 1;            /* the first commit asks for the configure */
                send_configure();
            } else if (W.attached[obj] != 0 && obj == W.main_surface) {
                W.old = W.shown;
                W.shown = W.attached[obj];
                W.frames++;
                if (W.frame_cb != 0)
                    W.frame_due = now_ms() + 16;
            }
        }
        return;
    case K_SEAT:
        if (w[0] < MAXID && op == 0) {
            W.kind[w[0]] = K_POINTER;
            W.pointer_id = w[0];
        } else if (w[0] < MAXID && op == 1) {
            W.kind[w[0]] = K_KEYBOARD;
            W.keyboard_id = w[0];
            send_keymap(w[0]);
        }
        return;
    case K_POINTER:
        if (op == 1) {                       /* release */
            W.kind[obj] = 0;
            ev(1, 1, 1, obj, 0, 0, 0);
            if (W.pointer_id == obj)
                W.pointer_id = 0;
        }
        return;
    case K_KEYBOARD:
        if (op == 0) {
            W.kind[obj] = 0;
            ev(1, 1, 1, obj, 0, 0, 0);
            if (W.keyboard_id == obj)
                W.keyboard_id = 0;
        }
        return;
    default:
        return;
    }
}

static void parse(void)
{
    u32 off = 0;

    while (W.rlen - off >= 8) {
        u32 obj, h, size, op;

        memcpy(&obj, W.rbuf + off, 4);
        memcpy(&h, W.rbuf + off + 4, 4);
        size = h >> 16;
        op = h & 0xffff;
        if (size < 8 || W.rlen - off < size)
            break;
        handle(obj, op, W.rbuf + off + 8, size - 8);
        off += size;
    }
    if (off != 0) {
        memmove(W.rbuf, W.rbuf + off, W.rlen - off);
        W.rlen -= off;
    }
}

static void reset_conn(void)
{
    int i;

    for (i = 0; i < 32; i++)
        if (W.pool[i].used) {
            if (W.pool[i].map != NULL)
                munmap(W.pool[i].map, W.pool[i].size);
            close(W.pool[i].fd);
        }
    for (i = 0; i < W.nrfds; i++)
        close(W.rfds[i]);
    memset(W.kind, 0, sizeof(W.kind));
    memset(W.pool, 0, sizeof(W.pool));
    memset(W.buf, 0, sizeof(W.buf));
    memset(W.attached, 0, sizeof(W.attached));
    W.kind[1] = K_DISPLAY;
    W.compositor_id = W.shm_id = W.wm_id = W.seat_id = W.output_id = 0;
    W.main_surface = W.xdg_id = W.toplevel_id = W.pointer_id = W.keyboard_id = 0;
    W.configured = 0;
    W.frame_cb = 0;
    W.frame_due = 0;
    W.shown = W.old = 0;
    W.rlen = 0;
    W.nrfds = 0;
}

static void close_conn_why(const char *why);
static void close_conn(void) { close_conn_why(NULL); }
static void close_conn_why(const char *why)
{
    if (W.cfd >= 0) {
        logf_("client closed:", why ? why : "new connection or reset");
        close(W.cfd);
        W.cfd = -1;
    }
    reset_conn();
}

/* ---- the screen ---------------------------------------------------------------------------------------------------------------------------------- */
/* The output canvas (black), the shown buffer drawn at 0,0.  Returns a malloc'ed RGB array or NULL. */
static u8 *screen_rgb(void)
{
    struct buf *b = W.shown ? buf_by_id(W.shown) : NULL;
    struct pool *p;
    u8 *out;
    u32 x, y, cw, ch;

    if (b == NULL)
        return NULL;
    p = &W.pool[b->pool];
    if (p->map == NULL || (u64)b->off + (u64)b->stride * b->h > p->size)
        return NULL;
    out = calloc((size_t)W.out_w * W.out_h, 3);
    if (out == NULL)
        return NULL;
    cw = b->w < W.out_w ? b->w : W.out_w;
    ch = b->h < W.out_h ? b->h : W.out_h;
    for (y = 0; y < ch; y++) {
        const u8 *s = (const u8 *)p->map + b->off + (size_t)y * b->stride;
        u8 *d = out + (size_t)y * W.out_w * 3;

        for (x = 0; x < cw; x++, s += 4, d += 3) {
            d[0] = s[2];                     /* little-endian XRGB / ARGB8888: bytes B G R X */
            d[1] = s[1];
            d[2] = s[0];
        }
    }
    return out;
}

static void ctl_serve(int c)
{
    char line[64];
    ssize_t r = read(c, line, sizeof(line) - 1);

    if (r <= 0)
        return;
    line[r] = 0;
    if (!strncmp(line, "dump", 4)) {
        u8 *rgb = screen_rgb();
        char head[64];
        size_t n = (size_t)W.out_w * W.out_h * 3, off = 0;
        int hl;

        if (rgb == NULL) {
            const char *e = "err no-frame\n";
            if (write(c, e, strlen(e)) < 0) { }
            return;
        }
        hl = snprintf(head, sizeof(head), "P6\n%u %u\n255\n", W.out_w, W.out_h);
        if (write(c, head, (size_t)hl) < 0) { free(rgb); return; }
        while (off < n) {
            ssize_t k = write(c, rgb + off, n - off);

            if (k < 0) {
                if (errno == EINTR || errno == EAGAIN) { usleep(500); continue; }
                break;
            }
            off += (size_t)k;
        }
        free(rgb);
    } else if (!strncmp(line, "info", 4)) {
        char o[256];
        int n = snprintf(o, sizeof(o), "{\"connected\":%d,\"out_w\":%u,\"out_h\":%u,\"frames\":%llu,\"conns\":%llu,\"shown\":%u}\n", W.cfd >= 0, W.out_w, W.out_h, W.frames, W.conns, W.shown);

        if (write(c, o, (size_t)n) < 0) { }
    }
}

/* ---- sockets -------------------------------------------------------------------------------------------------------------------------------------- */
static int listen_at(const char *path)
{
    struct sockaddr_un un;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);

    if (fd < 0)
        return -1;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(un.sun_path))
        return -1;
    strcpy(un.sun_path, path);
    unlink(path);
    if (bind(fd, (struct sockaddr *)&un, sizeof(un)) != 0 || listen(fd, 8) != 0)
        return -1;
    chmod(path, 0666);
    return fd;
}

static int run_server(int argc, char **argv)
{
    const char *dir = getenv("XDG_RUNTIME_DIR");
    char wl[256], ctl[256], line[256];
    int i;

    W.out_w = 1920;
    W.out_h = 1080;
    for (i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "-c")) {
            FILE *f = fopen(argv[i + 1], "r");

            while (f != NULL && fgets(line, sizeof(line), f)) {
                unsigned a, b;
                char *p = strstr(line, "resolution ");

                if (p != NULL && sscanf(p + 11, "%ux%u", &a, &b) == 2 && a >= 64 && b >= 64 && a <= 8192 && b <= 8192) {
                    W.out_w = a;
                    W.out_h = b;
                }
            }
            if (f != NULL)
                fclose(f);
        }
    if (dir == NULL) {
        fprintf(stderr, "outer_wl: XDG_RUNTIME_DIR is not set\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    snprintf(wl, sizeof(wl), "%s/wayland-0", dir);
    snprintf(ctl, sizeof(ctl), "%s/outer-wl.ctl", dir);
    W.lfd = listen_at(wl);
    W.ctl = listen_at(ctl);
    W.cfd = -1;
    W.serial = 100;
    reset_conn();
    if (W.lfd < 0 || W.ctl < 0) {
        fprintf(stderr, "outer_wl: cannot listen in %s: %s\n", dir, strerror(errno));
        return 1;
    }
    fprintf(stderr, "outer_wl: %ux%u at %s\n", W.out_w, W.out_h, wl);
    for (;;) {
        struct pollfd p[3];
        int n = 0, li = n++, ci = -1, cti;

        p[li].fd = W.lfd;
        p[li].events = POLLIN;
        cti = n++;
        p[cti].fd = W.ctl;
        p[cti].events = POLLIN;
        if (W.cfd >= 0) {
            ci = n++;
            p[ci].fd = W.cfd;
            p[ci].events = POLLIN;
        }
        if (poll(p, (nfds_t)n, 5) < 0 && errno != EINTR)
            usleep(1000);
        if (p[li].revents & POLLIN) {
            int c = accept(W.lfd, NULL, NULL);

            if (c >= 0) {
                close_conn();
                W.cfd = c;
                W.conns++;
                logf_("client connected", NULL);
                fcntl(c, F_SETFL, fcntl(c, F_GETFL) | O_NONBLOCK);
            }
        }
        if (p[cti].revents & POLLIN) {
            int c = accept(W.ctl, NULL, NULL);

            if (c >= 0) {
                ctl_serve(c);
                close(c);
            }
        }
        if (ci >= 0 && (p[ci].revents & (POLLIN | POLLHUP | POLLERR)) && W.cfd == p[ci].fd) {
            struct iovec iov = { W.rbuf + W.rlen, sizeof(W.rbuf) - W.rlen };
            char cb[CMSG_SPACE(sizeof(int) * 8)];
            struct msghdr mh;
            ssize_t r;

            memset(&mh, 0, sizeof(mh));
            mh.msg_iov = &iov;
            mh.msg_iovlen = 1;
            mh.msg_control = cb;
            mh.msg_controllen = sizeof(cb);
            r = recvmsg(W.cfd, &mh, 0);
            if (r <= 0) {
                if (!(r < 0 && (errno == EAGAIN || errno == EINTR)))
                    close_conn_why(r == 0 ? "EOF from the client" : strerror(errno));
            } else {
                struct cmsghdr *cm;

                for (cm = CMSG_FIRSTHDR(&mh); cm != NULL; cm = CMSG_NXTHDR(&mh, cm))
                    if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                        int nf = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int)), j;

                        for (j = 0; j < nf; j++) {
                            int fd;

                            memcpy(&fd, CMSG_DATA(cm) + (size_t)j * sizeof(int), sizeof(int));
                            if (W.nrfds < 16)
                                W.rfds[W.nrfds++] = fd;
                            else
                                close(fd);
                        }
                    }
                W.rlen += (u32)r;
                parse();
            }
        }
        if (W.cfd >= 0 && W.frame_cb != 0 && W.frame_due != 0 && now_ms() >= W.frame_due) {
            u32 cb2 = W.frame_cb;

            W.frame_cb = 0;
            W.frame_due = 0;
            if (W.old != 0) {
                ev(W.old, 0, 0, 0, 0, 0, 0);        /* wl_buffer.release: the previous buffer is no longer read */
                W.old = 0;
            }
            ev(cb2, 0, 1, (u32)now_ms(), 0, 0, 0);  /* wl_callback.done */
            ev(1, 1, 1, cb2, 0, 0, 0);              /* delete_id */
        }
    }
}

/* ---- grim ------------------------------------------------------------------------------------------------------------------------------------------ */
static int run_grim(int argc, char **argv)
{
    const char *dir = getenv("XDG_RUNTIME_DIR"), *out = NULL;
    char path[256], buf[65536];
    struct sockaddr_un un;
    int fd, o, i;
    ssize_t r;
    int started = 0;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-t") || !strcmp(argv[i], "-o") || !strcmp(argv[i], "-g") || !strcmp(argv[i], "-s") || !strcmp(argv[i], "-l"))
            i++;
        else if (argv[i][0] != '-' || !strcmp(argv[i], "-"))
            out = argv[i];
    }
    if (dir == NULL || out == NULL) {
        fprintf(stderr, "usage: grim -t ppm FILE   (outer_wl stand-in; XDG_RUNTIME_DIR is the compositor's directory)\n");
        return 2;
    }
    snprintf(path, sizeof(path), "%s/outer-wl.ctl", dir);
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    strncpy(un.sun_path, path, sizeof(un.sun_path) - 1);
    if (fd < 0 || connect(fd, (struct sockaddr *)&un, sizeof(un)) != 0) {
        fprintf(stderr, "grim: cannot connect to %s: %s\n", path, strerror(errno));
        return 1;
    }
    if (write(fd, "dump\n", 5) != 5)
        return 1;
    o = !strcmp(out, "-") ? 1 : open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (o < 0) {
        fprintf(stderr, "grim: %s: %s\n", out, strerror(errno));
        return 1;
    }
    while ((r = read(fd, buf, sizeof(buf))) > 0) {
        if (!started && r >= 3 && !memcmp(buf, "err", 3)) {
            fprintf(stderr, "grim: %.*s", (int)r, buf);
            return 1;
        }
        started = 1;
        if (write(o, buf, (size_t)r) != r)
            return 1;
    }
    if (o != 1)
        close(o);
    return started ? 0 : 1;
}

int main(int argc, char **argv)
{
    const char *base = strrchr(argv[0], '/');

    base = base ? base + 1 : argv[0];
    if (!strcmp(base, "grim"))
        return run_grim(argc, argv);
    return run_server(argc, argv);
}
