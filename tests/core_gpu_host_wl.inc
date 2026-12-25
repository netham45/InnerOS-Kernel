/* core_gpu_host_wl.inc - the Wayland surface presenter (core/dev/dev_gpu_wl.c, plan 3.20) against an in-process MOCK COMPOSITOR: a thread on a real AF_UNIX socket that speaks the server side of
 * the protocol subset the client uses (registry, wl_compositor, wl_shm with real shared-memory pools, xdg_wm_base / xdg_surface / xdg_toplevel, wl_seat with keyboard and pointer, wl_output),
 * records every request, reads the presented pixels out of the shared pool, and can misbehave (silence, loss, garbage, byte-wise writes).  A piece of tests/core_gpu_host.c (#included in
 * place; not compiled on its own). */

#define WMK_DISPLAY 1
#define WMK_REGISTRY 2
#define WMK_COMPOSITOR 3
#define WMK_SHM 4
#define WMK_WMBASE 5
#define WMK_SEAT 6
#define WMK_OUTPUT 7
#define WMK_SURFACE 8
#define WMK_XDG 9
#define WMK_TOPLEVEL 10
#define WMK_POOL 11
#define WMK_BUFFER 12
#define WMK_CALLBACK 13
#define WMK_POINTER 14
#define WMK_KEYBOARD 15
#define WMK_VPMGR 16
#define WMK_VPTR 17
#define WMK_ZCMGR 18
#define WMK_ZCIMG 19
#define WMK_VIEWPORTER 20
#define WMK_VIEW 21
#define WM_MAXREQ 8192

struct wm_req { int kind; u32 obj, op, a[8], na; int fd; char str[48]; u64 hash; u32 w, h; };
struct wm_pool { int used; u32 id; void *map; size_t size; int fd; };
struct wm_buf { int used; u32 id; int pool; u32 off, w, h, stride; };

static struct {
    pthread_mutex_t mu;
    pthread_t th;
    int running, lfd, cfd;
    char path[256];
    /* behaviour (set by the tests) */
    u32 conf_w, conf_h;
    int frame_delay_ms, swallow_frames, split_writes, omit_wm_base, refuse_conn, vptr_mgr;   /* vptr_mgr: advertise zwlr_virtual_pointer_manager_v1 (global 6) */
    const char *out_desc;               /* wl_output 4 description, NULL = none */
    u32 out_mhz;                        /* wl_output's refresh rate, 0 = 60 Hz */
    /* the connection's state */
    u8 okind[512];
    u32 compositor_id, shm_id, wm_id, seat_id, output_id;
    u32 main_surface, xdg_id, toplevel_id, pointer_id, keyboard_id;
    u32 conf_serial, serial;
    int configured_sent;
    struct wm_pool pool[16];
    struct wm_buf buf[48];
    u32 attached[512];                  /* per surface id: the attached buffer */
    u32 frame_cb;                       /* the callback to answer */
    long long frame_due;                /* ns (now_ns clock) */
    u32 shown_buf;                      /* the buffer the compositor holds for display */
    u32 old_buf;
    int early_release;              /* the mock compositor consumes the buffer at commit: it sends wl_buffer.release of the committed buffer BEFORE the frame callback (g23: release before frame done) */
    long long vb_period_us, vb_lead_us, vb_flip_us, vb_render_us, vb_t0_ns, vb_busy_until_ns;       /* pipe measurements: > 0 = a presented frame is answered at the first vblank (t0 + k * period) that is at least lead after it arrived, plus flip_us (the done after the flip) */
    int viewporter;                     /* advertise wp_viewporter (global 8) */
    u32 view_id, view_surface, view_w, view_h;             /* the last viewport, its surface and set_destination: a commit of that surface records it as its size */
    int zc_global, zc_fail, zc_delay_ms, zc_swallow;      /* ps5_zc_scanout: advertise it (global 7); answer create_image with failed(22); done() delay; never answer a present */
    u32 zcmgr_id, zc_img, zc_pend;                         /* the manager / the LAST image object / its presented frame not yet answered */
    long long zc_due;                   /* ns */
    struct { u32 id, pend; long long due; u64 handle; } zci[8];   /* due: ns */   /* every live image object: its pending present (one frame in flight per image) */
    int zc_eagain, zc_max_images;                          /* answer the next N create_image with failed(35); 0 = unlimited live images, else failed(35) when that many are live */
    u32 zc_bad_present;                                    /* presents on an image that already had one pending (a protocol violation of the core: must stay 0) */
    u8 rbuf[1 << 16];
    u32 rlen;
    int rfds[8], nrfds;
    int conns;                          /* accepted connections */
    long long accepted_at[64];
    struct wm_req req[WM_MAXREQ];
    int nreq;
    u32 late_cb;                        /* the callback id withheld by swallow_frames */
    int bad_msgs;                       /* requests of an interface this mock does not model */
} WM;

static long long wm_now_ms(void) { return now_ns() / 1000000ll; }

/* the time (ns) the compositor answers a frame it received now: delay_ms later or, in the vblank mode, as ps5wl does (docs/PS5_DISPLAY_PIPELINE.md): one composed frame per vblank at the frame event.
 * A flip is in flight until its vblank: a frame that arrives meanwhile is composed at that flip's completion (the frame event).  With no flip in flight the frame is composed at once (the idle callback of
 * wlr_output_schedule_frame), unless the idle flip of this interval was already submitted (it is submitted `lead` before the next vblank): then it waits for that flip's completion like the first case.
 * The answer (done / frame callback) goes out when the render pass finished: compose start + vb_render_us; that frame's flip is submitted then and completes at the next vblank. */
static long long wm_due_ns(int delay_ms)
{
    long long now = now_ns();

    if (WM.vb_period_us > 0) {
        long long P = WM.vb_period_us * 1000ll, eps = WM.vb_flip_us * 1000ll, t = now - WM.vb_t0_ns, k = t <= 0 ? 0 : t / P, last_vb = WM.vb_t0_ns + k * P, start, done, nxt;

        if (now < WM.vb_busy_until_ns)
            start = WM.vb_busy_until_ns + eps;                          /* the flip in flight completes: the frame event */
        else if (now > last_vb + P - WM.vb_lead_us * 1000ll)
            start = last_vb + P + eps;                                  /* the idle flip of this interval is out: its completion is the frame event */
        else
            start = now;
        done = start + WM.vb_render_us * 1000ll;
        nxt = WM.vb_t0_ns + ((done - WM.vb_t0_ns) / P + 1) * P;
        WM.vb_busy_until_ns = nxt;
        return done;
    }
    return now + (long long)delay_ms * 1000000ll;
}

/* ---- sending events ------------------------------------------------------------------------------------------------------------------------------- */
static void wm_write(const void *b, size_t n, int fd_to_send)
{
    const u8 *p = b;
    int cfd = WM.cfd;

    if (cfd < 0)
        return;
    while (n != 0) {
        size_t k = WM.split_writes ? 1 : n;
        struct iovec iov = { (void *)p, k };
        struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1 };
        char cb[CMSG_SPACE(sizeof(int))];
        ssize_t r;

        if (fd_to_send >= 0) {
            memset(cb, 0, sizeof(cb));
            mh.msg_control = cb;
            mh.msg_controllen = sizeof(cb);
            {
                struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);

                cm->cmsg_level = SOL_SOCKET;
                cm->cmsg_type = SCM_RIGHTS;
                cm->cmsg_len = CMSG_LEN(sizeof(int));
                memcpy(CMSG_DATA(cm), &fd_to_send, sizeof(int));
            }
            fd_to_send = -1;
        }
        r = sendmsg(cfd, &mh, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EAGAIN || errno == EINTR) {
                usleep(200);
                continue;
            }
            return;
        }
        p += r;
        n -= (size_t)r;
        if (WM.split_writes)
            usleep(20);
    }
}

struct wm_msg { u8 b[1024]; u32 len; };
static void wmm_begin(struct wm_msg *m, u32 obj, u32 op) { memset(m, 0, sizeof(*m)); memcpy(m->b, &obj, 4); memcpy(m->b + 4, &op, 4); m->len = 8; }
static void wmm_u32(struct wm_msg *m, u32 v) { memcpy(m->b + m->len, &v, 4); m->len += 4; }
static void wmm_str(struct wm_msg *m, const char *s)
{
    u32 n = (u32)strlen(s) + 1, pad = (n + 3) & ~3u;

    wmm_u32(m, n);
    memcpy(m->b + m->len, s, n);
    m->len += pad;
}
static void wmm_array(struct wm_msg *m, const u32 *w, u32 nwords)
{
    wmm_u32(m, nwords * 4);
    memcpy(m->b + m->len, w, nwords * 4);
    m->len += nwords * 4;
}
static void wmm_send(struct wm_msg *m, int fd)
{
    u32 h = (m->len << 16) | (u32)(m->b[4] | m->b[5] << 8);

    memcpy(m->b + 4, &h, 4);
    wm_write(m->b, m->len, fd);
}
static void wm_ev(u32 obj, u32 op, int n, u32 a, u32 b, u32 c, u32 d)
{
    struct wm_msg m;
    u32 args[4] = { a, b, c, d };
    int i;

    wmm_begin(&m, obj, op);
    for (i = 0; i < n; i++)
        wmm_u32(&m, args[i]);
    wmm_send(&m, -1);
}

/* ---- request handling ---------------------------------------------------------------------------------------------------------------------------- */
static struct wm_req *wm_rec(int kind, u32 obj, u32 op)
{
    struct wm_req *r;

    if (WM.nreq >= WM_MAXREQ)
        return &WM.req[WM_MAXREQ - 1];
    r = &WM.req[WM.nreq++];
    memset(r, 0, sizeof(*r));
    r->kind = kind;
    r->obj = obj;
    r->op = op;
    r->fd = -1;
    return r;
}

static struct wm_buf *wm_buf_by_id(u32 id)
{
    int i;

    for (i = 0; i < 48; i++)
        if (WM.buf[i].used && WM.buf[i].id == id)
            return &WM.buf[i];
    return NULL;
}

static u64 wm_buf_hash(struct wm_buf *b)
{
    struct wm_pool *p = &WM.pool[b->pool];

    if (p->map == NULL || (size_t)b->off + (size_t)b->stride * b->h > p->size)
        return 0;
    if (b->stride == b->w * 4 && (((size_t)b->w * b->h * 4) & 7) == 0)
        return sc_hash((const u8 *)p->map + b->off, (u64)b->w * b->h * 4);
    return 0;
}

static void wm_send_configure(void)
{
    struct wm_msg m;
    u32 states[1] = { 2 };                  /* XDG_TOPLEVEL_STATE_FULLSCREEN */

    wmm_begin(&m, WM.toplevel_id, 0);
    wmm_u32(&m, WM.conf_w);
    wmm_u32(&m, WM.conf_h);
    wmm_array(&m, states, 1);
    wmm_send(&m, -1);
    WM.conf_serial = ++WM.serial;
    wm_ev(WM.xdg_id, 0, 1, WM.conf_serial, 0, 0, 0);
}

static void wm_keymap(u32 kbd)
{
    static const char km[] = "xkb_keymap {};\n";
    int fd = memfd_create("km", MFD_CLOEXEC);
    struct wm_msg m;

    if (fd < 0)
        return;
    if (write(fd, km, sizeof(km)) < 0)
        abort();
    wmm_begin(&m, kbd, 0);
    wmm_u32(&m, 1);                         /* format: XKB_V1; the descriptor travels as ancillary data and has no slot on the wire */
    wmm_u32(&m, (u32)sizeof(km));
    wmm_send(&m, fd);
    close(fd);
    wm_ev(kbd, 5, 2, 25, 600, 0, 0);
}

static void wm_handle(u32 obj, u32 op, const u8 *a, u32 n)
{
    int k = obj < sizeof(WM.okind) ? WM.okind[obj] : 0;
    struct wm_req *r;
    u32 w[8] = { 0 };

    memcpy(w, a, n < 32 ? n : 32);
    switch (k) {
    case WMK_DISPLAY:
        if (op == 0) {                       /* sync(cb) */
            r = wm_rec(k, obj, op);
            r->a[0] = w[0]; r->na = 1;
            if (w[0] < 512)
                WM.okind[w[0]] = WMK_CALLBACK;
            wm_ev(w[0], 0, 1, 0, 0, 0, 0);
            wm_ev(1, 1, 1, w[0], 0, 0, 0);   /* delete_id */
            if (w[0] < 512)
                WM.okind[w[0]] = 0;
        } else if (op == 1) {                /* get_registry(id) */
            static const struct { const char *i; u32 v; } g[] = { { "wl_compositor", 4 }, { "wl_shm", 1 }, { "xdg_wm_base", 3 }, { "wl_seat", 5 }, { "wl_output", 4 }, { "zwlr_virtual_pointer_manager_v1", 2 }, { "ps5_zc_scanout", 2 }, { "wp_viewporter", 1 } };
            u32 i;

            r = wm_rec(k, obj, op);
            r->a[0] = w[0]; r->na = 1;
            if (w[0] < 512)
                WM.okind[w[0]] = WMK_REGISTRY;
            for (i = 0; i < 8; i++) {
                struct wm_msg m;

                if ((i == 2 && WM.omit_wm_base) || (i == 5 && !WM.vptr_mgr) || (i == 6 && !WM.zc_global) || (i == 7 && !WM.viewporter))
                    continue;
                wmm_begin(&m, w[0], 0);
                wmm_u32(&m, i + 1);
                wmm_str(&m, g[i].i);
                wmm_u32(&m, g[i].v);
                wmm_send(&m, -1);
            }
        }
        return;
    case WMK_REGISTRY:
        if (op == 0) {                       /* bind(name, interface, version, id) */
            u32 name = w[0], len = w[1], off = 8 + ((len + 3) & ~3u), ver, id;
            char iface[48] = { 0 };

            memcpy(iface, a + 8, len < 47 ? len : 47);
            memcpy(&ver, a + off, 4);
            memcpy(&id, a + off + 4, 4);
            r = wm_rec(k, obj, op);
            r->a[0] = name; r->a[1] = ver; r->a[2] = id; r->na = 3;
            snprintf(r->str, sizeof(r->str), "%s", iface);
            if (id < 512) {
                static const u8 kinds[] = { 0, WMK_COMPOSITOR, WMK_SHM, WMK_WMBASE, WMK_SEAT, WMK_OUTPUT, WMK_VPMGR, WMK_ZCMGR, WMK_VIEWPORTER };

                WM.okind[id] = name >= 1 && name <= 8 ? kinds[name] : 0;
            }
            if (name == 1) WM.compositor_id = id;
            if (name == 2) {
                WM.shm_id = id;
                wm_ev(id, 0, 1, 1, 0, 0, 0);     /* format XRGB8888 */
                wm_ev(id, 0, 1, 0, 0, 0, 0);     /* ARGB8888 */
            }
            if (name == 3) WM.wm_id = id;
            if (name == 7) WM.zcmgr_id = id;
            if (name == 4) {
                WM.seat_id = id;
                wm_ev(id, 0, 1, 3, 0, 0, 0);     /* capabilities: pointer | keyboard */
            }
            if (name == 5) {
                WM.output_id = id;
                wm_ev(id, 1, 4, 1, 1920, 1080, WM.out_mhz ? WM.out_mhz : 60000);   /* mode: current, 1920x1080 */
                if (WM.out_desc != NULL && ver >= 4) {
                    struct wm_msg m;

                    wmm_begin(&m, id, 5);        /* description */
                    wmm_str(&m, WM.out_desc);
                    wmm_send(&m, -1);
                }
                wm_ev(id, 2, 0, 0, 0, 0, 0);
            }
        }
        return;
    case WMK_COMPOSITOR:
        if (op == 0 && w[0] < 512) {         /* create_surface(id) */
            r = wm_rec(k, obj, op);
            r->a[0] = w[0]; r->na = 1;
            WM.okind[w[0]] = WMK_SURFACE;
            if (WM.main_surface == 0)
                WM.main_surface = w[0];
        }
        return;
    case WMK_WMBASE:
        r = wm_rec(k, obj, op);
        r->a[0] = w[0]; r->a[1] = w[1]; r->na = 2;
        if (op == 2 && w[0] < 512) {         /* get_xdg_surface(id, surface) */
            WM.okind[w[0]] = WMK_XDG;
            WM.xdg_id = w[0];
        }
        return;
    case WMK_XDG:
        r = wm_rec(k, obj, op);
        r->a[0] = w[0]; r->na = 1;
        if (op == 1 && w[0] < 512) {         /* get_toplevel(id) */
            WM.okind[w[0]] = WMK_TOPLEVEL;
            WM.toplevel_id = w[0];
        }
        return;
    case WMK_TOPLEVEL:
        r = wm_rec(k, obj, op);
        r->a[0] = w[0]; r->na = 1;
        if (op == 2 || op == 3) {
            u32 len = w[0];

            memcpy(r->str, a + 4, len < 47 ? len : 47);
        }
        return;
    case WMK_SHM:
        if (op == 0) {                       /* create_pool(id, size) + fd */
            int i, fd = WM.nrfds > 0 ? WM.rfds[0] : -1;

            r = wm_rec(k, obj, op);
            r->a[0] = w[0]; r->a[1] = w[1]; r->na = 2;
            r->fd = fd;
            if (WM.nrfds > 0) {
                memmove(WM.rfds, WM.rfds + 1, sizeof(int) * (size_t)(WM.nrfds - 1));
                WM.nrfds--;
            }
            for (i = 0; i < 16; i++)
                if (!WM.pool[i].used)
                    break;
            if (i < 16 && fd >= 0 && w[0] < 512) {
                WM.okind[w[0]] = WMK_POOL;
                WM.pool[i].used = 1;
                WM.pool[i].id = w[0];
                WM.pool[i].size = w[1];
                WM.pool[i].fd = fd;
                WM.pool[i].map = mmap(NULL, w[1], PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (WM.pool[i].map == MAP_FAILED)
                    WM.pool[i].map = NULL;
            }
        }
        return;
    case WMK_POOL:
        r = wm_rec(k, obj, op);
        if (op == 0) {                       /* create_buffer(id, offset, w, h, stride, format) */
            int i, p = -1;

            memcpy(r->a, w, 24);
            r->na = 6;
            for (i = 0; i < 16; i++)
                if (WM.pool[i].used && WM.pool[i].id == obj)
                    p = i;
            for (i = 0; i < 48 && p >= 0; i++)
                if (!WM.buf[i].used) {
                    WM.buf[i] = (struct wm_buf){ 1, w[0], p, w[1], w[2], w[3], w[4] };
                    if (w[0] < 512)
                        WM.okind[w[0]] = WMK_BUFFER;
                    break;
                }
        } else if (op == 1) {                /* destroy */
            int i;

            for (i = 0; i < 16; i++)
                if (WM.pool[i].used && WM.pool[i].id == obj) {
                    /* the mapping stays valid until every buffer of it is gone: keep it (the test process exits the mock with the connection) */
                    WM.pool[i].used = 0;
                    if (WM.pool[i].map != NULL)
                        munmap(WM.pool[i].map, WM.pool[i].size);
                    close(WM.pool[i].fd);
                    WM.pool[i].map = NULL;
                }
            WM.okind[obj] = 0;
            wm_ev(1, 1, 1, obj, 0, 0, 0);
        }
        return;
    case WMK_BUFFER:
        r = wm_rec(k, obj, op);
        if (op == 0) {                       /* destroy */
            struct wm_buf *b = wm_buf_by_id(obj);

            if (b != NULL)
                b->used = 0;
            WM.okind[obj] = 0;
            wm_ev(1, 1, 1, obj, 0, 0, 0);
        }
        return;
    case WMK_SURFACE:
        r = wm_rec(k, obj, op);
        memcpy(r->a, w, n < 16 ? n : 16);
        r->na = n / 4;
        if (op == 1)                         /* attach(buffer, x, y) */
            WM.attached[obj] = w[0];
        if (op == 3 && w[0] < 512) {         /* frame(cb) */
            WM.okind[w[0]] = WMK_CALLBACK;
            if (obj == WM.main_surface)
                WM.frame_cb = w[0];
        }
        if (op == 6) {                       /* commit */
            if (obj == WM.main_surface && !WM.configured_sent && WM.toplevel_id != 0) {
                WM.configured_sent = 1;      /* the first commit asks for the configure */
                wm_send_configure();
            } else if (WM.attached[obj] != 0) {
                struct wm_buf *b = wm_buf_by_id(WM.attached[obj]);

                if (b != NULL) {
                    r->hash = wm_buf_hash(b);
                    r->w = b->w;
                    r->h = b->h;
                }
                if (WM.view_surface == obj && WM.view_w != 0) {
                    r->w = WM.view_w;
                    r->h = WM.view_h;
                }
                if (obj == WM.main_surface) {
                    WM.old_buf = WM.shown_buf;
                    WM.shown_buf = WM.attached[obj];
                    if (WM.frame_cb != 0) {
                        if (WM.swallow_frames) {
                            WM.late_cb = WM.frame_cb;
                            WM.frame_cb = 0;
                        } else {
                            WM.frame_due = wm_due_ns(WM.frame_delay_ms);
                        }
                    }
                }
            }
        }
        return;
    case WMK_ZCMGR:
        r = wm_rec(k, obj, op);
        memcpy(r->a, w, 20);                 /* create_image(id, handle lo, hi, width, height, array<u32>) */
        r->na = 5;
        r->w = n >= 24 ? (u32)(n - 24) / 4 : 0;       /* the descriptor words that followed */
        if (op == 0 && w[0] < 512) {
            int live = 0, si;

            for (si = 0; si < 8; si++)
                live += WM.zci[si].id != 0;
            if (WM.zc_eagain > 0 || (WM.zc_max_images != 0 && live >= WM.zc_max_images)) {
                if (WM.zc_eagain > 0)
                    WM.zc_eagain--;
                wm_ev(w[0], 1, 1, 35, 0, 0, 0);       /* failed(EAGAIN): nothing was created */
                return;
            }
            WM.okind[w[0]] = WMK_ZCIMG;
            WM.zc_img = w[0];
            for (si = 0; si < 8 && WM.zci[si].id != 0; si++)
                ;
            if (si < 8) {
                WM.zci[si].id = w[0];
                WM.zci[si].pend = 0;
                WM.zci[si].handle = (u64)w[1] | (u64)w[2] << 32;
            }
            if (WM.zc_fail) {
                wm_ev(w[0], 1, 1, 22, 0, 0, 0);       /* failed(EINVAL) */
                WM.okind[w[0]] = 0;
                WM.zc_img = 0;
            }
        }
        return;
    case WMK_ZCIMG:
        r = wm_rec(k, obj, op);
        memcpy(r->a, w, 20);
        r->na = 5;
        if (op == 0) {                       /* present(seq, x, y, w, h) */
            int si;

            long long due = WM.zc_swallow ? 0 : wm_due_ns(WM.zc_delay_ms);       /* once: the vblank model keeps state (the flip in flight) */

            WM.zc_pend = w[0];
            WM.zc_due = due;
            for (si = 0; si < 8; si++)
                if (WM.zci[si].id == obj) {
                    if (WM.zci[si].pend != 0)
                        WM.zc_bad_present++;
                    WM.zci[si].pend = w[0];
                    WM.zci[si].due = due;
                }
        } else if (op == 1) {                /* destroy */
            int si;

            WM.okind[obj] = 0;
            if (WM.zc_img == obj) {
                WM.zc_img = 0;
                WM.zc_pend = 0;
            }
            for (si = 0; si < 8; si++)
                if (WM.zci[si].id == obj)
                    memset(&WM.zci[si], 0, sizeof(WM.zci[si]));
        }
        return;
    case WMK_VIEWPORTER:
        r = wm_rec(k, obj, op);
        if (op == 1 && w[0] < 512) {         /* get_viewport(id, surface) */
            WM.okind[w[0]] = WMK_VIEW;
            WM.view_id = w[0];
            WM.view_surface = w[1];
        }
        return;
    case WMK_VIEW:
        r = wm_rec(k, obj, op);
        if (op == 2 && obj == WM.view_id) {  /* set_destination(width, height) */
            WM.view_w = w[0];
            WM.view_h = w[1];
        }
        return;
    case WMK_VPMGR:
        r = wm_rec(k, obj, op);
        r->a[0] = w[0]; r->a[1] = w[1]; r->na = 2;      /* create_virtual_pointer(seat, id) */
        if (op == 0 && w[1] < 512)
            WM.okind[w[1]] = WMK_VPTR;
        return;
    case WMK_VPTR:
        r = wm_rec(k, obj, op);
        memcpy(r->a, w, 20);
        r->na = 5;
        return;
    case WMK_SEAT:
        r = wm_rec(k, obj, op);
        r->a[0] = w[0]; r->na = 1;
        if (w[0] < 512 && op == 0) {
            WM.okind[w[0]] = WMK_POINTER;
            WM.pointer_id = w[0];
        } else if (w[0] < 512 && op == 1) {
            WM.okind[w[0]] = WMK_KEYBOARD;
            WM.keyboard_id = w[0];
            wm_keymap(w[0]);
        }
        return;
    case WMK_POINTER:
        r = wm_rec(k, obj, op);
        memcpy(r->a, w, 16);
        r->na = 4;
        if (op == 1) {                       /* release */
            WM.okind[obj] = 0;
            wm_ev(1, 1, 1, obj, 0, 0, 0);
            if (WM.pointer_id == obj)
                WM.pointer_id = 0;
        }
        if (op == 0) {                       /* set_cursor(serial, surface, hot_x, hot_y) */
            struct wm_buf *b = w[1] < 512 ? wm_buf_by_id(WM.attached[w[1]]) : NULL;

            (void)b;
        }
        return;
    case WMK_KEYBOARD:
        r = wm_rec(k, obj, op);
        if (op == 0) {                       /* release */
            WM.okind[obj] = 0;
            wm_ev(1, 1, 1, obj, 0, 0, 0);
            if (WM.keyboard_id == obj)
                WM.keyboard_id = 0;
        }
        return;
    default:
        WM.bad_msgs++;
        r = wm_rec(0, obj, op);
        return;
    }
}

static void wm_parse(void)
{
    u32 off = 0;

    while (WM.rlen - off >= 8) {
        u32 obj, h, size, op;

        memcpy(&obj, WM.rbuf + off, 4);
        memcpy(&h, WM.rbuf + off + 4, 4);
        size = h >> 16;
        op = h & 0xffff;
        if (size < 8 || WM.rlen - off < size)
            break;
        wm_handle(obj, op, WM.rbuf + off + 8, size - 8);
        off += size;
    }
    if (off != 0) {
        memmove(WM.rbuf, WM.rbuf + off, WM.rlen - off);
        WM.rlen -= off;
    }
}

static void wm_reset_conn(void)
{
    int i;

    for (i = 0; i < 16; i++)
        if (WM.pool[i].used) {
            if (WM.pool[i].map != NULL)
                munmap(WM.pool[i].map, WM.pool[i].size);
            close(WM.pool[i].fd);
        }
    for (i = 0; i < WM.nrfds; i++)
        close(WM.rfds[i]);
    memset(WM.okind, 0, sizeof(WM.okind));
    memset(WM.pool, 0, sizeof(WM.pool));
    memset(WM.buf, 0, sizeof(WM.buf));
    memset(WM.attached, 0, sizeof(WM.attached));
    WM.okind[1] = WMK_DISPLAY;
    WM.compositor_id = WM.shm_id = WM.wm_id = WM.seat_id = WM.output_id = 0;
    WM.main_surface = WM.xdg_id = WM.toplevel_id = WM.pointer_id = WM.keyboard_id = 0;
    WM.configured_sent = 0;
    WM.frame_cb = 0;
    WM.frame_due = 0;
    WM.shown_buf = WM.old_buf = 0;
    WM.early_release = 0;
    WM.rlen = 0;
    WM.nrfds = 0;
    WM.late_cb = 0;
    WM.zcmgr_id = WM.zc_img = WM.zc_pend = 0;
    WM.view_id = WM.view_surface = WM.view_w = WM.view_h = 0;
    WM.zc_due = 0;
    memset(WM.zci, 0, sizeof(WM.zci));
}

static void wm_close_conn(void)
{
    if (WM.cfd >= 0) {
        close(WM.cfd);
        WM.cfd = -1;
    }
    wm_reset_conn();
}

static void *wm_main(void *unused)
{
    (void)unused;
    for (;;) {
        struct pollfd p[2];
        int n = 0, ci = -1, li = -1;

        if (__atomic_load_n(&WM.vb_period_us, __ATOMIC_RELAXED) > 0)
            usleep(40);                                 /* the vblank mode answers on a 40 us grid (the plain mode polls with 2 ms) */
        pthread_mutex_lock(&WM.mu);
        if (!WM.running) {
            pthread_mutex_unlock(&WM.mu);
            break;
        }
        if (WM.lfd >= 0) {
            p[n].fd = WM.lfd;
            p[n].events = POLLIN;
            li = n++;
        }
        if (WM.cfd >= 0) {
            p[n].fd = WM.cfd;
            p[n].events = POLLIN;
            ci = n++;
        }
        pthread_mutex_unlock(&WM.mu);
        if (n == 0 || poll(p, (nfds_t)n, __atomic_load_n(&WM.vb_period_us, __ATOMIC_RELAXED) > 0 ? 0 : 2) < 0) {
            usleep(1000);
            continue;
        }
        pthread_mutex_lock(&WM.mu);
        if (li >= 0 && (p[li].revents & POLLIN) && WM.lfd >= 0) {
            int c = accept(WM.lfd, NULL, NULL);

            if (c >= 0) {
                wm_close_conn();
                if (WM.conns < 64)
                    WM.accepted_at[WM.conns] = wm_now_ms();
                WM.conns++;
                if (WM.refuse_conn)
                    close(c);                           /* accepted and dropped at once: what a compositor that is going away looks like */
                else
                    WM.cfd = c;
            }
        }
        if (ci >= 0 && (p[ci].revents & (POLLIN | POLLHUP | POLLERR)) && WM.cfd == p[ci].fd) {
            struct iovec iov = { WM.rbuf + WM.rlen, sizeof(WM.rbuf) - WM.rlen };
            char cb[CMSG_SPACE(sizeof(int) * 4)];
            struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof(cb) };
            ssize_t r = recvmsg(WM.cfd, &mh, MSG_CMSG_CLOEXEC);

            if (r <= 0) {
                if (!(r < 0 && (errno == EAGAIN || errno == EINTR)))
                    wm_close_conn();
            } else {
                struct cmsghdr *cm;

                for (cm = CMSG_FIRSTHDR(&mh); cm != NULL; cm = CMSG_NXTHDR(&mh, cm))
                    if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                        int nf = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int)), i;

                        for (i = 0; i < nf && WM.nrfds < 8; i++)
                            memcpy(&WM.rfds[WM.nrfds++], CMSG_DATA(cm) + i * sizeof(int), sizeof(int));
                    }
                WM.rlen += (u32)r;
                wm_parse();
            }
        }
        if (WM.cfd >= 0 && WM.frame_cb != 0 && WM.frame_due != 0 && now_ns() >= WM.frame_due) {
            u32 cb2 = WM.frame_cb;

            WM.frame_cb = 0;
            WM.frame_due = 0;
            if (WM.early_release) {
                if (WM.shown_buf != 0)
                    wm_ev(WM.shown_buf, 0, 0, 0, 0, 0, 0);  /* release of the buffer just committed, ahead of its callback */
            } else if (WM.old_buf != 0) {
                wm_ev(WM.old_buf, 0, 0, 0, 0, 0, 0);        /* the previous buffer is no longer read: release */
                WM.old_buf = 0;
            }
            wm_ev(cb2, 0, 1, (u32)wm_now_ms(), 0, 0, 0);    /* wl_callback.done */
            wm_ev(1, 1, 1, cb2, 0, 0, 0);                   /* delete_id */
        }
        if (WM.cfd >= 0) {
            int si;

            for (si = 0; si < 8; si++)
                if (WM.zci[si].id != 0 && WM.zci[si].pend != 0 && WM.zci[si].due != 0 && now_ns() >= WM.zci[si].due) {
                    u32 sq = WM.zci[si].pend;

                    WM.zci[si].pend = 0;
                    WM.zci[si].due = 0;
                    wm_ev(WM.zci[si].id, 0, 1, sq, 0, 0, 0);          /* ps5_zc_image.done(seq) */
                }
        }
        pthread_mutex_unlock(&WM.mu);
    }
    return NULL;
}

static int wm_listen(void)
{
    struct sockaddr_un un = { .sun_family = AF_UNIX };
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

    snprintf(WM.path, sizeof(WM.path), "%s/wl.sock", g_dir);
    unlink(WM.path);
    memcpy(un.sun_path, WM.path, strlen(WM.path) + 1);
    if (fd < 0 || bind(fd, (struct sockaddr *)&un, sizeof(un)) != 0 || listen(fd, 4) != 0)
        return -1;
    WM.lfd = fd;
    return 0;
}

static int wm_start(void)
{
    pthread_mutex_init(&WM.mu, NULL);
    pthread_mutex_lock(&WM.mu);
    WM.conf_w = 1024;
    WM.conf_h = 768;
    WM.frame_delay_ms = 20;
    WM.swallow_frames = WM.split_writes = WM.omit_wm_base = WM.refuse_conn = WM.vptr_mgr = 0;
    WM.zc_global = WM.zc_fail = WM.zc_swallow = WM.viewporter = 0;
    WM.zc_eagain = WM.zc_max_images = 0;
    WM.zc_bad_present = 0;
    WM.bad_msgs = 0;
    WM.zc_delay_ms = 30;
    __atomic_store_n(&WM.vb_period_us, 0, __ATOMIC_RELAXED);
    WM.vb_lead_us = WM.vb_flip_us = WM.vb_render_us = WM.vb_t0_ns = WM.vb_busy_until_ns = 0;
    WM.cfd = -1;
    WM.lfd = -1;
    WM.nreq = 0;
    WM.conns = 0;
    WM.serial = 100;
    wm_reset_conn();
    WM.running = 1;
    pthread_mutex_unlock(&WM.mu);
    if (wm_listen() != 0)
        return -1;
    return pthread_create(&WM.th, NULL, wm_main, NULL);
}

static void wm_stop(void)
{
    pthread_mutex_lock(&WM.mu);
    WM.running = 0;
    pthread_mutex_unlock(&WM.mu);
    pthread_join(WM.th, NULL);
    pthread_mutex_lock(&WM.mu);
    wm_close_conn();
    if (WM.lfd >= 0)
        close(WM.lfd);
    WM.lfd = -1;
    unlink(WM.path);
    pthread_mutex_unlock(&WM.mu);
    pthread_mutex_destroy(&WM.mu);
}

/* ---- test controls and queries ---------------------------------------------------------------------------------------------------------------------- */
static int wm_count(int kind, u32 op)
{
    int i, n = 0;

    pthread_mutex_lock(&WM.mu);
    for (i = 0; i < WM.nreq; i++)
        if (WM.req[i].kind == kind && WM.req[i].op == op)
            n++;
    pthread_mutex_unlock(&WM.mu);
    return n;
}

/* the n-th (0-based) recorded request of (kind, op); copied out */
static int wm_get(int kind, u32 op, int n, struct wm_req *out)
{
    int i, found = 0;

    pthread_mutex_lock(&WM.mu);
    for (i = 0; i < WM.nreq; i++)
        if (WM.req[i].kind == kind && WM.req[i].op == op && found++ == n) {
            *out = WM.req[i];
            pthread_mutex_unlock(&WM.mu);
            return 1;
        }
    pthread_mutex_unlock(&WM.mu);
    return 0;
}

static u64 wm_hash_buf(u32 id)
{
    struct wm_buf *b;
    u64 h = 0;

    pthread_mutex_lock(&WM.mu);
    b = wm_buf_by_id(id);
    if (b != NULL)
        h = wm_buf_hash(b);
    pthread_mutex_unlock(&WM.mu);
    return h;
}

static int wm_conns(void) { int n; pthread_mutex_lock(&WM.mu); n = WM.conns; pthread_mutex_unlock(&WM.mu); return n; }
static void wm_drop(void) { pthread_mutex_lock(&WM.mu); wm_close_conn(); pthread_mutex_unlock(&WM.mu); }
static void wm_resize(u32 w, u32 h)
{
    pthread_mutex_lock(&WM.mu);
    WM.conf_w = w;
    WM.conf_h = h;
    if (WM.cfd >= 0 && WM.toplevel_id != 0)
        wm_send_configure();
    pthread_mutex_unlock(&WM.mu);
}
static void wm_close_window(void)
{
    pthread_mutex_lock(&WM.mu);
    if (WM.cfd >= 0 && WM.toplevel_id != 0)
        wm_ev(WM.toplevel_id, 1, 0, 0, 0, 0, 0);
    pthread_mutex_unlock(&WM.mu);
}
static void wm_ping(u32 serial)
{
    pthread_mutex_lock(&WM.mu);
    if (WM.cfd >= 0 && WM.wm_id != 0)
        wm_ev(WM.wm_id, 0, 1, serial, 0, 0, 0);
    pthread_mutex_unlock(&WM.mu);
}
static void wm_raw(const void *b, size_t n)
{
    pthread_mutex_lock(&WM.mu);
    wm_write(b, n, -1);
    pthread_mutex_unlock(&WM.mu);
}
static void wm_late_done(void)
{
    pthread_mutex_lock(&WM.mu);
    if (WM.cfd >= 0 && WM.late_cb != 0) {
        wm_ev(WM.late_cb, 0, 1, 1, 0, 0, 0);
        wm_ev(1, 1, 1, WM.late_cb, 0, 0, 0);
        WM.late_cb = 0;
    }
    pthread_mutex_unlock(&WM.mu);
}
static void wm_caps(u32 caps)
{
    pthread_mutex_lock(&WM.mu);
    if (WM.cfd >= 0 && WM.seat_id != 0)
        wm_ev(WM.seat_id, 0, 1, caps, 0, 0, 0);
    pthread_mutex_unlock(&WM.mu);
}
static void wm_set(int *field, int v) { pthread_mutex_lock(&WM.mu); *field = v; pthread_mutex_unlock(&WM.mu); }

/* focus: keyboard enter (no keys held) and pointer enter at (x, y) in surface coordinates */
static u32 wm_enter(double x, double y)
{
    u32 serial;
    struct wm_msg m;

    pthread_mutex_lock(&WM.mu);
    serial = ++WM.serial;
    if (WM.keyboard_id != 0) {
        wmm_begin(&m, WM.keyboard_id, 1);
        wmm_u32(&m, serial);
        wmm_u32(&m, WM.main_surface);
        wmm_array(&m, (const u32[]){ 0 }, 0);
        wmm_send(&m, -1);
    }
    if (WM.pointer_id != 0)
        wm_ev(WM.pointer_id, 0, 4, serial, WM.main_surface, (u32)(int)(x * 256), (u32)(int)(y * 256));
    pthread_mutex_unlock(&WM.mu);
    return serial;
}
static void wm_key(u32 key, u32 state)
{
    pthread_mutex_lock(&WM.mu);
    if (WM.keyboard_id != 0)
        wm_ev(WM.keyboard_id, 3, 4, ++WM.serial, 1000, key, state);
    pthread_mutex_unlock(&WM.mu);
}
static void wm_kbd_leave(void)
{
    pthread_mutex_lock(&WM.mu);
    if (WM.keyboard_id != 0)
        wm_ev(WM.keyboard_id, 2, 2, ++WM.serial, WM.main_surface, 0, 0);
    pthread_mutex_unlock(&WM.mu);
}
static void wm_motion(double x, double y)
{
    pthread_mutex_lock(&WM.mu);
    if (WM.pointer_id != 0) {
        wm_ev(WM.pointer_id, 2, 3, 1000, (u32)(int)(x * 256), (u32)(int)(y * 256), 0);
        wm_ev(WM.pointer_id, 5, 0, 0, 0, 0, 0);
    }
    pthread_mutex_unlock(&WM.mu);
}
static void wm_button(u32 code, u32 state)
{
    pthread_mutex_lock(&WM.mu);
    if (WM.pointer_id != 0) {
        wm_ev(WM.pointer_id, 3, 4, ++WM.serial, 1000, code, state);
        wm_ev(WM.pointer_id, 5, 0, 0, 0, 0, 0);
    }
    pthread_mutex_unlock(&WM.mu);
}
static void wm_scroll(u32 axis, double px, int discrete)
{
    pthread_mutex_lock(&WM.mu);
    if (WM.pointer_id != 0) {
        wm_ev(WM.pointer_id, 4, 3, 1000, axis, (u32)(int)(px * 256), 0);
        if (discrete != 0)
            wm_ev(WM.pointer_id, 8, 2, axis, (u32)discrete, 0, 0);
        wm_ev(WM.pointer_id, 5, 0, 0, 0, 0, 0);
    }
    pthread_mutex_unlock(&WM.mu);
}

/* ---- observing what the presenter posts to the input devices ------------------------------------------------------------------------------------------- */
struct inev { u32 kind, type, code; int value; };
static struct inev g_inev[4096];
static int g_inn;
static pthread_mutex_t g_inmu = PTHREAD_MUTEX_INITIALIZER;
static int in_hook(lkl_u32 kind, const struct lkl_input_event *ev, lkl_u32 n)
{
    lkl_u32 i;

    pthread_mutex_lock(&g_inmu);
    for (i = 0; i < n && g_inn < 4096; i++)
        g_inev[g_inn++] = (struct inev){ kind, ev[i].type, ev[i].code, ev[i].value };
    pthread_mutex_unlock(&g_inmu);
    return 1;
}
extern int (*dev_input_test_hook)(lkl_u32 kind, const struct lkl_input_event *ev, lkl_u32 n);
static int in_count(void) { int n; pthread_mutex_lock(&g_inmu); n = g_inn; pthread_mutex_unlock(&g_inmu); return n; }
static struct inev in_at(int i) { struct inev e; pthread_mutex_lock(&g_inmu); e = g_inev[i]; pthread_mutex_unlock(&g_inmu); return e; }
static void in_clear(void) { pthread_mutex_lock(&g_inmu); g_inn = 0; pthread_mutex_unlock(&g_inmu); }

/* ---- guest helpers ---------------------------------------------------------------------------------------------------------------------------------------- */
#define WM_WAIT(expr, ms) ({ int _ok = 0; long long _d = now_ns() + (long long)(ms) * 1000000ll; \
    while (now_ns() < _d) { if (expr) { _ok = 1; break; } usleep(500); } if (!_ok && (expr)) _ok = 1; _ok; })

static u32 cfg_word(u32 off);       /* core_gpu_host_virgl_tests.inc */
struct wl_di { u32 w, h, enabled; };
static struct wl_di wl_display_info(void)
{
    struct { struct vh h; struct { u32 x, y, w, h, enabled, flags; } pm[16]; } di;
    struct vreq q;
    u32 used = 0;
    struct wl_di r = { 0, 0, 0 };

    mkh(&di.h, VC_DISPLAY_INFO, 0, 0, 0, 0);
    q = vg_post(&di.h, sizeof(di.h), NULL, 0, sizeof(di));
    if (vg_wait(&q, &used, 4000) == 0) {
        memcpy(&di, q.resp, sizeof(di));
        r.w = di.pm[0].w;
        r.h = di.pm[0].h;
        r.enabled = di.pm[0].enabled;
    }
    return r;
}

static int wl_up(struct gcfg *gc)
{
    gc->wl = 1;
    dev_input_test_hook = in_hook;
    return gpu_up(gc);
}

static void wl_down_all(void)
{
    gpu_down();
    dev_input_test_hook = NULL;
}

/* connected: the display reports the compositor's mode */
static int wl_connected(u32 w, u32 h)
{
    struct wl_di d = wl_display_info();

    return d.enabled == 1 && d.w == w && d.h == h;
}

/* a guest resource of w x h bound to the scanout, filled with a pattern */
static u8 *wl_scanout(u32 id, u32 w, u32 h, u32 seed)
{
    u8 *img = ram_alloc((unsigned long)w * h * 4, 4096);
    struct srect full = { 0, 0, w, h };

    CHECK(sc_create(id, SF_XRGB, w, h) == VR_OK);
    sc_pixels(img, w, full, seed);
    CHECK(sc_attach(id, img, w * h * 4, NULL, 0) == VR_OK);
    CHECK(sc_set_scanout(0, id, full) == VR_UNSPEC); /* server offers no export; no removed SHM route */
    return img;
}

static void test_wl_basic(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct wm_req r;
    const struct srect full = { 0, 0, 1024, 768 };
    struct lkl_gpu_stats before;

    srv_reset();
    CHECK(wm_start() == 0);
    gc.sc_w = 640; gc.sc_h = 480;
    WM.out_desc = "monitor:SNY:82d9:SONY TV";
    WM.out_mhz = 119880;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 5000));
    if (LKL_GPU_EDID) {   /* the guest's EDID names the display the compositor reports */
        u8 e[128];
        u32 size = 0;

        CHECK(edid_fetch(0, e, &size) == VR_EDID && e[8] == 0x4d && e[9] == 0xd9 && e[10] == 1 && e[11] == 0 && memcmp(&e[108 + 5], "SONY TV\n", 8) == 0);
        /* a 120 Hz display: its rate is in the EDID's extension and its period in the config; it goes to 60 Hz while we show on it */
        CHECK(size == 256 && e[126] == 1 && cfg_word(40) == 8341675u);
        CHECK(mmio_rc(R_CONFIG + 4, &(u32){ 1 }, 4, 1) == 0);
        pthread_mutex_lock(&WM.mu);
        wm_ev(WM.output_id, 1, 4, 1, 1920, 1080, 59940);
        pthread_mutex_unlock(&WM.mu);
        CHECK(WM_WAIT((cfg_word(0) & 1u) != 0, 2000));                             /* the DISPLAY event */
        CHECK(edid_fetch(0, e, &size) == VR_EDID && size == 128 && e[126] == 0 && cfg_word(40) == 16683350u);
        CHECK(wl_connected(1024, 768));
    }
    WM.out_desc = NULL;
    WM.out_mhz = 0;
    CHECK(wm_count(WMK_DISPLAY, 1) == 1 && wm_count(WMK_DISPLAY, 0) == 1);
    CHECK(wm_get(WMK_REGISTRY, 0, 0, &r) && r.a[0] == 1 && !strcmp(r.str, "wl_compositor"));
    CHECK(wm_count(WMK_COMPOSITOR, 0) == 1 && wm_count(WMK_WMBASE, 2) == 1);
    CHECK(wm_count(WMK_SURFACE, 6) == 1); /* only the initial configure commit */
    before = gs();
    (void)wl_scanout(1, 1024, 768, 3);
    CHECK(sc_flush(1, full) == VR_OK);
    CHECK(wm_count(WMK_SHM, 0) == 0 && wm_count(WMK_SURFACE, 1) == 0);
    CHECK(wm_count(WMK_SURFACE, 6) == 1 && gs().sc_frames == before.sc_frames);
    CHECK(gs().sc_copy_bytes == before.sc_copy_bytes && gs().fences_pending == 0);
    wl_down_all();
    wm_stop();
    check_baseline("wl_basic");
}

static u32 virgl_create_flags(u32 id, u32 fmt, u32 w, u32 h, u32 flags);

/* Image presentation has no wl_buffer.release: consecutive frames complete
 * through ps5_zc_image.done without buffer-release events. */
static void test_wl_release_before_done(void)
{
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = { 0, 0, 1024, 768 };
    struct vreq q;
    struct vh h;

    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    CHECK(wm_start() == 0);
    wm_set(&WM.zc_global, 1);
    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 5000));
    CHECK(c_ctx_create(11, 2) == VR_OK);
    CHECK(virgl_create_flags(1, SF_XRGB, 1024, 768, 0) == VR_OK);
    CHECK(c_res(VC_ATTACH, 11, 1) == VR_OK);
    CHECK(sc_set_scanout(0, 1, full) == VR_OK);
    for (u32 i = 0; i < 6; i++) {
        q = sc_flush_post(1, full, VF_FENCE, 20u + i);
        CHECK(sc_wait(&q, &h, NULL, 4000) == VR_OK && h.fence == 20u + i);
    }
    CHECK(wm_count(WMK_ZCMGR, 0) == 1 && wm_count(WMK_ZCIMG, 0) == 6);
    CHECK(wm_count(WMK_SURFACE, 6) == 1 && wm_count(WMK_SURFACE, 1) == 0);
    CHECK(gs().fences_pending == 0 && gs().sc_frames == 6);
    CHECK(c_ctx_destroy(11) == VR_OK);
    wl_down_all();
    wm_stop();
    check_baseline("wl_release_before_done");
}

static void test_wl_loss(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct srect full = { 0, 0, 1024, 768 };
    int c0;
    u32 ev = 0, one = 1;

    srv_reset();
    CHECK(wm_start() == 0);
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 5000));
    (void)wl_scanout(1, 1024, 768, 3);
    CHECK(mmio_rc(R_CONFIG, &ev, 4, 0) == 0);
    CHECK(mmio_rc(R_CONFIG + 4, &one, 4, 1) == 0);                                 /* the guest handled the connect event */
    /* A connection loss still unplug/reconnects the guest display when no
     * zero-copy image can be exported. It never creates a fallback SHM pool. */
    c0 = wm_conns();
    wm_drop();
    CHECK(WM_WAIT(({ struct wl_di d = wl_display_info(); d.enabled == 0; }), 2000));
    CHECK(WM_WAIT(({ u32 e2 = 0; (void)mmio_rc(R_CONFIG, &e2, 4, 0); (e2 & 1u) != 0; }), 2000));      /* the DISPLAY event is raised */
    CHECK(sc_flush(1, full) == VR_OK);                                             /* no display: flushes complete at once */
    /* The compositor returns; no copy-based scanout is created. */
    CHECK(WM_WAIT(wm_conns() == c0 + 1, 3000));
    CHECK(WM_WAIT(wl_connected(1024, 768), 3000));
    {
        long long dt = WM.accepted_at[c0] - WM.accepted_at[c0 - 1];

        CHECK(dt >= 450);                                                           /* not before the 0.5 s backoff */
    }
    CHECK(sc_set_scanout(0, 1, full) == VR_UNSPEC);
    CHECK(wm_count(WMK_SHM, 0) == 0 && wm_count(WMK_SURFACE, 6) == 2);
    wl_down_all();
    wm_stop();
    check_baseline("wl_loss");
}

/* A compositor that drops every connection at once: the attempts back off 0.5 s, 1 s, 2 s, 4 s, and a compositor that works is found, after which the delay starts over. */
static void test_wl_backoff(void)
{
    struct gcfg gc = GC_DEFAULT;
    long long t[8];
    int i, n0;

    srv_reset();
    CHECK(wm_start() == 0);
    wm_set(&WM.refuse_conn, 1);
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);                                                         /* the device comes up without a working compositor */
    CHECK(wl_display_info().enabled == 0 && wl_display_info().w == 640);            /* a disconnected connector with the configured mode */
    CHECK(WM_WAIT(wm_conns() >= 5, 12000));
    pthread_mutex_lock(&WM.mu);
    for (i = 0; i < 5; i++)
        t[i] = WM.accepted_at[i];
    pthread_mutex_unlock(&WM.mu);
    /* the lower bounds prove the doubling schedule (a timer cannot fire early); the upper bounds only catch a wrong schedule (the next step would be
     * 2x further out) and leave a loaded machine (TSAN, parallel suites) up to 2.5 s of scheduling delay per step */
    CHECK(t[1] - t[0] >= 450 && t[1] - t[0] < 500 + 2500);                           /* 0.5 s */
    CHECK(t[2] - t[1] >= 950 && t[2] - t[1] < 1000 + 2500);                          /* 1 s */
    CHECK(t[3] - t[2] >= 1950 && t[3] - t[2] < 2000 + 2500);                         /* 2 s */
    CHECK(t[4] - t[3] >= 3950 && t[4] - t[3] < 4000 + 2500);                         /* 4 s */
    n0 = wm_conns();
    wm_set(&WM.refuse_conn, 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 9000));
    CHECK(wm_conns() >= n0 + 1);
    wl_down_all();
    wm_stop();
    check_baseline("wl_backoff");
}

static void test_wl_frame_timeout(void)
{
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = { 0, 0, 1024, 768 };
    struct vreq q;
    struct vh h;
    long long t0, t1;
    int imports, io0;

    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    CHECK(wm_start() == 0);
    wm_set(&WM.zc_global, 1);
    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 5000));
    CHECK(c_ctx_create(11, 2) == VR_OK);
    CHECK(virgl_create_flags(1, SF_XRGB, 1024, 768, 0) == VR_OK);
    CHECK(c_res(VC_ATTACH, 11, 1) == VR_OK);
    CHECK(sc_set_scanout(0, 1, full) == VR_OK);
    imports = srv_count(-1, 0x10B);
    io0 = (int)gs().io_errors;
    wm_set(&WM.zc_swallow, 1);
    t0 = now_ns();
    q = sc_flush_post(1, full, VF_FENCE, 3);
    CHECK(sc_wait(&q, &h, &t1, 6000) == VR_UNSPEC && h.fence == 3);
    CHECK(t1 - t0 >= 60ll * 1000000ll && t1 - t0 < 1000ll * 1000000ll);
    CHECK(scanout_live_is(1));
    /* The guest's fence expires in eight periods; the compositor image is
     * still alive and can answer late without re-import or an IO error. */
    CHECK(wm_count(WMK_ZCIMG, 1) == 0 && wm_count(WMK_ZCMGR, 0) == 1);
    CHECK((int)gs().io_errors == io0);
    wm_set(&WM.zc_swallow, 0);
    q = sc_flush_post(1, full, VF_FENCE, 4);
    pthread_mutex_lock(&WM.mu);
    for (int i = 0; i < 8; i++)
        if (WM.zci[i].pend != 0)
            WM.zci[i].due = now_ns() + 25ll * 1000000ll;
    pthread_mutex_unlock(&WM.mu);
    CHECK(sc_wait(&q, &h, NULL, 4000) == VR_OK && h.fence == 4);
    CHECK(wm_count(WMK_ZCMGR, 0) == 1 && wm_count(WMK_ZCIMG, 1) == 0 &&
          srv_count(-1, 0x10B) == imports && (int)gs().io_errors == io0);
    /* A genuinely dead compositor image still retires at its separate
     * long deadline, and the cached export can then be re-imported. */
    wm_set(&WM.zc_swallow, 1);
    q = sc_flush_post(1, full, VF_FENCE, 5);
    CHECK(sc_wait(&q, &h, NULL, 1000) == VR_UNSPEC && h.fence == 5);
    CHECK(wm_count(WMK_ZCIMG, 1) == 0);
    CHECK(WM_WAIT(wm_count(WMK_ZCIMG, 1) == 1, 3000));
    CHECK((int)gs().io_errors == io0 + 1);
    wm_set(&WM.zc_swallow, 0);
    q = sc_flush_post(1, full, VF_FENCE, 6);
    CHECK(sc_wait(&q, &h, NULL, 1000) == VR_OK && h.fence == 6);
    CHECK(wm_count(WMK_ZCMGR, 0) == 2 && srv_count(-1, 0x10B) == imports);
    CHECK(c_ctx_destroy(11) == VR_OK);
    wl_down_all();
    wm_stop();
    check_baseline("wl_frame_timeout");
}

static void test_wl_resize(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct srect full = { 0, 0, 1024, 768 }, big = { 0, 0, 1280, 720 };
    u8 *img;
    u32 ev = 0, one = 1;

    srv_reset();
    CHECK(wm_start() == 0);
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 5000));
    (void)wl_scanout(1, 1024, 768, 3);
    CHECK(sc_flush(1, full) == VR_OK);
    CHECK(mmio_rc(R_CONFIG, &ev, 4, 0) == 0);
    CHECK(mmio_rc(R_CONFIG + 4, &one, 4, 1) == 0);
    wm_resize(1280, 720);                                                            /* the compositor resizes the window: a new mode */
    CHECK(WM_WAIT(wl_connected(1280, 720), 3000));
    CHECK(WM_WAIT(({ u32 e2 = 0; (void)mmio_rc(R_CONFIG, &e2, 4, 0); (e2 & 1u) != 0; }), 2000));
    CHECK(WM_WAIT(wm_count(WMK_XDG, 4) == 2, 2000));                                                /* both configures were acknowledged */
    img = ram_alloc(1280 * 720 * 4, 4096);
    sc_pixels(img, 1280, big, 8);
    CHECK(sc_create(2, SF_XRGB, 1280, 720) == VR_OK && sc_attach(2, img, 1280 * 720 * 4, NULL, 0) == VR_OK);
    CHECK(sc_set_scanout(0, 2, big) == VR_UNSPEC);                                 /* modeset cannot fall back to SHM when export is unavailable */
    CHECK(sc_flush(2, big) == VR_OK);
    CHECK(wm_count(WMK_SHM, 0) == 0 && wm_count(WMK_POOL, 0) == 0);
    CHECK(wm_count(WMK_SURFACE, 6) == 1);                                          /* configure commit only */
    wl_down_all();
    wm_stop();
    check_baseline("wl_resize");
}

static void test_wl_close_ping(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct wm_req r;
    int c0;

    srv_reset();
    CHECK(wm_start() == 0);
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 5000));
    wm_ping(4242);
    CHECK(WM_WAIT(wm_count(WMK_WMBASE, 3) == 1, 2000) && wm_get(WMK_WMBASE, 3, 0, &r) && r.a[0] == 4242);      /* pong with the serial */
    c0 = wm_conns();
    wm_close_window();                                                               /* xdg_toplevel.close: the display goes, then comes back */
    CHECK(WM_WAIT(wm_conns() == c0 + 1, 4000));
    CHECK(WM_WAIT(wl_connected(1024, 768), 3000));
    wl_down_all();
    wm_stop();
    check_baseline("wl_close_ping");
}

/* BOOT registers only the legacy scanout pair unless PAD_INPUT is set; this host fixture
 * registers each kind explicitly and queries the live virtio-input config write path. */
extern int dev_input_test_config(lkl_u32 kind, u8 select, u8 sub, u8 *size, u8 *data);
static void input_query(u32 kind, u8 select, u8 sub, u8 want_size, const u8 *want)
{
    u8 size = 255, data[128];

    memset(data, 0xff, sizeof(data));
    CHECK(dev_input_test_config(kind, select, sub, &size, data) == 0);
    CHECK(size == want_size);
    CHECK(memcmp(data, want, want_size) == 0);
    for (u32 i = want_size; i < sizeof(data); i++)
        CHECK(data[i] == 0);
}

static void test_input_configs(void)
{
    static const char *const names[] = {
        "InnerOS Keyboard", "InnerOS Tablet", "InnerOS Touchpad", "InnerOS Controller", "InnerOS Mouse",
        "InnerOS Controller", "InnerOS Controller", "InnerOS Controller"
    };
    static const u16 pad_keys[] = { 0x110, 0x14a, 0x145, 0x14d };
    static const u16 game_keys[] = {
        0x130, 0x131, 0x133, 0x134, 0x136, 0x137, 0x138, 0x139,
        0x13a, 0x13b, 0x13c, 0x13d, 0x13e, 0x220, 0x221, 0x222, 0x223
    };
    static const u8 types[] = { 0x0b }, pad_props[] = { 0x05 }, no_bits[] = { 0 };
    u8 data[128] = { 0 }, size;
    int ids[LKL_INPUT_GAMEPAD_4 + 1], i;

    CHECK(dev_input_test_config(LKL_INPUT_TOUCHPAD, 1, 0, &size, data) == LKL_ENXIO);
    CHECK(dev_input_test_config(LKL_INPUT_GAMEPAD, 1, 0, &size, data) == LKL_ENXIO);
    CHECK(dev_input_test_config(LKL_INPUT_MOUSE, 1, 0, &size, data) == LKL_ENXIO);
    CHECK(lkl_dev_input_add(LKL_INPUT_GAMEPAD_4 + 1, NULL) == LKL_EINVAL);
    for (i = 0; i < (int)(sizeof(ids) / sizeof(ids[0])); i++) {
        CHECK(lkl_dev_input_add((u32)i, &ids[i]) == 0);
        CHECK(ids[i] >= 0);
        input_query((u32)i, 1, 0, (u8)strlen(names[i]), (const u8 *)names[i]);
        data[0] = 6; data[2] = 0xf4; data[3] = 0x1a;
        data[4] = (u8)(lkl_input_is_gamepad((u32)i) ? 7 : i == 0 ? 1 : i == 1 ? 3 : i + 2);
        data[6] = 1;
        input_query((u32)i, 3, 0, 8, data);
        memset(data, 0, sizeof(data));
        input_query((u32)i, 2, 0, 0, data); /* no serial */
        input_query((u32)i, 0xff, 0, 0, data);
        CHECK(lkl_dev_input_add((u32)i, NULL) == LKL_EBUSY);
    }
    input_query(LKL_INPUT_KEYBOARD, 0x10, 0, 0, no_bits);
    input_query(LKL_INPUT_TABLET, 0x10, 0, 0, no_bits);
    input_query(LKL_INPUT_TOUCHPAD, 0x10, 0, 1, pad_props);
    input_query(LKL_INPUT_GAMEPAD, 0x10, 0, 0, no_bits);
    {   /* the relative mouse (docs/PS5_INPUT_MOUSE.md): EV_SYN|EV_KEY|EV_REL, BTN_LEFT..BTN_EXTRA, REL_X/Y/WHEEL/HWHEEL + the two hi-res wheels, no ABS, no INPUT_PROP */
        static const u8 mtypes[] = { 0x07 }, mrel[] = { 0x43, 0x19 };
        u8 mkeys[35] = { 0 };

        mkeys[34] = 0x1f;                                   /* codes 0x110..0x114: byte 34, bits 0..4 */
        input_query(LKL_INPUT_MOUSE, 0x10, 0, 0, no_bits);
        input_query(LKL_INPUT_MOUSE, 0x11, 0, 1, mtypes);
        input_query(LKL_INPUT_MOUSE, 0x11, 1, 35, mkeys);
        input_query(LKL_INPUT_MOUSE, 0x11, 2, 2, mrel);     /* REL_X 0, REL_Y 1, REL_HWHEEL 6, REL_WHEEL 8, REL_WHEEL_HI_RES 0x0b, REL_HWHEEL_HI_RES 0x0c */
        input_query(LKL_INPUT_MOUSE, 0x11, 3, 0, no_bits);
        input_query(LKL_INPUT_MOUSE, 0x12, 0, 0, no_bits);
        input_query(LKL_INPUT_MOUSE, 0x12, 1, 0, no_bits);
    }
    input_query(LKL_INPUT_TOUCHPAD, 0x11, 0, 1, types);
    input_query(LKL_INPUT_GAMEPAD, 0x11, 0, 1, types);
    input_query(LKL_INPUT_KEYBOARD, 0x11, 0, 0, no_bits); /* old queries unchanged */
    for (i = 1; i <= 248; i++)
        data[i / 8] |= 1u << (i % 8);
    input_query(LKL_INPUT_KEYBOARD, 0x11, 1, 32, data);
    memset(data, 0, sizeof(data));
    data[0] = 7;
    input_query(LKL_INPUT_KEYBOARD, 0x11, 0x11, 1, data);
    memset(data, 0, sizeof(data));
    for (i = 0x110; i <= 0x115; i++)
        data[i / 8] |= 1u << (i % 8);
    data[0x116 / 8] |= 1u << (0x116 % 8);
    input_query(LKL_INPUT_TABLET, 0x11, 1, 35, data);
    memset(data, 0, sizeof(data));
    data[0] = 3;
    input_query(LKL_INPUT_TABLET, 0x11, 3, 1, data);
    data[0] = 0;
    data[6 / 8] |= 1u << (6 % 8);
    data[8 / 8] |= 1u << (8 % 8);
    input_query(LKL_INPUT_TABLET, 0x11, 2, 2, data);
    memset(data, 0, sizeof(data));
    for (i = 0; i < (int)(sizeof(pad_keys) / sizeof(pad_keys[0])); i++)
        data[pad_keys[i] / 8] |= 1u << (pad_keys[i] % 8);
    input_query(LKL_INPUT_TOUCHPAD, 0x11, 1, 42, data);
    memset(data, 0, sizeof(data));
    for (i = 0; i < (int)(sizeof(game_keys) / sizeof(game_keys[0])); i++)
        data[game_keys[i] / 8] |= 1u << (game_keys[i] % 8);
    input_query(LKL_INPUT_GAMEPAD, 0x11, 1, 69, data);
    memset(data, 0, sizeof(data));
    for (i = 0; i < 4; i++) {
        static const u8 code[] = { 0x2f, 0x39, 0x35, 0x36 };
        data[code[i] / 8] |= 1u << (code[i] % 8);
    }
    data[0] |= 0x03; /* INPUT_MT_POINTER exposes primary ABS_X/Y as well. */
    input_query(LKL_INPUT_TOUCHPAD, 0x11, 3, 8, data);
    memset(data, 0, sizeof(data));
    for (i = 0; i < 6; i++)
        data[0] |= 1u << i;
    data[2] = 3;
    input_query(LKL_INPUT_GAMEPAD, 0x11, 3, 3, data);
    memset(data, 0, sizeof(data));
    input_query(LKL_INPUT_TOUCHPAD, 0x11, 2, 0, data); /* no REL pointer motion */
    input_query(LKL_INPUT_GAMEPAD, 0x11, 2, 0, data);
    for (i = 0; i < 6; i++) {
        static const u8 code[] = { 0, 1, 0x2f, 0x39, 0x35, 0x36 };
        static const u32 min[] = { 0, 0, 0, 0xffffffffu, 0, 0 };
        static const u32 max[] = { 1919, 1079, 1, 65535, 1919, 1079 };
        u32 bounds[5] = { min[i], max[i], 0, 0, (i == 0 || i == 1 || i == 4 || i == 5) ? LKL_INPUT_TOUCHPAD_RES : 0 };   /* the position axes carry one resolution (units/mm) */

        input_query(LKL_INPUT_TOUCHPAD, 0x12, code[i], 20, (const u8 *)bounds);
    }
    for (i = 0; i <= 17; i++) {
        u32 bounds[5] = { i >= 16 ? 0xffffffffu : 0, i >= 16 ? 1u : 255u, 0, 0, 0 };

        if (i >= 6 && i < 16)
            continue;
        input_query(LKL_INPUT_GAMEPAD, 0x12, (u8)i, 20, (const u8 *)bounds);
    }
    {
        u32 bounds[5] = { 0, LKL_INPUT_ABS_MAX, 0, 0, 0 };

        input_query(LKL_INPUT_TABLET, 0x12, 0, 20, (const u8 *)bounds);
        input_query(LKL_INPUT_TABLET, 0x12, 1, 20, (const u8 *)bounds);
    }
    memset(data, 0, sizeof(data));
    input_query(LKL_INPUT_TOUCHPAD, 0x12, 2, 0, data);
    input_query(LKL_INPUT_GAMEPAD, 0x12, 6, 0, data);
    input_query(LKL_INPUT_KEYBOARD, 0x12, 0, 0, data);
}

static void test_wl_input(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct wm_req r;
    u32 cur[64 * 64];
    u8 *cimg;
    u32 serial, i;
    int n = 0;

    srv_reset();
    CHECK(wm_start() == 0);
    gc.sc_w = 640; gc.sc_h = 480;
    in_clear();
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 5000));
    test_input_configs();
    (void)wl_scanout(1, 1024, 768, 3);
    CHECK(WM_WAIT(wm_count(WMK_SEAT, 0) == 1 && wm_count(WMK_SEAT, 1) == 1, 2000));
    CHECK(WM_WAIT(WM.keyboard_id != 0, 1000));
    serial = wm_enter(512, 384);
    CHECK(WM_WAIT(in_count() >= 3, 2000));                                         /* the enter position: ABS_X, ABS_Y, SYN */
    {
        struct inev e0 = in_at(0), e1 = in_at(1), e2 = in_at(2);
        u32 want_x = (u32)(((long long)(512 * 256) * 32767 + (1024 - 1) * 256 - 1) / ((1024 - 1) * 256)), want_y = (u32)(((long long)(384 * 256) * 32767 + (768 - 1) * 256 - 1) / ((768 - 1) * 256));

        CHECK(e0.kind == LKL_INPUT_TABLET && e0.type == 3 && e0.code == 0 && (u32)e0.value == want_x);
        CHECK(e1.type == 3 && e1.code == 1 && (u32)e1.value == want_y && e2.type == 0 && e2.code == 0);
    }
    in_clear();
    wm_motion(0, 767);
    CHECK(WM_WAIT(in_count() >= 3, 2000) && in_at(0).value == 0 && in_at(1).value == 32767);
    in_clear();
    wm_motion(1023, 0);
    CHECK(WM_WAIT(in_count() >= 3, 2000) && in_at(0).value == 32767 && in_at(1).value == 0);
    in_clear();
    wm_button(0x110, 1);
    wm_button(0x110, 0);
    CHECK(WM_WAIT(in_count() >= 4, 2000));
    CHECK(in_at(0).kind == LKL_INPUT_TABLET && in_at(0).type == 1 && in_at(0).code == 0x110 && in_at(0).value == 1 && in_at(1).type == 0);
    CHECK(in_at(2).type == 1 && in_at(2).code == 0x110 && in_at(2).value == 0);
    in_clear();
    wm_scroll(0, 30, 2);                                                           /* two notches down: REL_WHEEL -2 */
    CHECK(WM_WAIT(in_count() >= 2, 2000));
    CHECK(in_at(0).type == 2 && in_at(0).code == 8 && in_at(0).value == -2 && in_at(1).type == 0);
    in_clear();
    wm_scroll(1, 12, 1);                                                           /* one notch right: REL_HWHEEL +1 */
    CHECK(WM_WAIT(in_count() >= 2, 2000));
    CHECK(in_at(0).type == 2 && in_at(0).code == 6 && in_at(0).value == 1);
    in_clear();
    wm_scroll(0, 25, 0);                                                           /* continuous: 25 px = two steps, 5 px carry over */
    CHECK(WM_WAIT(in_count() >= 2, 2000));
    CHECK(in_at(0).type == 2 && in_at(0).code == 8 && in_at(0).value == -2);
    in_clear();
    wm_scroll(0, 5, 0);                                                            /* 5 + 5 = 10: one step */
    CHECK(WM_WAIT(in_count() >= 2, 2000));
    CHECK(in_at(0).type == 2 && in_at(0).code == 8 && in_at(0).value == -1);
    in_clear();
    wm_key(30, 1);
    wm_key(30, 0);
    wm_key(31, 1);
    CHECK(WM_WAIT(in_count() >= 6, 2000));
    CHECK(in_at(0).kind == LKL_INPUT_KEYBOARD && in_at(0).type == 1 && in_at(0).code == 30 && in_at(0).value == 1);
    CHECK(in_at(2).code == 30 && in_at(2).value == 0 && in_at(4).code == 31 && in_at(4).value == 1);
    in_clear();
    wm_kbd_leave();                                                                /* the surface lost the keyboard: key 31 is still down, the guest must see it released */
    CHECK(WM_WAIT(in_count() >= 2, 2000));
    CHECK(in_at(0).kind == LKL_INPUT_KEYBOARD && in_at(0).type == 1 && in_at(0).code == 31 && in_at(0).value == 0 && in_at(1).type == 0);
    /* the guest's cursor becomes the compositor's pointer image: a 32x32 ARGB image, hot spot (3, 5) */
    cimg = ram_alloc(32 * 32 * 4, 4096);
    for (i = 0; i < 32 * 32; i++) {
        u32 px = 0x80000000u | i * 0x10203u;

        memcpy(cimg + 4u * i, &px, 4);
    }
    CHECK(sc_create(3, SF_ARGB, 32, 32) == VR_OK && sc_attach(3, cimg, 32 * 32 * 4, NULL, 0) == VR_OK);
    CHECK(sc_cursor(VC_UPDATE_CURSOR, 0, 7, 9, 3, 3, 5));
    CHECK(WM_WAIT(wm_count(WMK_POINTER, 0) >= 1, 2000) && (n = wm_count(WMK_POINTER, 0)) >= 1);
    CHECK(wm_get(WMK_POINTER, 0, n - 1, &r) && r.a[0] == serial && r.a[1] != 0 && r.a[2] == 3 && r.a[3] == 5);
    memset(cur, 0, sizeof(cur));
    for (i = 0; i < 32; i++)
        memcpy(&cur[i * 64], cimg + 4u * 32u * i, 32 * 4);
    {   /* No scanout SHM pool exists: the cursor alone has one ARGB buffer. */
        struct wm_req b;

        CHECK(wm_count(WMK_POOL, 0) == 1 && wm_get(WMK_POOL, 0, 0, &b) &&
              b.a[2] == 64 && b.a[3] == 64 && b.a[4] == 256 && b.a[5] == 0);
        CHECK(wm_hash_buf(b.a[0]) == sc_hash((const u8 *)cur, sizeof(cur)));
    }
    CHECK(sc_cursor(VC_UPDATE_CURSOR, 0, 0, 0, 0, 0, 0));                           /* hide: set_cursor(serial, NULL) */
    CHECK(WM_WAIT(wm_count(WMK_POINTER, 0) == n + 1, 2000) && wm_get(WMK_POINTER, 0, n, &r) && r.a[0] == serial && r.a[1] == 0);
    wl_down_all();
    wm_stop();
    check_baseline("wl_input");
}

/* The pointer's absolute value is exact for EVERY pixel under the three ways a guest can read it back (libinput floor(abs * extent / 32768), X-style floor(abs * (extent - 1) / 32767), rounded), on the PS5's
 * output sizes: ceil(p * 32767 / (extent - 1)); the ends map to 0 and 32767, out-of-range positions clamp. */
static void test_wl_abs_exact(void)
{
    static const u32 ext[] = { 640, 1024, 768, 1080, 1280, 1920, 2560, 3840, 2160 };
    u32 k, p;

    for (k = 0; k < sizeof(ext) / sizeof(ext[0]); k++) {
        const u32 e = ext[k];

        for (p = 0; p < e; p++) {
            const u32 a = gpu_wl_scale_abs(p * 256u, e);
            const u32 f1 = (u32)((unsigned long long)a * e / 32768u);
            const u32 f2 = (u32)((unsigned long long)a * (e - 1u) / 32767u);
            const u32 f3 = (u32)(((unsigned long long)a * (e - 1u) + 16383u) / 32767u);

            CHECK(a <= 32767u && f1 == p && f2 == p && f3 == p);
        }
        CHECK(gpu_wl_scale_abs(0, e) == 0 && gpu_wl_scale_abs((e - 1u) * 256u, e) == 32767u);
        CHECK(gpu_wl_scale_abs((e + 50u) * 256u, e) == 32767u && gpu_wl_scale_abs((u32)-256, e) == 0);      /* off-screen clamps (negative = fixed < 0) */
    }
    CHECK(gpu_wl_scale_abs(100, 1) == 0 && gpu_wl_scale_abs(100, 0) == 0);
}

/* LKL_TARGET_GUEST_POINTER (the PS5 value, set by the host build): the guest cursor's position (MOVE_CURSOR, and the position an UPDATE_CURSOR carries) reaches the compositor as an absolute
 * zwlr_virtual_pointer_v1 motion in the guest scanout's coordinates, once per change; the manager is optional. */
static void test_wl_vptr(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct wm_req r;
    int n;

    srv_reset();
    CHECK(wm_start() == 0);
    wm_set(&WM.vptr_mgr, 1);
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 5000));
    (void)wl_scanout(1, 1024, 768, 3);
    CHECK(WM_WAIT(wm_count(WMK_REGISTRY, 0) == 6, 2000));
    CHECK(wm_get(WMK_REGISTRY, 0, 5, &r) && r.a[0] == 6 && r.a[1] == 1 && !strcmp(r.str, "zwlr_virtual_pointer_manager_v1"));
    CHECK(WM_WAIT(wm_count(WMK_VPMGR, 0) == 1, 2000) && wm_get(WMK_VPMGR, 0, 0, &r) && r.a[0] != 0 && r.a[1] != 0);       /* create_virtual_pointer(seat, id) */
    CHECK(sc_cursor(VC_MOVE_CURSOR, 0, 100, 50, 0, 0, 0));
    CHECK(WM_WAIT(wm_count(WMK_VPTR, 1) == 1, 2000) && wm_get(WMK_VPTR, 1, 0, &r) && r.a[1] == 100 && r.a[2] == 50 && r.a[3] == 1024 && r.a[4] == 768);
    CHECK(WM_WAIT(wm_count(WMK_VPTR, 4) == 1, 2000));                               /* frame */
    CHECK(sc_cursor(VC_MOVE_CURSOR, 0, 100, 50, 0, 0, 0));                          /* unchanged: nothing sent */
    CHECK(sc_cursor(VC_MOVE_CURSOR, 0, 9999, 7, 0, 0, 0));                          /* clamped to the last pixel */
    CHECK(WM_WAIT(wm_count(WMK_VPTR, 1) == 2, 2000) && wm_get(WMK_VPTR, 1, 1, &r) && r.a[1] == 1023 && r.a[2] == 7);
    n = wm_count(WMK_VPTR, 1);
    CHECK(sc_cursor(VC_UPDATE_CURSOR, 0, 20, 30, 0, 0, 0));                         /* an UPDATE carries a position too (hidden image: no resource) */
    CHECK(WM_WAIT(wm_count(WMK_VPTR, 1) == n + 1, 2000) && wm_get(WMK_VPTR, 1, n, &r) && r.a[1] == 20 && r.a[2] == 30);
    {   /* The hotspot.  The guest's cursor plane position (CRTC_X/Y) is the image's TOP-LEFT; the pixel that clicks is that + the hotspot (drivers/gpu/drm/drm_plane.c, "hotspot properties").  The compositor
         * draws the image with its hotspot ON the virtual pointer, so the pointer the core sends must be plane + hotspot: the drawn tip and the guest's click then coincide.  Sending the plane position drew
         * the tip (hot_x, hot_y) up-left of the click. */
        const u32 hx = 17, hy = 23;
        u8 *himg = ram_alloc(32 * 32 * 4, 4096);
        u32 px = 0xff102030u, i;

        for (i = 0; i < 32 * 32; i++)
            memcpy(himg + 4u * i, &px, 4);
        CHECK(sc_create(3, SF_ARGB, 32, 32) == VR_OK && sc_attach(3, himg, 32 * 32 * 4, NULL, 0) == VR_OK);
        n = wm_count(WMK_VPTR, 1);
        CHECK(sc_cursor(VC_UPDATE_CURSOR, 0, 100, 200, 3, hx, hy));                 /* plane top-left (100,200), hotspot (17,23): the guest clicks at (117,223) */
        CHECK(WM_WAIT(wm_count(WMK_VPTR, 1) == n + 1, 2000) && wm_get(WMK_VPTR, 1, n, &r) && r.a[1] == 100 + hx && r.a[2] == 200 + hy);
        CHECK(sc_cursor(VC_MOVE_CURSOR, 0, 110, 210, 0, 0, 0));                     /* a MOVE has no hotspot: the one of the last UPDATE applies */
        CHECK(WM_WAIT(wm_count(WMK_VPTR, 1) == n + 2, 2000) && wm_get(WMK_VPTR, 1, n + 1, &r) && r.a[1] == 110 + hx && r.a[2] == 210 + hy);
        CHECK(sc_cursor(VC_UPDATE_CURSOR, 0, 110, 210, 3, 4, 6));                   /* the hotspot changes, the plane does not: the pointer follows */
        CHECK(WM_WAIT(wm_count(WMK_VPTR, 1) == n + 3, 2000) && wm_get(WMK_VPTR, 1, n + 2, &r) && r.a[1] == 114 && r.a[2] == 216);
        CHECK(sc_cursor(VC_MOVE_CURSOR, 0, -3, -6, 0, 0, 0));                       /* the pointer nearer to the corner than the hotspot's offset in the image: the plane is off-screen, the pointer is not */
        CHECK(WM_WAIT(wm_count(WMK_VPTR, 1) == n + 4, 2000) && wm_get(WMK_VPTR, 1, n + 3, &r) && r.a[1] == 1 && r.a[2] == 0);
        CHECK(sc_cursor(VC_MOVE_CURSOR, 0, -9, -9, 0, 0, 0));                       /* the hotspot itself off-screen: clamped to the first pixel */
        CHECK(WM_WAIT(wm_count(WMK_VPTR, 1) == n + 5, 2000) && wm_get(WMK_VPTR, 1, n + 4, &r) && r.a[1] == 0 && r.a[2] == 0);
        n += 2;
        CHECK(sc_cursor(VC_UPDATE_CURSOR, 0, 50, 60, 0, 0, 0));                     /* hidden: no image, no hotspot */
        CHECK(WM_WAIT(wm_count(WMK_VPTR, 1) == n + 4, 2000) && wm_get(WMK_VPTR, 1, n + 3, &r) && r.a[1] == 50 && r.a[2] == 60);
        CHECK(sc_cursor(VC_UPDATE_CURSOR, 0, 1000, 760, 3, 60, 60));                /* hotspot pushes past the edge: clamped to the last pixel */
        CHECK(WM_WAIT(wm_count(WMK_VPTR, 1) == n + 5, 2000) && wm_get(WMK_VPTR, 1, n + 4, &r) && r.a[1] == 1023 && r.a[2] == 767);
    }
    wl_down_all();
    wm_stop();
    check_baseline("wl_vptr");
    /* a compositor without the manager: positions are dropped, nothing breaks */
    srv_reset();
    CHECK(wm_start() == 0);
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 5000));
    (void)wl_scanout(1, 1024, 768, 3);
    CHECK(sc_cursor(VC_MOVE_CURSOR, 0, 100, 50, 0, 0, 0));
    CHECK(wm_count(WMK_VPMGR, 0) == 0 && wm_count(WMK_VPTR, 1) == 0);
    wl_down_all();
    wm_stop();
    check_baseline("wl_vptr_none");
}

/* A guest mode smaller than the display: the compositor scales the image to the display (aspect kept, centered), so the pointer must land on the shown pixel.  Sending the guest's position as if the mode were the
 * display's drew the cursor at half of where it clicks (1920x1080 on a 3840x2160 display). */
static void test_wl_vptr_mode(void)
{
    static const struct { u32 w, h, x, y, dx, dy; } m[] = {
        { 1024, 768, 100, 50, 100, 50 },                                            /* the display's own mode */
        { 512, 384, 101, 51, 202, 102 },                                            /* same aspect: x2 */
        { 512, 288, 10, 20, 20, 96 + 40 },                                          /* wider: x2, bars of 96 above and below */
        { 384, 384, 30, 40, 128 + 60, 80 },                                         /* narrower: x2, bars of 128 left and right */
    };
    struct gcfg gc = GC_DEFAULT;
    struct wm_req r;
    u32 i;
    int n;

    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    CHECK(wm_start() == 0);
    wm_set(&WM.vptr_mgr, 1);
    wm_set(&WM.zc_global, 1);
    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 5000));
    CHECK(c_ctx_create(11, 2) == VR_OK);
    for (i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
        const struct srect full = { 0, 0, m[i].w, m[i].h };

        n = wm_count(WMK_VPTR, 1);
        CHECK(sc_cursor(VC_MOVE_CURSOR, 0, m[i].x, m[i].y, 0, 0, 0));               /* the cursor queue overtakes the mode change: sent again once the mode is known */
        CHECK(WM_WAIT(wm_count(WMK_VPTR, 1) == n + 1, 2000));
        CHECK(virgl_create_flags(1 + i, SF_XRGB, m[i].w, m[i].h, 0) == VR_OK && c_res(VC_ATTACH, 11, 1 + i) == VR_OK);
        CHECK(sc_set_scanout(0, 1 + i, full) == VR_OK);
        CHECK(WM_WAIT(wm_count(WMK_VPTR, 1) == n + 2, 2000) && wm_get(WMK_VPTR, 1, n + 1, &r) &&
              r.a[1] == m[i].dx && r.a[2] == m[i].dy && r.a[3] == 1024 && r.a[4] == 768);
        n = wm_count(WMK_VPTR, 1);
        CHECK(sc_cursor(VC_MOVE_CURSOR, 0, m[i].x + 1, m[i].y, 0, 0, 0));           /* a move in the mode */
        CHECK(WM_WAIT(wm_count(WMK_VPTR, 1) == n + 1, 2000) && wm_get(WMK_VPTR, 1, n, &r) && r.a[1] == m[i].dx + (i ? 2 : 1) && r.a[2] == m[i].dy);
    }
    n = wm_count(WMK_VPTR, 1);
    CHECK(sc_cursor(VC_MOVE_CURSOR, 0, 9999, 9999, 0, 0, 0));                       /* the last pixel of the mode, not of the display */
    CHECK(WM_WAIT(wm_count(WMK_VPTR, 1) == n + 1, 2000) && wm_get(WMK_VPTR, 1, n, &r) && r.a[1] == 128 + 766 && r.a[2] == 766);
    CHECK(c_ctx_destroy(11) == VR_OK);
    wl_down_all();
    wm_stop();
    check_baseline("wl_vptr_mode");
}

/* The cursor image is shown as large as the guest's picture: scaled with the mode, its hotspot too, and again when the mode changes under a cursor that does not.  Unscaled it was half the size of the cursor the
 * guest draws itself (1920x1080 on a 3840x2160 display). */
static void test_wl_cursor_scale(void)
{
    static const struct { u32 w, h, dw, dh, hx, hy; } m[] = {
        { 1024, 768, 64, 64, 5, 7 },                                                /* the display's own mode: as the guest made it */
        { 512, 384, 128, 128, 10, 14 },
        { 640, 384, 102, 102, 8, 11 },                                              /* wider: x1.6 */
        { 384, 384, 128, 128, 10, 14 },                                             /* narrower: x2 */
    };
    struct gcfg gc = GC_DEFAULT;
    struct wm_req r;
    u8 *img;
    u32 i;
    int n;

    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    CHECK(wm_start() == 0);
    wm_set(&WM.viewporter, 1);
    wm_set(&WM.zc_global, 1);
    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 5000));
    CHECK(WM_WAIT(WM.pointer_id != 0, 2000));
    wm_enter(10, 10);
    CHECK(c_ctx_create(11, 2) == VR_OK);
    img = ram_alloc(32 * 32 * 4, 4096);
    memset(img, 0xff, 32 * 32 * 4);
    CHECK(sc_create(20, SF_ARGB, 32, 32) == VR_OK && sc_attach(20, img, 32 * 32 * 4, NULL, 0) == VR_OK);
    CHECK(sc_cursor(VC_UPDATE_CURSOR, 0, 100, 100, 20, 5, 7));
    CHECK(WM_WAIT(wm_count(WMK_POINTER, 0) == 1, 2000));
    for (i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
        const struct srect full = { 0, 0, m[i].w, m[i].h };

        n = wm_count(WMK_POINTER, 0);
        CHECK(virgl_create_flags(1 + i, SF_XRGB, m[i].w, m[i].h, 0) == VR_OK && c_res(VC_ATTACH, 11, 1 + i) == VR_OK);
        CHECK(sc_set_scanout(0, 1 + i, full) == VR_OK);                             /* no new image from the guest */
        CHECK(WM_WAIT(wm_count(WMK_POINTER, 0) == n + 1, 2000) && wm_get(WMK_POINTER, 0, n, &r) && r.a[1] != 0 && r.a[2] == m[i].hx && r.a[3] == m[i].hy);
        CHECK(wm_get(WMK_SURFACE, 6, wm_count(WMK_SURFACE, 6) - 1, &r) && r.w == m[i].dw && r.h == m[i].dh);
    }
    CHECK(WM.bad_msgs == 0 && wm_count(WMK_VIEWPORTER, 1) == 1);
    CHECK(c_ctx_destroy(11) == VR_OK);
    wl_down_all();
    wm_stop();
    check_baseline("wl_cursor_scale");
}

/* Seat capabilities come and go (a virtual pointer or keyboard appears and disappears): the client releases the dead objects and takes new ones, so events keep flowing. */
static void test_wl_caps(void)
{
    struct gcfg gc = GC_DEFAULT;

    srv_reset();
    CHECK(wm_start() == 0);
    gc.sc_w = 640; gc.sc_h = 480;
    in_clear();
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 5000));
    CHECK(WM_WAIT(wm_count(WMK_SEAT, 0) == 1 && wm_count(WMK_SEAT, 1) == 1 && WM.pointer_id != 0 && WM.keyboard_id != 0, 2000));
    wm_caps(0);                                                                    /* every device went away */
    CHECK(WM_WAIT(wm_count(WMK_POINTER, 1) == 1 && wm_count(WMK_KEYBOARD, 0) == 1, 2000));
    CHECK(WM_WAIT(WM.pointer_id == 0 && WM.keyboard_id == 0, 1000));
    wm_caps(3);                                                                    /* and came back: new objects */
    CHECK(WM_WAIT(wm_count(WMK_SEAT, 0) == 2 && wm_count(WMK_SEAT, 1) == 2, 2000));
    CHECK(WM_WAIT(WM.pointer_id != 0 && WM.keyboard_id != 0, 2000));
    (void)wm_enter(10, 10);
    in_clear();
    wm_key(44, 1);
    wm_motion(5, 5);
    CHECK(WM_WAIT(in_count() >= 5, 2000));                                         /* the new keyboard and pointer deliver */
    wl_down_all();
    wm_stop();
    check_baseline("wl_caps");
}

/* A compositor that misbehaves: every kind of garbage ends the connection, never the device; it reconnects and works. */
static void test_wl_hostile(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct srect full = { 0, 0, 1024, 768 };
    int k, c0;

    srv_reset();
    CHECK(wm_start() == 0);
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 5000));
    (void)wl_scanout(1, 1024, 768, 3);
    for (k = 0; k < 7; k++) {
        u32 big[2] = { 1, (0x2000u << 16) | 0 };                                    /* a message of 8 KiB */
        u32 odd[2] = { 1, (13u << 16) | 1 };                                        /* a size that is not a multiple of 4 */
        u32 tiny[2] = { 1, (4u << 16) | 1 };
        u32 err[6] = { 1, (24u << 16) | 0, 5, 7, 0, 0 };                            /* wl_display.error(object 5, code 7, message "") */
        u32 delid[3] = { 1, (12u << 16) | 1, 9999 };                                /* delete_id of an id out of range */
        u32 unk[2] = { 400, (8u << 16) | 3 };                                       /* an event for an id the client never made: ignored (a destroyed object's events may still arrive) */
        u32 glob[8] = { 2, (28u << 16) | 0, 77, 0x7fffffffu, 0x41414141u, 4, 0, 0 };   /* global with a string longer than the message */
        const u32 *msg[] = { big, odd, tiny, err, delid, unk, glob };
        const u32 len[] = { 8, 8, 8, 24, 12, 8, 32 };

        c0 = wm_conns();
        wm_raw(msg[k], len[k]);
        if (k == 5) {                                                                /* the ignorable one: the connection survives */
            sleep_ms(100);
            CHECK(wm_conns() == c0 && wl_connected(1024, 768));
            continue;
        }
        CHECK(WM_WAIT(wm_conns() == c0 + 1, 6000));                                 /* dropped and re-made */
        CHECK(WM_WAIT(wl_connected(1024, 768), 6000));
    }
    CHECK(sc_flush(1, full) == VR_OK);
    wl_down_all();
    wm_stop();
    check_baseline("wl_hostile");
}

/* A compositor without xdg_wm_base cannot show a window: the handshake fails, the display stays disconnected and the client keeps trying. */
static void test_wl_no_wm_base(void)
{
    struct gcfg gc = GC_DEFAULT;
    int c0;

    srv_reset();
    CHECK(wm_start() == 0);
    wm_set(&WM.omit_wm_base, 1);
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wm_conns() >= 2, 6000));
    CHECK(wl_display_info().enabled == 0);
    c0 = wm_conns();
    wm_set(&WM.omit_wm_base, 0);
    CHECK(WM_WAIT(wm_conns() > c0, 8000));
    CHECK(WM_WAIT(wl_connected(1024, 768), 6000));
    wl_down_all();
    wm_stop();
    check_baseline("wl_no_wm_base");
}

/* The whole flow with the compositor writing every byte separately (messages and ancillary data arrive in pieces). */
static void test_wl_split(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct srect full = { 0, 0, 1024, 768 };
    struct wm_req c;

    srv_reset();
    CHECK(wm_start() == 0);
    wm_set(&WM.split_writes, 1);
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 20000));
    (void)wl_scanout(1, 1024, 768, 3);
    CHECK(sc_flush(1, full) == VR_OK);
    CHECK(WM_WAIT(wm_get(WMK_XDG, 4, 0, &c), 2000) && c.a[0] == 101);    /* split configure was parsed and acknowledged (the compositor, still writing its events byte by byte, reads the answer later) */
    CHECK(wm_count(WMK_SURFACE, 6) == 1 && wm_count(WMK_SHM, 0) == 0);
    wl_down_all();
    wm_stop();
    check_baseline("wl_split");
}
