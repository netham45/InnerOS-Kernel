/*
 * dev_gpu_wl.c - the Wayland surface presenter of the virtio-gpu scanout (plan docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.20): an in-kernel Wayland CLIENT with a fixed interface subset that shows the
 * guest's scanout as ONE fullscreen xdg toplevel of the outer compositor and feeds the compositor's keyboard and pointer to the virtio-input devices.  It is not a proxy: the connection
 * (connectat on lkl_gpu_cfg.wl_dirfd + wl_name) belongs to this client alone.  Everything runs on the lkl-gpu worker; socket readiness comes through the GPU kqueue (cookie GPU_CK_WL).
 *
 * WIRE. AF_UNIX SOCK_STREAM; messages are host-endian words. Only the cursor's wl_shm pool and the keyboard keymap carry descriptors (SCM_RIGHTS);
 * scanout frames use the fd-less ps5_zc_scanout image protocol. A message longer than WL_MSG_MAX, shorter than 8 bytes or
 * with a size that is not a multiple of 4, wl_display.error, a delete_id out of range, or arguments that do not fit the message end the connection; an event for an id the client does not
 * know is ignored (the events of a destroyed object may still be in flight until the server's delete_id).
 *
 * INTERFACES (client side requests marked ->, events <-):
 *   wl_display        -> sync, get_registry                    <- error (the connection ends), delete_id
 *   wl_registry       -> bind (wl_compositor <= 4, wl_shm 1, xdg_wm_base <= 3, wl_seat <= 5, wl_output <= 3, ps5_zc_scanout: first global of each)  <- global, global_remove
 *   wl_compositor     -> create_surface;  wl_surface -> commit, set_buffer_scale  <- enter/leave (ignored)
 *   wl_shm            -> create_pool for the pointer cursor only; wl_shm_pool -> create_buffer, destroy; wl_buffer <- release
 *   xdg_wm_base       -> get_xdg_surface, pong  <- ping;  xdg_surface -> get_toplevel, ack_configure  <- configure;  xdg_toplevel -> set_title, set_app_id, set_fullscreen(NULL)
 *                     <- configure (width, height), close (the connection is dropped and re-made: the window was closed)
 *   wl_seat           <- capabilities: get_pointer / get_keyboard once;  wl_output <- mode (current), done, scale (recorded only)
 *   wl_pointer        -> set_cursor  <- enter, leave, motion, button, axis, axis_discrete, frame;  wl_keyboard <- keymap (descriptor closed), enter, leave, key, modifiers, repeat_info
 *
 * LIFECYCLE.  down -> connect -> get_registry + sync -> (sync done) bind everything, create the surface and toplevel (fullscreen, empty commit) -> (xdg_surface.configure) ack: READY, the
 * display is "connected" with the mode of the configure (else the wl_output's current mode, else the configured one) -> gpu_sc_connection(1, w, h).  A later configure with another size is a
 * mode change (same call).  Any failure, EOF, protocol error or a closed window: everything is torn down, gpu_sc_connection(0) (the guest sees the connector go away, held flushes
 * complete) and the connection is retried after 0.5 s, doubling up to 5 s (kqueue-less timers on the worker's idle wait).  A handshake that takes longer than 5 s counts as a failure.
 *
 * FRAMES. The core exports a pinned gpud image (3D, dumb, or Venus blob) and
 * presents its handle via ps5_zc_scanout. This presenter has no fullscreen
 * wl_shm buffers and cannot upload a copied scanout. A failed import refuses
 * the guest flush; done is reported when the compositor's GPU render stops
 * reading the image; VideoOut's actual flip is reported independently.
 *
 * INPUT.  Keys: wl_keyboard.key (evdev codes already) -> EV_KEY + SYN_REPORT on the virtio keyboard; leaving the surface releases every key still down.  Pointer: motion -> EV_ABS X / Y scaled
 * from the surface size to 0 .. LKL_INPUT_ABS_MAX, button -> EV_KEY (evdev button codes), scroll -> REL_WHEEL / REL_HWHEEL (axis_discrete steps; continuous axes accumulate 10 px per step),
 * all as one batch ending with SYN_REPORT.  The guest's cursor image (UPDATE_CURSOR, 64x64 ARGB) becomes the wl_pointer cursor surface (set_cursor with the serial of the last enter).
 */
#include "dev_gpu.h"
#include "lkl_target.h"
#include "lkl_ft.h"
#include "lkl_mw.h"

extern int lkl_printf(const char *fmt, ...);

#define KB (dev_kabi)

/* LKL_TARGET_GPU_PRESENT_TRACE: at most WL_TRACE_MAX ring lines per boot about the presenter's frame cycle (present idx / done / timeout / release idx) with the uptime in ms, so a compositor that
 * never answers or never releases is visible in the ring without any other tool.  A constant 0 elsewhere: the calls compile away. */
#define WL_TRACE_MAX 160u
static u32 wl_trace_left = WL_TRACE_MAX;
#define WL_TRACE(...) do { if (LKL_TARGET_GPU_PRESENT_TRACE && wl_trace_left != 0) { wl_trace_left--; lkl_printf(__VA_ARGS__); } } while (0)

#define WL_OBJ_MAX          128
#define WL_RX_CAP           65536u
#define WL_MSG_MAX          4096u
#define WL_TX_CAP           4096u
#define WL_BACKOFF_MIN_MS   500u
#define WL_BACKOFF_MAX_MS   5000u
#define WL_HANDSHAKE_MS     5000u
#define WL_ZC_TIMEOUT_MS   2000u       /* a frame unanswered for this long is given to the compositor again; the guest's flush goes on waiting */
#define WL_SENDBUF          (256 * 1024)
#define WL_FMT_ARGB8888     0u
#define WL_M_WAITOK         0x0002
#define WL_MT_CONTROL       14
#define WL_ABS_MAX          32767

typedef int s32;
typedef lkl_s64 s64;

/* object kinds (the interface behind an id) */
enum { WK_NONE = 0, WK_DISPLAY, WK_REGISTRY, WK_SYNC, WK_COMPOSITOR, WK_SHM, WK_WM_BASE, WK_SEAT, WK_OUTPUT, WK_SURFACE, WK_XDG_SURFACE, WK_TOPLEVEL, WK_POINTER, WK_KEYBOARD,
       WK_CSURFACE, WK_CBUFFER, WK_CPOOL, WK_VPTR_MGR, WK_VPTR, WK_ZC_MGR, WK_ZC_IMG, WK_VIEWPORTER, WK_CVIEW, WK_DEAD }; /* WK_DEAD: id reusable only after delete_id */
enum { WS_DOWN = 0, WS_REGISTRY = 1, WS_CONFIGURE = 2, WS_READY = 3 };

/* request opcodes */
#define WLD_SYNC            0
#define WLD_GET_REGISTRY    1
#define WLR_BIND            0
#define WLC_CREATE_SURFACE  0
#define WLS_ATTACH          1
#define WLS_COMMIT          6
#define WLS_DAMAGE_BUFFER   9
#define WLSHM_CREATE_POOL   0
#define WLVPT_GET_VIEWPORT  1       /* wp_viewporter.get_viewport(id, surface) */
#define WLVW_SET_DEST       2       /* wp_viewport.set_destination(width, height): the surface's size, applied by its commit */
#define WLP_CREATE_BUFFER   0
#define WLP_DESTROY         1
#define XWM_GET_XDG_SURFACE 2
#define XWM_PONG            3
#define XSF_GET_TOPLEVEL    1
#define XSF_ACK_CONFIGURE   4
#define XTL_SET_TITLE       2
#define XTL_SET_APP_ID      3
#define XTL_SET_FULLSCREEN  11
#define WLSEAT_GET_POINTER  0
#define WLSEAT_GET_KEYBOARD 1
#define WLPTR_SET_CURSOR    0
#define WLVPM_CREATE        0       /* zwlr_virtual_pointer_manager_v1.create_virtual_pointer(seat, id) */
#define WLVP_MOTION_ABS     1       /* zwlr_virtual_pointer_v1.motion_absolute(time, x, y, x_extent, y_extent) */
#define WLVP_FRAME          4
#define WLPTR_RELEASE       1
#define WLKBD_RELEASE       0
#define WLZC_CREATE_IMAGE   0       /* ps5_zc_scanout.create_image(new_id, handle_lo, handle_hi, width, height, array<u32> desc) (docs/PS5_ZERO_COPY_PRESENT.md) */
#define WLZI_PRESENT        0       /* ps5_zc_image.present(seq, x, y, w, h) schedules the output directly */
#define WLZI_DESTROY        1
#define WLZI_EV_DONE        0       /* done(seq): rendering has released frame seq (or a later one) */
#define WLZI_EV_FAILED      1       /* failed(reason): the import was refused / the image is lost (terminal) */
enum { GL_COMPOSITOR = 0, GL_SHM, GL_WM_BASE, GL_SEAT, GL_OUTPUT, GL_VPTR, GL_ZC, GL_VIEWPORTER, GL_N };

struct wl_iovec { void *base; unsigned long len; };
struct wl_msghdr {
    void *name;
    unsigned namelen, pad0;
    struct wl_iovec *iov;
    int iovlen, pad1;
    void *control;
    unsigned controllen;
    int flags;
};
struct wl_sockaddr_un { u8 len, family; char path[104]; };
struct wl_timeval { lkl_s64 sec, usec; };

struct wl_pool {
    int fd;                         /* the shared-memory object in the kproc table, -1 = none */
    void *fp;                       /* fget() reference */
    u8 *map;                        /* kernel mapping (shm_map) */
    u64 size;
};

struct wl_pres {
    struct gpu_dev *g;
    struct vt_conn c;               /* the socket (fd, fp, so) and the descriptors received with data */
    u32 state;
    u64 state_since_ms;
    int watch_armed;
    u32 watch_gen;
    u8 *rx;
    u32 rxlen;
    struct wl_tx *present_tx;        /* worker-owned reusable message buffer */
    u8 kind[WL_OBJ_MAX], arg[WL_OBJ_MAX];
    u32 hint;                       /* id allocation cursor */
    u32 id_registry, id_compositor, id_shm, id_wm_base, id_seat, id_output, id_surface, id_xdg, id_toplevel, id_pointer, id_keyboard;
    u32 id_zc_mgr;                  /* ps5_zc_scanout global (zero-copy presentation; 0 = none) */
    struct wl_zc_slot {
        u64 handle;
        u32 id, seq, tries;
        u64 sent_ns;                /* lkl_mw_now() when present(seq) went out (frame watchdog) */
        u64 deadline, retry_at;
        struct vgpu_rect dmg;
#if LKL_PF
        u64 pf_frame;
#endif
    } zc[GPU_ZC_CACHE];             /* handle 0 = free; id 0 = retrying import; seq = unanswered present */
    u32 id_vptr_mgr, id_vptr;       /* zwlr_virtual_pointer_manager_v1 / the virtual pointer made from it (LKL_TARGET_GUEST_POINTER only; 0 = none) */
    u32 img_w, img_h;               /* the size of the guest's mode (the scanout image, wlp_resize); 0 before the first one */
    u32 gcur_x, gcur_y;             /* the pointer position last sent to the compositor (the guest's cursor-plane position + the image's hotspot, in the guest's mode), resent to a new virtual pointer and when the mode changes */
    int gcur_known;
    s32 gpos_x, gpos_y;             /* the cursor plane's last position as the guest sent it (MOVE_CURSOR / UPDATE_CURSOR): the image's TOP-LEFT corner, negative when the hotspot is nearer to the edge than its offset in the image */
    int gpos_known;
    u32 gname[GL_N], gver[GL_N];
    u32 conf_w, conf_h;             /* the toplevel's last configure */
    u32 out_w, out_h, out_mhz;
    u32 seat_caps;
    u32 mode_w, mode_h;             /* the mode reported through gpu_sc_connection */
    int bound_once;
    /* cursor */
    struct wl_pool cpool;
    u32 cpool_id, cbuf_id, csurf_id;
    u32 id_viewporter, cview_id;    /* wp_viewporter (0 = none: the cursor is shown unscaled) / the cursor surface's viewport */
    u32 cur[GPU_SC_CURSOR_DIM * GPU_SC_CURSOR_DIM];
    u32 cur_hot_x, cur_hot_y;
    int cur_visible, cur_known;
    int cur_dirty;                  /* the image changed since it was last given to the compositor */
    u32 ptr_serial;
    int ptr_inside;
    /* input state */
    u8 keys_down[32];
    s32 ax_disc[2];
    s32 ax_val[2];                  /* wl_fixed accumulated in this pointer frame */
    s32 ax_rest[2];
    int ax_has_disc[2];
    u32 ptr_x, ptr_y;               /* the last pointer position (wl_fixed) */
    /* reconnect */
    u64 retry_at;
    u32 backoff;
};

/* ---- small helpers -------------------------------------------------------------------------------------------------------------------------------------------- */

static long
td_rv0(void *td)
{
    return *(volatile long *)((char *)td + KB->thread_td_retval);
}

static void wl_down(struct gpu_dev *g, struct wl_pres *w);

static int
streq(const char *a, const char *b, u32 n)
{
    u32 i;

    for (i = 0; i < n; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

static void
set_state(struct wl_pres *w, u32 st)
{
    w->state = st;
    w->state_since_ms = gpu_now_ms();
}

static u32
wl_new(struct wl_pres *w, u8 kind, u8 arg)
{
    u32 n;

    for (n = 0; n < WL_OBJ_MAX; n++) {
        u32 id = (w->hint + n) % WL_OBJ_MAX;

        if (id >= 2 && w->kind[id] == WK_NONE) {
            w->kind[id] = kind;
            w->arg[id] = arg;
            w->hint = id + 1;
            return id;
        }
    }
    return 0;
}

/* ---- message builder / reader ---------------------------------------------------------------------------------------------------------------------------------- */

struct wl_tx { u8 b[WL_TX_CAP]; u32 len, start, op; int err; };

static void
tx_put(struct wl_tx *t, u32 v)
{
    if (t->err || t->len + 4 > WL_TX_CAP) {
        t->err = 1;
        return;
    }
    dev_memcpy(t->b + t->len, &v, 4);
    t->len += 4;
}

static void
tx_begin(struct wl_tx *t, u32 obj, u32 op)
{
    t->start = t->len;
    t->op = op;
    tx_put(t, obj);
    tx_put(t, 0);
}

static void
tx_str(struct wl_tx *t, const char *s)
{
    u32 n = 0, pad;

    while (s[n] != '\0')
        n++;
    tx_put(t, n + 1);
    if (t->err || t->len + ((n + 1 + 3) & ~3u) > WL_TX_CAP) {
        t->err = 1;
        return;
    }
    dev_memcpy(t->b + t->len, s, n);
    pad = ((n + 1 + 3) & ~3u) - n;
    dev_memset(t->b + t->len + n, 0, pad);
    t->len += n + pad;
}

static void
tx_end(struct wl_tx *t)
{
    u32 size = t->len - t->start, h = (size << 16) | t->op;

    if (!t->err)
        dev_memcpy(t->b + t->start + 4, &h, 4);
}

struct wl_rd { const u8 *p; u32 left; int err; };

static u32
rd32(struct wl_rd *r)
{
    u32 v = 0;

    if (r->left < 4) {
        r->err = 1;
        return 0;
    }
    dev_memcpy(&v, r->p, 4);
    r->p += 4;
    r->left -= 4;
    return v;
}

/* A string argument: returns its bytes (NUL terminated inside the message) and length without the NUL. */
static const char *
rd_str(struct wl_rd *r, u32 *len)
{
    u32 n = rd32(r), padded;
    const char *s = (const char *)r->p;

    if (r->err || n == 0 || n > r->left || ((n + 3) & ~3u) > r->left || s[n - 1] != '\0') {
        r->err = 1;
        return "";
    }
    padded = (n + 3) & ~3u;
    r->p += padded;
    r->left -= padded;
    *len = n - 1;
    return s;
}

static void
rd_skip_array(struct wl_rd *r)
{
    u32 n = rd32(r), padded = (n + 3) & ~3u;

    if (r->err || padded > r->left || padded < n) {
        r->err = 1;
        return;
    }
    r->p += padded;
    r->left -= padded;
}

/* ---- the socket ----------------------------------------------------------------------------------------------------------------------------------------------- */

/* A control mbuf carrying one SCM_RIGHTS descriptor of OUR table (the same layout as bridge.c rights_control). */
static void *
rights_control(int fd)
{
    u32 len = 16 + 4, space = (len + 7u) & ~7u;
    u32 level = GB_SOL_SOCKET, type = GB_SCM_RIGHTS;
    void *m;
    u8 *d;

    if (DK(m_get2) == NULL)
        return NULL;
    m = DK(m_get2)((int)space, WL_M_WAITOK, WL_MT_CONTROL, 0);
    if (m == NULL)
        return NULL;
    d = *(u8 **)((u8 *)m + KB->mbuf_m_data);
    dev_memset(d, 0, space);
    dev_memcpy(d, &len, 4);
    dev_memcpy(d + 4, &level, 4);
    dev_memcpy(d + 8, &type, 4);
    dev_memcpy(d + 16, &fd, 4);
    *(int *)((u8 *)m + KB->mbuf_m_len) = (int)space;
    return m;
}

/* Send `len` bytes (the first send carries `fd` when >= 0): within io_timeout_ms, a slice at a time. */
static int
wl_send_io(struct gpu_dev *g, struct wl_pres *w, const void *buf, u32 len, int fd)
{
    void *td = dev_curthread();
    const u8 *p = buf;
    u64 deadline = gpu_now_ms() + g->cfg.io_timeout_ms;

    while (len != 0) {
        struct wl_iovec iov;
        struct wl_msghdr mh;
        void *control = NULL;
        int e;

        iov.base = (void *)p;
        iov.len = len;
        dev_memset(&mh, 0, sizeof(mh));
        mh.iov = &iov;
        mh.iovlen = 1;
        if (fd >= 0) {
            control = rights_control(fd);
            if (control == NULL)
                return GB_ENOMEM;
        }
        e = DK(kern_sendit)(td, w->c.fd, &mh, GB_MSG_NOSIGNAL, control, (int)KB->k_UIO_SYSSPACE);     /* consumes `control` whatever happens */
        if (e == 0) {
            long n = td_rv0(td);

            if (n <= 0 || (u32)n > len)
                return GB_EPIPE;
            p += n;
            len -= (u32)n;
            fd = -1;
            continue;
        }
        if (e == GB_EAGAIN || e == GB_EINTR || e == DEV_B_ERESTART) {
            if (gpu_should_abort(g))
                return GB_ECANCELED;
            if (gpu_now_ms() >= deadline) {
                GST_ADD(g, io_timeouts, 1);
                return GB_ETIMEDOUT;
            }
            continue;
        }
        return e;
    }
    return 0;
}

/* Function timers: one send to the Wayland compositor's socket (a full socket buffer waits here: the compositor is behind). */
static int
wl_send_raw(struct gpu_dev *g, struct wl_pres *w, const void *buf, u32 len, int fd)
{
    lkl_u64 ft0 = lkl_ft_tsc();
    int e = wl_send_io(g, w, buf, len, fd);

    LKL_FT_END("gpu.wl_send", ft0);
    return e;
}

static int
wl_flush(struct gpu_dev *g, struct wl_pres *w, struct wl_tx *t)
{
    int e = 0;

    if (t->err) {
        t->len = 0;
        t->err = 0;
        return GB_EPROTO;
    }
    if (t->len != 0)
        e = wl_send_raw(g, w, t->b, t->len, -1);
    t->len = 0;
    return e;
}

/* ---- shared-memory pools ---------------------------------------------------------------------------------------------------------------------------------------- */

static void
pool_free(struct gpu_dev *g, struct wl_pool *p)
{
    void *td = dev_curthread();

    if (p->map != NULL)
        (void)DK(shm_unmap)(p->fp, p->map, (lki_ulong)p->size);
    if (p->fp != NULL)
        (void)DK(fdrop)(p->fp, td);
    if (p->fd >= 0) {
        (void)DK(kern_close)(td, p->fd);
        GST_SUB(g, native_fds, 1);
    }
    dev_memset(p, 0, sizeof(*p));
    p->fd = -1;
}

static int
pool_make(struct gpu_dev *g, struct wl_pool *p, u64 size)
{
    void *td = dev_curthread();
    int e, fd = -1;
    void *mem = NULL;

    size = (size + GPU_PAGE - 1) & ~(GPU_PAGE - 1);
    pool_free(g, p);
    if (DK(shm_create) == NULL || DK(kern_ftruncate) == NULL || DK(shm_map) == NULL || DK(shm_unmap) == NULL)
        return GB_ENOSYS;
    e = DK(shm_create)(td, &fd);
    if (e != 0)
        return e;
    p->fd = fd;
    GST_ADD(g, native_fds, 1);
    e = DK(kern_ftruncate)(td, fd, (lkl_s64)size);
    if (e == 0)
        e = DK(fget)(td, fd, NULL, &p->fp);
    if (e != 0) {
        p->fp = NULL;
        pool_free(g, p);
        return e;
    }
    e = DK(shm_map)(p->fp, (lki_ulong)size, 0, &mem);
    if (e != 0) {
        pool_free(g, p);
        return e;
    }
    p->map = mem;
    p->size = size;
    return 0;
}

/* ---- requests ----------------------------------------------------------------------------------------------------------------------------------------------------- */

static int
wl_bind(struct wl_pres *w, struct wl_tx *t, u32 name, const char *iface, u32 version, u8 kind, u32 *id_out)
{
    u32 id = wl_new(w, kind, 0);

    if (id == 0)
        return GB_ENOMEM;
    tx_begin(t, w->id_registry, WLR_BIND);
    tx_put(t, name);
    tx_str(t, iface);
    tx_put(t, version);
    tx_put(t, id);
    tx_end(t);
    *id_out = id;
    return 0;
}

static u32
min_u32(u32 a, u32 b)
{
    return a < b ? a : b;
}

/* How the compositor shows the guest's mode (iw x ih), which may be smaller than the display (cfg_w x cfg_h): scaled to fw x fh, the aspect kept, centered (ps5_zc_fit).  The cursor's position, image and
 * hotspot scale the same way. */
struct wl_fit { u32 iw, ih, fw, fh; };

static struct wl_fit
wl_fit(const struct wl_pres *w, const struct gpu_scanout *sc)
{
    const u32 ew = sc->cfg_w, eh = sc->cfg_h;
    struct wl_fit f = { w->img_w ? w->img_w : ew, w->img_h ? w->img_h : eh, ew, eh };

    if ((u64)ew * f.ih <= (u64)eh * f.iw)
        f.fh = (u32)((u64)f.ih * ew / f.iw);
    else
        f.fw = (u32)((u64)f.iw * eh / f.ih);
    return f;
}

/* The guest cursor's position to the compositor (LKL_TARGET_GUEST_POINTER): an absolute virtual-pointer motion in the display's pixels, closed by a frame.  The pointer goes where the guest's pixel is shown. */
static void
wl_vptr_motion(struct wl_tx *t, struct wl_pres *w, const struct gpu_scanout *sc)
{
    const u32 ew = sc->cfg_w, eh = sc->cfg_h;
    u32 x = w->gcur_x, y = w->gcur_y;
    struct wl_fit f;

    if (ew == 0 || eh == 0)
        return;
    f = wl_fit(w, sc);
    if (x >= f.iw)
        x = f.iw - 1;
    if (y >= f.ih)
        y = f.ih - 1;
    x = (ew - f.fw) / 2 + (u32)((u64)x * f.fw / f.iw);
    y = (eh - f.fh) / 2 + (u32)((u64)y * f.fh / f.ih);
    tx_begin(t, w->id_vptr, WLVP_MOTION_ABS);
    tx_put(t, (u32)gpu_now_ms());
    tx_put(t, x);
    tx_put(t, y);
    tx_put(t, ew);
    tx_put(t, eh);
    tx_end(t);
    tx_begin(t, w->id_vptr, WLVP_FRAME);
    tx_end(t);
}

/* After the registry sync: bind the globals, make the surface, toplevel (fullscreen) and its first empty commit. */
static int
wl_setup(struct gpu_dev *g, struct wl_pres *w)
{
    struct wl_tx *t = dev_alloc(sizeof(*t));
    int e;

    if (t == NULL)
        return GB_ENOMEM;
    if (w->gname[GL_COMPOSITOR] == 0 || w->gname[GL_SHM] == 0 || w->gname[GL_WM_BASE] == 0) {
        dev_free(t);
        return GB_EPROTO;                           /* an outer compositor without wl_compositor / wl_shm / xdg_wm_base cannot show a window */
    }
    e = wl_bind(w, t, w->gname[GL_COMPOSITOR], "wl_compositor", min_u32(w->gver[GL_COMPOSITOR], 4), WK_COMPOSITOR, &w->id_compositor);
    if (e == 0)
        e = wl_bind(w, t, w->gname[GL_SHM], "wl_shm", 1, WK_SHM, &w->id_shm);
    if (e == 0)
        e = wl_bind(w, t, w->gname[GL_WM_BASE], "xdg_wm_base", min_u32(w->gver[GL_WM_BASE], 3), WK_WM_BASE, &w->id_wm_base);
    if (e == 0 && w->gname[GL_SEAT] != 0)
        e = wl_bind(w, t, w->gname[GL_SEAT], "wl_seat", min_u32(w->gver[GL_SEAT], 5), WK_SEAT, &w->id_seat);
    if (e == 0 && w->gname[GL_OUTPUT] != 0)
        e = wl_bind(w, t, w->gname[GL_OUTPUT], "wl_output", min_u32(w->gver[GL_OUTPUT], 4), WK_OUTPUT, &w->id_output);
    if (e == 0 && w->gname[GL_ZC] != 0 && __atomic_load_n(&gpu_zc_present, __ATOMIC_RELAXED)) {
        if (w->gver[GL_ZC] < 2) e = GB_EPROTO;     /* the vblank clock is mandatory for this presenter */
        else e = wl_bind(w, t, w->gname[GL_ZC], "ps5_zc_scanout", 2, WK_ZC_MGR, &w->id_zc_mgr);
    }
    if (e == 0 && LKL_TARGET_GUEST_POINTER && w->gname[GL_VPTR] != 0) {
        /* optional: without the manager the guest cursor's position simply stays unforwarded (the image still goes through wl_pointer.set_cursor) */
        e = wl_bind(w, t, w->gname[GL_VPTR], "zwlr_virtual_pointer_manager_v1", 1, WK_VPTR_MGR, &w->id_vptr_mgr);
        if (e == 0) {
            w->id_vptr = wl_new(w, WK_VPTR, 0);
            if (w->id_vptr == 0) {
                e = GB_ENOMEM;
            } else {
                tx_begin(t, w->id_vptr_mgr, WLVPM_CREATE);
                tx_put(t, w->id_seat);              /* nullable: 0 when the compositor has no seat global */
                tx_put(t, w->id_vptr);
                tx_end(t);
                if (w->gcur_known)
                    wl_vptr_motion(t, w, &g->sc);   /* a reconnect: the compositor's pointer starts where the guest's cursor is */
            }
        }
    }
    if (e == 0 && w->gname[GL_VIEWPORTER] != 0)
        e = wl_bind(w, t, w->gname[GL_VIEWPORTER], "wp_viewporter", 1, WK_VIEWPORTER, &w->id_viewporter);
    if (e != 0) {
        dev_free(t);
        return e;
    }
    w->id_surface = wl_new(w, WK_SURFACE, 0);
    w->id_xdg = wl_new(w, WK_XDG_SURFACE, 0);
    w->id_toplevel = wl_new(w, WK_TOPLEVEL, 0);
    if (w->id_surface == 0 || w->id_xdg == 0 || w->id_toplevel == 0) {
        dev_free(t);
        return GB_ENOMEM;
    }
    tx_begin(t, w->id_compositor, WLC_CREATE_SURFACE);
    tx_put(t, w->id_surface);
    tx_end(t);
    tx_begin(t, w->id_wm_base, XWM_GET_XDG_SURFACE);
    tx_put(t, w->id_xdg);
    tx_put(t, w->id_surface);
    tx_end(t);
    tx_begin(t, w->id_xdg, XSF_GET_TOPLEVEL);
    tx_put(t, w->id_toplevel);
    tx_end(t);
    tx_begin(t, w->id_toplevel, XTL_SET_TITLE);
    tx_str(t, "InnerOS Display");
    tx_end(t);
    tx_begin(t, w->id_toplevel, XTL_SET_APP_ID);
    tx_str(t, "org.lkl.display");
    tx_end(t);
    tx_begin(t, w->id_toplevel, XTL_SET_FULLSCREEN);
    tx_put(t, 0);                                   /* the compositor picks the output */
    tx_end(t);
    tx_begin(t, w->id_surface, WLS_COMMIT);         /* the initial commit that asks for the first configure */
    tx_end(t);
    e = wl_flush(g, w, t);
    dev_free(t);
    if (e == 0)
        set_state(w, WS_CONFIGURE);
    return e;
}


/* ---- connection lifecycle ------------------------------------------------------------------------------------------------------------------------------------------ */

static void
wl_arm(struct gpu_dev *g, struct wl_pres *w)
{
    if (w->c.fd < 0 || w->watch_armed)
        return;
    w->watch_gen = ++g->cookie_seq;
    if (w->watch_gen == 0)
        w->watch_gen = ++g->cookie_seq;
    if (gpu_kq_watch(g, w->c.fd, GPU_CK_MAKE(GPU_CK_WL, 0, 0, w->watch_gen)) == 0)
        w->watch_armed = 1;
}

static void
wl_forget_objects(struct wl_pres *w)
{
    dev_memset(w->kind, 0, sizeof(w->kind));
    dev_memset(w->arg, 0, sizeof(w->arg));
    w->kind[1] = WK_DISPLAY;
    w->hint = 2;
    w->id_registry = w->id_compositor = w->id_shm = w->id_wm_base = w->id_seat = w->id_output = 0;
    w->id_surface = w->id_xdg = w->id_toplevel = w->id_pointer = w->id_keyboard = 0;
    w->id_vptr_mgr = w->id_vptr = 0;
    w->id_zc_mgr = 0;
    dev_memset(w->zc, 0, sizeof(w->zc));
    w->cpool_id = w->cbuf_id = w->csurf_id = 0;
    w->id_viewporter = w->cview_id = 0;
    dev_memset(w->gname, 0, sizeof(w->gname));
    dev_memset(w->gver, 0, sizeof(w->gver));
    w->conf_w = w->conf_h = w->out_w = w->out_h = w->out_mhz = 0;
    w->seat_caps = 0;
    w->ptr_inside = 0;
    w->cur_dirty = w->cur_known;                    /* the guest's cursor image survives a reconnect; the compositor's copy does not */
    dev_memset(w->ax_disc, 0, sizeof(w->ax_disc));
    dev_memset(w->ax_val, 0, sizeof(w->ax_val));
    dev_memset(w->ax_rest, 0, sizeof(w->ax_rest));
    dev_memset(w->ax_has_disc, 0, sizeof(w->ax_has_disc));
}

/* Release every key the guest still thinks is down (the surface lost the keyboard, or the connection went). */
static void
release_keys(struct gpu_dev *g, struct wl_pres *w)
{
    struct lkl_input_event ev[33];
    u32 n = 0, k;

    (void)g;
    for (k = 0; k < 248 && n < 32; k++)
        if (w->keys_down[k >> 3] & (1u << (k & 7))) {
            ev[n].type = 1;
            ev[n].code = (lkl_u16)k;
            ev[n].value = 0;
            n++;
        }
    if (n != 0) {
        ev[n].type = 0;
        ev[n].code = 0;
        ev[n].value = 0;
        (void)lkl_dev_input_post(LKL_INPUT_KEYBOARD, ev, n + 1);
    }
    dev_memset(w->keys_down, 0, sizeof(w->keys_down));
}

/* Config ABI v1: the transport may read a 64-bit field in pieces. Publish an
 * odd/even sequence around it so the guest work item rejects torn samples. */
static void
wl_vblank_publish(struct gpu_dev *g, u64 stamp)
{
    u32 *seq = (u32 *)&g->config[20];

    __atomic_add_fetch(seq, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n((u64 *)&g->config[24], stamp, __ATOMIC_RELEASE);
    __atomic_add_fetch(seq, 1, __ATOMIC_RELEASE);
}

static void
wl_down(struct gpu_dev *g, struct wl_pres *w)
{
    int was_ready = w->state == WS_READY;

    if (w->watch_armed && w->c.fd >= 0)
        gpu_kq_unwatch(g, w->c.fd);
    w->watch_armed = 0;
    vt_close(g, &w->c);
    w->c.fd = -1;
    w->rxlen = 0;
    release_keys(g, w);
    pool_free(g, &w->cpool);
    wl_forget_objects(w);
    if (__atomic_load_n((u64 *)&g->config[24], __ATOMIC_RELAXED)) {
        wl_vblank_publish(g, 0);
        gpu_cfg_event(g, 0);
    }
    set_state(w, WS_DOWN);
    if (w->backoff == 0)
        w->backoff = WL_BACKOFF_MIN_MS;
    w->retry_at = gpu_now_ms() + w->backoff;        /* 0.5 s, 1 s, 2 s, 4 s, 5 s ...; a connection that reaches READY starts over */
    w->backoff = w->backoff * 2 > WL_BACKOFF_MAX_MS ? WL_BACKOFF_MAX_MS : w->backoff * 2;
    if (was_ready || g->sc.connected)
        gpu_sc_connection(g, 0, 0, 0);
}

static int
wl_connect(struct gpu_dev *g, struct wl_pres *w)
{
    struct wl_tx *t;
    int e;

    e = vt_connect_at(g, &w->c, g->wl_dir_fd, g->cfg.wl_name);
    if (e != 0) {
        w->c.fd = -1;
        return e;
    }
    wl_forget_objects(w);
    w->rxlen = 0;
    w->id_registry = wl_new(w, WK_REGISTRY, 0);
    t = dev_alloc(sizeof(*t));
    if (t == NULL) {
        return GB_ENOMEM;
    }
    {
        u32 cb = wl_new(w, WK_SYNC, 0);

        if (w->id_registry == 0 || cb == 0) {
            dev_free(t);
            return GB_ENOMEM;
        }
        tx_begin(t, 1, WLD_GET_REGISTRY);
        tx_put(t, w->id_registry);
        tx_end(t);
        tx_begin(t, 1, WLD_SYNC);
        tx_put(t, cb);
        tx_end(t);
    }
    e = wl_flush(g, w, t);
    dev_free(t);
    if (e != 0)
        return e;
    set_state(w, WS_REGISTRY);
    wl_arm(g, w);
    return 0;
}

/* ---- events ------------------------------------------------------------------------------------------------------------------------------------------------------------ */

static void
ev_pointer_frame(struct gpu_dev *g, struct wl_pres *w)
{
    struct lkl_input_event ev[3];
    u32 a, n = 0;

    (void)g;
    for (a = 0; a < 2; a++) {
        s32 steps = 0;

        if (w->ax_has_disc[a]) {
            steps = w->ax_disc[a];
        } else if (w->ax_val[a] != 0) {                 /* continuous: 10 px (2560 in wl_fixed) per step, the remainder carries over */
            s32 tot = w->ax_rest[a] + w->ax_val[a];

            steps = tot / 2560;
            w->ax_rest[a] = tot - steps * 2560;
        }
        if (steps != 0 && n < 2) {
            ev[n].type = 2;                             /* EV_REL */
            ev[n].code = a == 0 ? 8 : 6;                /* REL_WHEEL / REL_HWHEEL */
            ev[n].value = a == 0 ? -steps : steps;      /* Wayland: positive vertical = down; Linux: positive wheel = up */
            n++;
        }
    }
    dev_memset(w->ax_disc, 0, sizeof(w->ax_disc));
    dev_memset(w->ax_val, 0, sizeof(w->ax_val));
    dev_memset(w->ax_has_disc, 0, sizeof(w->ax_has_disc));
    if (n != 0) {
        ev[n].type = 0;
        ev[n].code = 0;
        ev[n].value = 0;
        (void)lkl_dev_input_post(LKL_INPUT_TABLET, ev, n + 1);
    }
}

/* A pointer position (wl_fixed, 24.8) on an axis of `extent` pixels as the guest tablet's absolute value 0..WL_ABS_MAX.  ROUNDED UP: the guest turns it back into a pixel by floor(abs * extent / 32768) (libinput;
 * X-style floor(abs * (extent - 1) / 32767) and rounding agree too), and ceil(p * 32767 / (extent - 1)) is the smallest value that reads back as pixel p under all three; the old floor was one pixel low for 55 of
 * 1920 x values and 19 of 1080 y values.  Exhaustively checked in the host tests (test_wl_abs_exact). */
u32
gpu_wl_scale_abs(u32 fixed, u32 extent)
{
    s64 num, den, v;

    if (extent < 2 || (s32)fixed < 0)
        return 0;
    num = (s64)(s32)fixed * WL_ABS_MAX;
    den = (s64)(extent - 1) * 256;
    v = (num + den - 1) / den;
    return v > WL_ABS_MAX ? WL_ABS_MAX : (u32)v;
}

static void
post_pointer_pos(struct gpu_dev *g, struct wl_pres *w)
{
    struct lkl_input_event ev[3];
    u32 ew = w->conf_w != 0 ? w->conf_w : w->mode_w, eh = w->conf_h != 0 ? w->conf_h : w->mode_h;

    (void)g;
    ev[0].type = 3;                                     /* EV_ABS */
    ev[0].code = 0;
    ev[0].value = (s32)gpu_wl_scale_abs(w->ptr_x, ew);
    ev[1].type = 3;
    ev[1].code = 1;
    ev[1].value = (s32)gpu_wl_scale_abs(w->ptr_y, eh);
    ev[2].type = 0;
    ev[2].code = 0;
    ev[2].value = 0;
    (void)lkl_dev_input_post(LKL_INPUT_TABLET, ev, 3);
}

/* Cursor counters (core-internal, read by the PS5 profiler's `ps5: gpu cursor` line): the guest's UPDATE_CURSORs seen by this presenter, wl_pointer.set_cursor requests sent (image / hide) and why one was
 * not sent: no ready seat pointer, the pointer is not inside our surface, no wl_pointer.enter serial yet, or no cursor image ever arrived. */
static lkl_u64 wl_cur_cnt[9];
enum { WLC_SEEN, WLC_SENT_IMAGE, WLC_SENT_HIDE, WLC_SKIP_NOT_READY, WLC_SKIP_OUTSIDE, WLC_SKIP_NO_SERIAL, WLC_SKIP_UNKNOWN, WLC_MOVE_SENT, WLC_MOVE_SKIP };

void
lkl_dev_gpu_wl_cursor_counts(lkl_u64 out[9])
{
    unsigned i;

    for (i = 0; i < 9; i++)
        out[i] = __atomic_load_n(&wl_cur_cnt[i], __ATOMIC_RELAXED);
}

/* Give the compositor the guest's cursor image (or hide it): needs the serial of the last wl_pointer.enter. */
static void
wl_apply_cursor(struct gpu_dev *g, struct wl_pres *w)
{
    struct wl_tx *t;
    u32 hot_x = w->cur_hot_x, hot_y = w->cur_hot_y;
    int e = 0;

    if (w->state != WS_READY || w->id_pointer == 0) {
        __atomic_add_fetch(&wl_cur_cnt[WLC_SKIP_NOT_READY], 1, __ATOMIC_RELAXED);
        return;
    }
    if (!w->ptr_inside) {
        __atomic_add_fetch(&wl_cur_cnt[WLC_SKIP_OUTSIDE], 1, __ATOMIC_RELAXED);
        return;
    }
    if (w->ptr_serial == 0) {
        __atomic_add_fetch(&wl_cur_cnt[WLC_SKIP_NO_SERIAL], 1, __ATOMIC_RELAXED);
        return;
    }
    if (!w->cur_known) {
        __atomic_add_fetch(&wl_cur_cnt[WLC_SKIP_UNKNOWN], 1, __ATOMIC_RELAXED);
        return;
    }
    t = dev_alloc(sizeof(*t));
    if (t == NULL)
        return;
    if (!w->cur_visible) {
        tx_begin(t, w->id_pointer, WLPTR_SET_CURSOR);
        tx_put(t, w->ptr_serial);
        tx_put(t, 0);
        tx_put(t, 0);
        tx_put(t, 0);
        tx_end(t);
    } else {
        if (w->cpool.map == NULL) {
            e = pool_make(g, &w->cpool, GPU_SC_CURSOR_DIM * GPU_SC_CURSOR_DIM * 4);
            if (e == 0) {
                w->cpool_id = wl_new(w, WK_CPOOL, 0);
                w->cbuf_id = wl_new(w, WK_CBUFFER, 0);
                w->csurf_id = wl_new(w, WK_CSURFACE, 0);
                if (w->id_viewporter != 0)
                    w->cview_id = wl_new(w, WK_CVIEW, 0);
                if (w->cpool_id == 0 || w->cbuf_id == 0 || w->csurf_id == 0 || (w->id_viewporter != 0 && w->cview_id == 0))
                    e = GB_ENOMEM;
            }
            if (e == 0) {
                tx_begin(t, w->id_shm, WLSHM_CREATE_POOL);
                tx_put(t, w->cpool_id);
                tx_put(t, (u32)w->cpool.size);
                tx_end(t);
                e = wl_send_raw(g, w, t->b, t->len, w->cpool.fd);
                t->len = 0;
            }
            if (e == 0) {
                tx_begin(t, w->cpool_id, WLP_CREATE_BUFFER);
                tx_put(t, w->cbuf_id);
                tx_put(t, 0);
                tx_put(t, GPU_SC_CURSOR_DIM);
                tx_put(t, GPU_SC_CURSOR_DIM);
                tx_put(t, GPU_SC_CURSOR_DIM * 4);
                tx_put(t, WL_FMT_ARGB8888);
                tx_end(t);
                tx_begin(t, w->id_compositor, WLC_CREATE_SURFACE);
                tx_put(t, w->csurf_id);
                tx_end(t);
                if (w->cview_id != 0) {
                    tx_begin(t, w->id_viewporter, WLVPT_GET_VIEWPORT);
                    tx_put(t, w->cview_id);
                    tx_put(t, w->csurf_id);
                    tx_end(t);
                }
            }
            if (e != 0) {
                pool_free(g, &w->cpool);
                dev_free(t);
                return;
            }
        }
        {
            dev_memcpy(w->cpool.map, w->cur, sizeof(w->cur));
            tx_begin(t, w->csurf_id, WLS_ATTACH);
            tx_put(t, w->cbuf_id);
            tx_put(t, 0);
            tx_put(t, 0);
            tx_end(t);
            tx_begin(t, w->csurf_id, WLS_DAMAGE_BUFFER);
            tx_put(t, 0);
            tx_put(t, 0);
            tx_put(t, GPU_SC_CURSOR_DIM);
            tx_put(t, GPU_SC_CURSOR_DIM);
            tx_end(t);
            if (w->cview_id != 0) {                 /* as large as the guest's picture: its pixels are scaled to the display */
                const struct wl_fit f = wl_fit(w, &g->sc);
                const u32 dw = (GPU_SC_CURSOR_DIM * f.fw + f.iw / 2) / f.iw, dh = (GPU_SC_CURSOR_DIM * f.fh + f.ih / 2) / f.ih;

                tx_begin(t, w->cview_id, WLVW_SET_DEST);
                tx_put(t, dw != 0 ? dw : 1);        /* 0 is a protocol error */
                tx_put(t, dh != 0 ? dh : 1);
                tx_end(t);
                hot_x = (u32)((u64)hot_x * f.fw / f.iw);
                hot_y = (u32)((u64)hot_y * f.fh / f.ih);
            }
            tx_begin(t, w->csurf_id, WLS_COMMIT);
            tx_end(t);
        }
        tx_begin(t, w->id_pointer, WLPTR_SET_CURSOR);
        tx_put(t, w->ptr_serial);
        tx_put(t, w->csurf_id);
        tx_put(t, hot_x);
        tx_put(t, hot_y);
        tx_end(t);
    }
    e = wl_flush(g, w, t);
    dev_free(t);
    if (e == 0)
        __atomic_add_fetch(&wl_cur_cnt[w->cur_visible ? WLC_SENT_IMAGE : WLC_SENT_HIDE], 1, __ATOMIC_RELAXED);
    w->cur_dirty = 0;
    if (e != 0)
        wl_down(g, w);
}

static void
set_mode(struct gpu_dev *g, struct wl_pres *w)
{
    u32 mw = w->conf_w, mh = w->conf_h;

    if (mw == 0 || mh == 0) {
        mw = w->out_w;
        mh = w->out_h;
    }
    if (mw == 0 || mh == 0) {
        mw = g->sc.cfg_w;
        mh = g->sc.cfg_h;
    }
    w->mode_w = mw;
    w->mode_h = mh;
    gpu_sc_refresh(g, w->out_mhz);
    gpu_sc_connection(g, 1, mw, mh);
}

/* One decoded event.  Returns 0, or a nonzero protocol error that ends the connection. */
static int
wl_event(struct gpu_dev *g, struct wl_pres *w, u32 obj, u32 op, struct wl_rd *r)
{
    u8 kind = obj < WL_OBJ_MAX ? w->kind[obj] : WK_NONE;

    switch (kind) {
    case WK_DISPLAY:
        if (op == 0)
            return GB_EPROTO;                       /* wl_display.error: object, code, message: the compositor ends this client */
        if (op == 1) {                              /* delete_id */
            u32 id = rd32(r);

            if (r->err || id < 2 || id >= WL_OBJ_MAX)
                return GB_EPROTO;
            w->kind[id] = WK_NONE;
            return 0;
        }
        return GB_EPROTO;
    case WK_REGISTRY:
        if (op == 0) {                              /* global(name, interface, version) */
            u32 name = rd32(r), len = 0, ver;
            const char *iface = rd_str(r, &len);
            int slot = -1;

            ver = rd32(r);
            if (r->err)
                return GB_EPROTO;
            if (len == 13 && streq(iface, "wl_compositor", 13)) slot = GL_COMPOSITOR;
            else if (len == 6 && streq(iface, "wl_shm", 6)) slot = GL_SHM;
            else if (len == 11 && streq(iface, "xdg_wm_base", 11)) slot = GL_WM_BASE;
            else if (len == 7 && streq(iface, "wl_seat", 7)) slot = GL_SEAT;
            else if (len == 9 && streq(iface, "wl_output", 9)) slot = GL_OUTPUT;
            else if (len == 14 && streq(iface, "ps5_zc_scanout", 14)) slot = GL_ZC;
            else if (len == 13 && streq(iface, "wp_viewporter", 13)) slot = GL_VIEWPORTER;
            else if (LKL_TARGET_GUEST_POINTER && len == 31 && streq(iface, "zwlr_virtual_pointer_manager_v1", 31)) slot = GL_VPTR;
            if (slot >= 0 && w->gname[slot] == 0 && name != 0) {
                w->gname[slot] = name;
                w->gver[slot] = ver;
            }
            return 0;
        }
        return op == 1 ? 0 : GB_EPROTO;             /* global_remove: ignored */
    case WK_SYNC:
        if (op != 0)
            return GB_EPROTO;
        w->kind[obj] = WK_DEAD;                     /* done: the id is free once the server's delete_id arrives */
        if (w->state == WS_REGISTRY)
            return wl_setup(g, w);
        return 0;
    case WK_WM_BASE:
        if (op == 0) {                              /* ping(serial) */
            struct wl_tx *t;
            u32 serial = rd32(r);
            int e;

            if (r->err)
                return GB_EPROTO;
            t = dev_alloc(sizeof(*t));
            if (t == NULL)
                return GB_ENOMEM;
            tx_begin(t, w->id_wm_base, XWM_PONG);
            tx_put(t, serial);
            tx_end(t);
            e = wl_flush(g, w, t);
            dev_free(t);
            return e;
        }
        return GB_EPROTO;
    case WK_XDG_SURFACE:
        if (op == 0) {                              /* configure(serial) */
            struct wl_tx *t;
            u32 serial = rd32(r);
            int e, first = w->state == WS_CONFIGURE;

            if (r->err)
                return GB_EPROTO;
            t = dev_alloc(sizeof(*t));
            if (t == NULL)
                return GB_ENOMEM;
            tx_begin(t, w->id_xdg, XSF_ACK_CONFIGURE);
            tx_put(t, serial);
            tx_end(t);
            e = wl_flush(g, w, t);
            dev_free(t);
            if (e != 0)
                return e;
            if (first) {
                w->backoff = 0;                     /* a working connection resets the reconnect delay */
                set_state(w, WS_READY);
                set_mode(g, w);
                gpu_sc_zc_presenter_reset(g); /* reimport images retained across reconnect */
                return 0;
            }
            if (w->conf_w != 0 && w->conf_h != 0 && (w->conf_w != w->mode_w || w->conf_h != w->mode_h))
                set_mode(g, w);                     /* the compositor resized the window: a new mode */
            return 0;
        }
        return GB_EPROTO;
    case WK_TOPLEVEL:
        if (op == 0) {                              /* configure(width, height, states[]) */
            w->conf_w = rd32(r);
            w->conf_h = rd32(r);
            rd_skip_array(r);
            return r->err ? GB_EPROTO : 0;
        }
        if (op == 1)
            return GB_ECONNRESET;                   /* close: the window was closed, the display is gone */
        return 0;                                   /* configure_bounds, wm_capabilities */
    case WK_OUTPUT:
        if (op == 5) {                              /* description(string), wl_output 4: our compositor names the real display "monitor:PPP:XXXX:name" */
            u32 len = 0, i = 0;
            const char *s = rd_str(r, &len);

            if (r->err)
                return GB_EPROTO;
            if (len > 8 && streq(s, "monitor:", 8))
                for (; i + 8 < len && i + 1 < sizeof(g->sc.monitor); i++)
                    g->sc.monitor[i] = s[8 + i];
            g->sc.monitor[i] = 0;
            return 0;
        }
        if (op == 1) {                              /* mode(flags, width, height, refresh) */
            u32 fl = rd32(r), mw = rd32(r), mh = rd32(r), mhz = rd32(r);

            if (r->err)
                return GB_EPROTO;
            if ((fl & 1u) != 0 && mw != 0 && mh != 0) {
                w->out_w = mw;
                w->out_h = mh;
                w->out_mhz = mhz;
                if (w->state == WS_READY)
                    set_mode(g, w);                 /* the display changed its rate while we show on it */
            }
        }
        return 0;
    case WK_SEAT:
        if (op == 0) {                              /* capabilities */
            u32 caps = rd32(r);
            struct wl_tx *t;
            int e = 0;

            if (r->err)
                return GB_EPROTO;
            t = dev_alloc(sizeof(*t));
            if (t == NULL)
                return GB_ENOMEM;
            /* A capability that went away makes its wl_pointer / wl_keyboard inert for good: release it, and get a fresh one when the capability returns (a virtual or hot-plugged device). */
            if ((caps & 1u) == 0 && w->id_pointer != 0) {
                tx_begin(t, w->id_pointer, WLPTR_RELEASE);
                tx_end(t);
                w->kind[w->id_pointer] = WK_DEAD;
                w->id_pointer = 0;
                w->ptr_inside = 0;
            }
            if ((caps & 2u) == 0 && w->id_keyboard != 0) {
                tx_begin(t, w->id_keyboard, WLKBD_RELEASE);
                tx_end(t);
                w->kind[w->id_keyboard] = WK_DEAD;
                w->id_keyboard = 0;
                release_keys(g, w);
            }
            if ((caps & 1u) != 0 && w->id_pointer == 0) {
                w->id_pointer = wl_new(w, WK_POINTER, 0);
                if (w->id_pointer != 0) {
                    tx_begin(t, w->id_seat, WLSEAT_GET_POINTER);
                    tx_put(t, w->id_pointer);
                    tx_end(t);
                }
            }
            if ((caps & 2u) != 0 && w->id_keyboard == 0) {
                w->id_keyboard = wl_new(w, WK_KEYBOARD, 0);
                if (w->id_keyboard != 0) {
                    tx_begin(t, w->id_seat, WLSEAT_GET_KEYBOARD);
                    tx_put(t, w->id_keyboard);
                    tx_end(t);
                }
            }
            w->seat_caps = caps;
            e = wl_flush(g, w, t);
            dev_free(t);
            return e;
        }
        return 0;                                   /* name */
    case WK_POINTER:
        switch (op) {
        case 0: {                                   /* enter(serial, surface, x, y) */
            u32 serial = rd32(r);

            (void)rd32(r);
            w->ptr_x = rd32(r);
            w->ptr_y = rd32(r);
            if (r->err)
                return GB_EPROTO;
            w->ptr_serial = serial;
            w->ptr_inside = 1;
            post_pointer_pos(g, w);
            wl_apply_cursor(g, w);
            return 0;
        }
        case 1:                                     /* leave */
            w->ptr_inside = 0;
            return 0;
        case 2:                                     /* motion(time, x, y) */
            (void)rd32(r);
            w->ptr_x = rd32(r);
            w->ptr_y = rd32(r);
            if (r->err)
                return GB_EPROTO;
            post_pointer_pos(g, w);
            return 0;
        case 3: {                                   /* button(serial, time, button, state) */
            struct lkl_input_event ev[2];
            u32 button;
            u32 state;

            (void)rd32(r);
            (void)rd32(r);
            button = rd32(r);
            state = rd32(r);
            if (r->err)
                return GB_EPROTO;
            ev[0].type = 1;
            ev[0].code = (lkl_u16)button;
            ev[0].value = state != 0 ? 1 : 0;
            ev[1].type = 0;
            ev[1].code = 0;
            ev[1].value = 0;
            (void)lkl_dev_input_post(LKL_INPUT_TABLET, ev, 2);
            return 0;
        }
        case 4: {                                   /* axis(time, axis, value) */
            u32 axis;
            s32 v;

            (void)rd32(r);
            axis = rd32(r);
            v = (s32)rd32(r);
            if (r->err)
                return GB_EPROTO;
            if (axis < 2)
                w->ax_val[axis] += v;
            return 0;
        }
        case 5:                                     /* frame */
            ev_pointer_frame(g, w);
            return 0;
        case 8: {                                   /* axis_discrete(axis, discrete) */
            u32 axis = rd32(r);
            s32 d = (s32)rd32(r);

            if (r->err)
                return GB_EPROTO;
            if (axis < 2) {
                w->ax_disc[axis] += d;
                w->ax_has_disc[axis] = 1;
            }
            return 0;
        }
        default:                                    /* axis_source, axis_stop, ... */
            return 0;
        }
    case WK_KEYBOARD:
        switch (op) {
        case 0:                                     /* keymap(format, fd, size): the descriptor was collected with the data */
            if (w->c.nfds != 0) {
                u32 i;

                vt_fd_close(g, w->c.fds[0]);
                for (i = 1; i < w->c.nfds; i++)
                    w->c.fds[i - 1] = w->c.fds[i];
                w->c.nfds--;
            }
            return 0;
        case 2:                                     /* leave */
            release_keys(g, w);
            return 0;
        case 3: {                                   /* key(serial, time, key, state) */
            struct lkl_input_event ev[2];
            u32 key, state;

            (void)rd32(r);
            (void)rd32(r);
            key = rd32(r);
            state = rd32(r);
            if (r->err)
                return GB_EPROTO;
            if (key < 248) {
                if (state != 0)
                    w->keys_down[key >> 3] |= (u8)(1u << (key & 7));
                else
                    w->keys_down[key >> 3] &= (u8)~(1u << (key & 7));
            }
            ev[0].type = 1;
            ev[0].code = (lkl_u16)key;
            ev[0].value = state != 0 ? 1 : 0;
            ev[1].type = 0;
            ev[1].code = 0;
            ev[1].value = 0;
            (void)lkl_dev_input_post(LKL_INPUT_KEYBOARD, ev, 2);
            return 0;
        }
        default:                                    /* enter, modifiers, repeat_info */
            return 0;
        }
    case WK_ZC_MGR:
        if (op == 0) {                              /* vblank(time_lo, time_hi): guest CLOCK_MONOTONIC ns */
            u64 stamp = rd32(r);
            stamp |= (u64)rd32(r) << 32;
            if (r->err) return GB_EPROTO;
            if (stamp && stamp > __atomic_load_n((u64 *)&g->config[24], __ATOMIC_RELAXED)) {
                wl_vblank_publish(g, stamp);
                gpu_cfg_event(g, 0);                /* phase changed, not a display hotplug */
            }
            return 0;
        }
        return GB_EPROTO;
    case WK_ZC_IMG: {
        struct wl_zc_slot *z = w->arg[obj] < GPU_ZC_CACHE ? &w->zc[w->arg[obj]] : NULL;

        if (z == NULL || z->handle == 0 || z->id != obj) {
            (void)rd32(r);
            return 0;                               /* an event of an image already destroyed / replaced */
        }
        if (op == WLZI_EV_DONE) {
            u32 seq = rd32(r);

            if (r->err)
                return GB_EPROTO;
            if (z->seq != 0 && seq >= z->seq) {     /* render released the presented image: answer its waiting flushes */
                u32 sq = z->seq;

                z->seq = 0;
                z->tries = 0;
                gpu_sc_img_done(g, z->handle, sq);
                gpu_sc_img_idle(g);                 /* a flush held because THIS image was busy goes now */
            }
            return 0;
        }
        if (op == WLZI_EV_FAILED) {
            u32 reason = rd32(r);
            u64 h = z->handle;

            if (r->err)
                return GB_EPROTO;
            w->kind[obj] = WK_DEAD;                 /* the object is gone either way */
            z->id = 0;
            if (reason == 35u) {                    /* EAGAIN: the compositor holds too many images until its render ends: create_image is retried (same handle) a few ms later, the present with it */
                z->tries++;
                z->retry_at = gpu_now_ms() + 4u;
                z->deadline = z->retry_at + WL_ZC_TIMEOUT_MS;
                return 0;
            }
            GPU_IO_ERR(g);
            lkl_printf("ps5: gpu scanout import refused by the compositor (reason %u, tries %u)\n", reason, z->tries);
            z->seq = 0;
            gpu_sc_img_lost(g, h);                  /* terminal for this image (releases it; the scanout is unbound when it was the bound one) */
            return 0;
        }
        return GB_EPROTO;
    }
    case WK_SURFACE:
    case WK_CSURFACE:
    case WK_SHM:
    case WK_COMPOSITOR:
    case WK_CPOOL:
    case WK_CBUFFER:
        return 0;                                   /* enter / leave / format: not used */
    default:
        return 0;                                   /* an event for an id we already destroyed */
    }
}

/* Decode every complete message of the receive buffer.  A nonzero result ends the connection. */
static int
wl_parse(struct gpu_dev *g, struct wl_pres *w)
{
    u32 off = 0;
    int e = 0;

    while (w->rxlen - off >= 8 && e == 0) {
        u32 obj, hdr, size, op;
        struct wl_rd r;

        dev_memcpy(&obj, w->rx + off, 4);
        dev_memcpy(&hdr, w->rx + off + 4, 4);
        size = hdr >> 16;
        op = hdr & 0xffffu;
        if (size < 8 || size > WL_MSG_MAX || (size & 3u) != 0)
            return GB_EPROTO;
        if (w->rxlen - off < size)
            break;
        r.p = w->rx + off + 8;
        r.left = size - 8;
        r.err = 0;
        e = wl_event(g, w, obj, op, &r);
        if (e == 0 && w->state == WS_DOWN)
            return 0;                               /* the handler tore the connection down */
        off += size;
    }
    if (e != 0)
        return e;
    if (off != 0) {
        for (u32 i = 0; i < w->rxlen - off; i++)
            w->rx[i] = w->rx[off + i];             /* overlap-safe forward move */
        w->rxlen -= off;
    }
    return 0;
}

static void
wl_readable(struct gpu_dev *g, struct wl_pres *w)
{
    u32 got = 0;
    int e;

    if (w->rxlen >= WL_RX_CAP) {
        wl_down(g, w);
        return;
    }
    e = vt_recv_some(g, &w->c, w->rx + w->rxlen, WL_RX_CAP - w->rxlen, &got);
    if (e == GB_EAGAIN || e == GB_EINTR || e == DEV_B_ERESTART) {
        wl_arm(g, w);
        return;
    }
    if (e != 0 || w->c.violation) {
        wl_down(g, w);
        return;
    }
    w->rxlen += got;
    e = wl_parse(g, w);
    if (e != 0) {
        GPU_IO_ERR(g);
        wl_down(g, w);
        return;
    }
    if (w->state != WS_DOWN)
        wl_arm(g, w);
}

/* ---- gpu_pres_ops ------------------------------------------------------------------------------------------------------------------------------------------------------ */

static struct wl_pres *
wp(struct gpu_scanout *sc)
{
    return sc->pres_ctx;
}

/* The frame watchdog's view of the presenter: connection state and every present the compositor has not answered, by slot. */
void
gpu_wl_stall_state(struct gpu_dev *g, struct gpu_wl_stall *s)
{
    const struct wl_pres *w;
    u32 i;

    s->up = 0;
    if (g->sc.pres != &wl_pres_ops || (w = wp(&g->sc)) == NULL)
        return;
    s->up = 1;
    s->state = w->state;
    s->fd = w->c.fd;
    s->rxlen = w->rxlen;
    s->since_ms = w->state_since_ms;
    s->id_zc_mgr = w->id_zc_mgr;
    s->n = 0;
    for (i = 0; i < GPU_ZC_CACHE; i++) {
        const struct wl_zc_slot *z = &w->zc[i];

        if (z->handle == 0 || z->seq == 0)
            continue;
        s->p[s->n].handle = z->handle;
        s->p[s->n].sent_ns = z->sent_ns;
        s->p[s->n].deadline = z->deadline;
        s->p[s->n].seq = z->seq;
        s->p[s->n].id = z->id;
        s->p[s->n].tries = z->tries;
        s->n++;
    }
}

void
gpu_wl_stall_print(const struct gpu_wl_stall *s, u64 now_ns)
{
    u32 i;

    if (!s->up) {
        lkl_printf("ps5: frame-stall  blocked: presenter is not the wayland one\n");
        return;
    }
    lkl_printf("ps5: frame-stall  blocked: wayland presenter state=%u fd=%d rx_bytes=%u since_ms=%llu id_zc_mgr=%u (unanswered presents follow)\n",
               s->state, s->fd, s->rxlen, (unsigned long long)s->since_ms, s->id_zc_mgr);
    for (i = 0; i < s->n; i++)
        lkl_printf("ps5: frame-stall   present seq=%u handle=%llx object=%u tries=%u sent_ms_ago=%llu deadline_ms=%llu\n", s->p[i].seq, (unsigned long long)s->p[i].handle, s->p[i].id, s->p[i].tries,
                   (unsigned long long)(s->p[i].sent_ns && now_ns > s->p[i].sent_ns ? (now_ns - s->p[i].sent_ns) / 1000000ull : 0), (unsigned long long)s->p[i].deadline);
}

static void wl_vptr_send(struct gpu_scanout *sc, struct wl_pres *w);

/* The Wayland presenter exposes only imported GPU images. In particular,
 * resize never creates a wl_shm_pool or scanout wl_buffer. */
static int
wlp_resize(struct gpu_scanout *sc, u32 w_px, u32 h_px)
{
    struct wl_pres *w = wp(sc);

    if (w_px == 0 || h_px == 0)
        return GB_EINVAL;
    w->img_w = w_px;                    /* image dimensions travel with image_import; the pointer needs the guest's mode */
    w->img_h = h_px;
    if (w->gcur_known)
        wl_vptr_send(sc, w);            /* the cursor queue does not wait for SET_SCANOUT: a position of the new mode may have been sent before it */
    if (w->cur_known && w->cur_visible)
        wl_apply_cursor(sc->g, w);      /* the image's size follows the mode */
    return 0;
}

/* ---- zero-copy presentation (docs/PS5_ZERO_COPY_PRESENT.md): the core is the client of the compositor's private ps5_zc_scanout global ------------------------------------------------ */

static struct wl_zc_slot *
wl_zc_find(struct wl_pres *w, u64 handle)
{
    u32 i;

    for (i = 0; i < GPU_ZC_CACHE; i++)
        if (w->zc[i].handle == handle && handle != 0)
            return &w->zc[i];
    return NULL;
}

/* create_image on the manager for slot z: the exported image (desc = the server's opaque words after the handle).  Errors of the compositor come back as `failed`. */
static int
wl_zc_send_create(struct gpu_dev *g, struct wl_pres *w, struct wl_zc_slot *z, const u32 *desc, u32 n, u32 width, u32 height)
{
    struct wl_tx *t;
    u32 i, id;
    int e;

    if (w->state != WS_READY || w->id_zc_mgr == 0 || n < 2 || n - 2 > 62u)
        return GB_EINVAL;
    id = wl_new(w, WK_ZC_IMG, (u8)(z - w->zc));
    if (id == 0)
        return GB_ENOMEM;
    t = dev_alloc(sizeof(*t));
    if (t == NULL) {
        w->kind[id] = WK_NONE;
        return GB_ENOMEM;
    }
    tx_begin(t, w->id_zc_mgr, WLZC_CREATE_IMAGE);
    tx_put(t, id);
    tx_put(t, (u32)z->handle);
    tx_put(t, (u32)(z->handle >> 32));
    tx_put(t, width);
    tx_put(t, height);
    tx_put(t, (n - 2) * 4u);                        /* array<u32>: the length in bytes, then the words (already a multiple of 4) */
    for (i = 2; i < n; i++)
        tx_put(t, desc[i]);
    tx_end(t);
    e = wl_flush(g, w, t);
    dev_free(t);
    if (e != 0) {
        w->kind[id] = WK_DEAD;
        wl_down(g, w);
        return e;
    }
    z->id = id;
    return 0;
}

static int
wl_zc_send_present(struct gpu_dev *g, struct wl_pres *w, struct wl_zc_slot *z)
{
    struct wl_tx *t = w->present_tx;
    int e;

    t->len = t->err = 0;
    tx_begin(t, z->id, WLZI_PRESENT);
    tx_put(t, z->seq);
    tx_put(t, z->dmg.x);
    tx_put(t, z->dmg.y);
    tx_put(t, z->dmg.w);
    tx_put(t, z->dmg.h);
    tx_end(t);
    GPU_PF_VAR(pf_t, gpu_pf_stamp());
    e = wl_flush(g, w, t);
    if (e != 0)
        wl_down(g, w);
    GPU_PF_DO(if (e == 0)
        GPU_PF_SPAN(GPU_FRAME_IMAGE, pf_t, z->pf_frame, z->handle, z->seq));
    return e;
}

static int
wlp_img_import(struct gpu_scanout *sc, u64 handle, const u32 *desc, u32 n, u32 width, u32 height)
{
    struct wl_pres *w = wp(sc);
    struct wl_zc_slot *z = wl_zc_find(w, handle);
    u32 i;

    if (z == NULL) {
        for (i = 0; i < GPU_ZC_CACHE && w->zc[i].handle != 0; i++)
            ;
        if (i == GPU_ZC_CACHE)
            return GB_ENOMEM;                       /* the core keeps at most GPU_ZC_CACHE images */
        z = &w->zc[i];
        dev_memset(z, 0, sizeof(*z));
        z->handle = handle;
    } else if (z->id != 0) {
        return 0;                                   /* already imported */
    }
    return wl_zc_send_create(sc->g, w, z, desc, n, width, height);
}

static int
wlp_img_ready(struct gpu_scanout *sc, u64 handle, u32 seq, const struct vgpu_rect *dmg)
{
    struct gpu_dev *g = sc->g;
    struct wl_pres *w = wp(sc);
    struct wl_zc_slot *z = wl_zc_find(w, handle);
    int e;

    if (w->state != WS_READY || z == NULL)
        return GB_EINVAL;
    if (z->seq != 0)
        return GB_EAGAIN;                           /* one frame in flight PER IMAGE: this image's last present is not answered yet */
    z->seq = seq;
    z->sent_ns = lkl_mw_now();
    GPU_PF_DO(z->pf_frame = sc->pf_frame);
    z->dmg = *dmg;
    z->tries = 0;
    z->deadline = gpu_now_ms() + WL_ZC_TIMEOUT_MS;
    if (z->id == 0) {                               /* timed-out image: old object was destroyed; reimport the cached export */
        const u32 *desc;
        u32 n, wd, ht;

        z->retry_at = 0;
        e = gpu_sc_zc_desc(g, handle, &desc, &n, &wd, &ht);
        if (e == 0)
            e = wl_zc_send_create(g, w, z, desc, n, wd, ht);
        if (e != 0) {
            z->seq = 0;
            return e;
        }
    }
    e = wl_zc_send_present(g, w, z);
    if (e != 0)
        z->seq = 0;
    return e;
}

static void
wlp_img_release(struct gpu_scanout *sc, u64 handle)
{
    struct gpu_dev *g = sc->g;
    struct wl_pres *w = wp(sc);
    struct wl_zc_slot *z;
    struct wl_tx *t;

    if (w == NULL)
        return;
    z = wl_zc_find(w, handle);
    if (z == NULL)
        return;
    if (z->id != 0) {
        t = w->state == WS_READY ? dev_alloc(sizeof(*t)) : NULL;
        if (t == NULL) {
            /* The compositor still owns a native image mapping. If the
             * destroy cannot be sent, closing its client destroys it. */
            wl_down(g, w);
            return;
        }
        tx_begin(t, z->id, WLZI_DESTROY);
        tx_end(t);
        if (wl_flush(g, w, t) != 0) {
            dev_free(t);
            wl_down(g, w);
            return;
        }
        dev_free(t);
        w->kind[z->id] = WK_DEAD;                   /* the id is free once the server's delete_id arrives */
    }
    dev_memset(z, 0, sizeof(*z));
}

/* The periodic part: re-create an image the compositor refused with EAGAIN or whose present it left unanswered, and present its pending frame again. */
static void
wl_zc_tick(struct gpu_dev *g, struct wl_pres *w, u64 now)
{
    u32 i;

    for (i = 0; i < GPU_ZC_CACHE && w->state == WS_READY; i++) {
        struct wl_zc_slot *z = &w->zc[i];
        const u32 *desc;
        u32 n, wd, ht;

        if (z->handle == 0)
            continue;
        if (z->seq != 0 && now >= z->deadline) {
            lkl_printf("ps5: gpu scanout: compositor did not complete frame %u within %u ms; giving it the image again\n",
                       z->seq, WL_ZC_TIMEOUT_MS);
            GPU_IO_ERR(g);
            GPIPE_NOTE(GPN_ZC_TIMEOUT);
            GPU_PF_POINT(GPU_FRAME_STAGE, z->pf_frame, GPF_FRAME_TIMEOUT, z->seq);
            z->retry_at = now;
            z->deadline = now + WL_ZC_TIMEOUT_MS;
            if (z->id != 0) {
                struct wl_tx *t = w->present_tx;

                t->len = t->err = 0;
                tx_begin(t, z->id, WLZI_DESTROY);
                tx_end(t);
                w->kind[z->id] = WK_DEAD;
                z->id = 0;
                if (wl_flush(g, w, t) != 0) {
                    wl_down(g, w);
                    return;
                }
            }
        }
        if (z->id == 0 && z->retry_at != 0 && now >= z->retry_at) {
            const int waited_for = gpu_sc_img_inflight(g, z->handle, z->seq);

            z->retry_at = 0;
            if (!waited_for)
                z->seq = 0;                         /* another image has replaced this frame: showing it now would go back in time */
            if (gpu_sc_zc_desc(g, z->handle, &desc, &n, &wd, &ht) != 0 || wl_zc_send_create(g, w, z, desc, n, wd, ht) != 0) {
                u64 h = z->handle;

                z->seq = 0;
                gpu_sc_img_lost(g, h);
                continue;
            }
            if (!waited_for)
                gpu_sc_img_idle(g);
            else if (wl_zc_send_present(g, w, z) != 0)
                return;
        }
    }
}

static void
wlp_cursor(struct gpu_scanout *sc, const u32 *argb, u32 hot_x, u32 hot_y, int visible)
{
    struct wl_pres *w = wp(sc);

    __atomic_add_fetch(&wl_cur_cnt[WLC_SEEN], 1, __ATOMIC_RELAXED);
    dev_memcpy(w->cur, argb, sizeof(w->cur));
    w->cur_hot_x = hot_x;
    w->cur_hot_y = hot_y;
    w->cur_visible = visible;
    w->cur_known = 1;
    w->cur_dirty = 1;
    wl_apply_cursor(sc->g, w);
}

/* The pointer position the guest means: the cursor plane's top-left + the image's hotspot.  The DRM cursor plane of a para-virtualised driver (DRIVER_CURSOR_HOTSPOT, drivers/gpu/drm/drm_plane.c "hotspot
 * properties") has CRTC_X/Y = the position of the image's TOP-LEFT corner; the pixel that clicks is that + HOTSPOT_X/Y ("the position of the combined cursor plane + offset can be used for coordinating
 * with input").  The compositor's virtual pointer is a POINTER position and the image is drawn with its hotspot on it (wl_pointer.set_cursor), so the hotspot must be added here: sending the plane
 * position drew the arrow's tip hotspot-pixels up-left of where the guest clicks.  A hidden cursor has no hotspot. */
static void
wl_vptr_update(struct gpu_scanout *sc, struct wl_pres *w)
{
    const s64 px = (s64)w->gpos_x + (w->cur_visible ? w->cur_hot_x : 0), py = (s64)w->gpos_y + (w->cur_visible ? w->cur_hot_y : 0);
    const u32 ux = px < 0 ? 0 : px > 0xffffffffll ? 0xffffffffu : (u32)px, uy = py < 0 ? 0 : py > 0xffffffffll ? 0xffffffffu : (u32)py;      /* past the last pixel: clamped by wl_vptr_motion */

    if (!LKL_TARGET_GUEST_POINTER || !w->gpos_known)
        return;
    if (w->gcur_known && w->gcur_x == ux && w->gcur_y == uy)
        return;
    w->gcur_x = ux;
    w->gcur_y = uy;
    w->gcur_known = 1;
    wl_vptr_send(sc, w);
}

static void
wl_vptr_send(struct gpu_scanout *sc, struct wl_pres *w)
{
    struct wl_tx *t;

    if (w->state != WS_READY || w->id_vptr == 0) {
        __atomic_add_fetch(&wl_cur_cnt[WLC_MOVE_SKIP], 1, __ATOMIC_RELAXED);
        return;
    }
    t = dev_alloc(sizeof(*t));
    if (t == NULL)
        return;
    wl_vptr_motion(t, w, sc);
    if (wl_flush(sc->g, w, t) == 0)
        __atomic_add_fetch(&wl_cur_cnt[WLC_MOVE_SENT], 1, __ATOMIC_RELAXED);
    dev_free(t);
}

/* MOVE_CURSOR / the position of an UPDATE_CURSOR: the guest's cursor plane moved (LKL_TARGET_GUEST_POINTER).  An unchanged pointer position sends nothing. */
static void
wlp_cursor_move(struct gpu_scanout *sc, int x, int y)
{
    struct wl_pres *w = wp(sc);

    w->gpos_x = x;
    w->gpos_y = y;
    w->gpos_known = 1;
    wl_vptr_update(sc, w);
}

static u64
wlp_deadline(struct gpu_scanout *sc)
{
    struct wl_pres *w = wp(sc);
    u64 d = 0;

    if (w->state == WS_DOWN)
        d = w->retry_at;
    else if (w->state != WS_READY)
        d = w->state_since_ms + WL_HANDSHAKE_MS;
    {
        u32 i;

        for (i = 0; i < GPU_ZC_CACHE; i++) {
            const struct wl_zc_slot *z = &w->zc[i];
            u64 t = z->id == 0 && z->retry_at != 0 ? z->retry_at : z->seq != 0 ? z->deadline : 0;

            if (z->handle != 0 && t != 0 && (d == 0 || t < d))
                d = t;
        }
    }
    return d;
}

static void
wlp_tick(struct gpu_scanout *sc, u64 now)
{
    struct gpu_dev *g = sc->g;
    struct wl_pres *w = wp(sc);

    if (w->state == WS_DOWN) {
        if (now >= w->retry_at && !gpu_should_abort(g)) {
            if (wl_connect(g, w) != 0)
                wl_down(g, w);                      /* the next attempt is scheduled with the backoff */
        }
        return;
    }
    if (w->state != WS_READY && now >= w->state_since_ms + WL_HANDSHAKE_MS) {
        wl_down(g, w);
        return;
    }
    wl_zc_tick(g, w, now);
}

static void
wlp_close(struct gpu_scanout *sc)
{
    struct gpu_dev *g = sc->g;
    struct wl_pres *w = wp(sc);

    if (w == NULL)
        return;
    if (w->watch_armed && w->c.fd >= 0)
        gpu_kq_unwatch(g, w->c.fd);
    w->watch_armed = 0;
    vt_close(g, &w->c);
    pool_free(g, &w->cpool);
    dev_free(w->rx);
    dev_free(w->present_tx);
    dev_free(w);
    sc->pres_ctx = NULL;
}

const struct gpu_pres_ops wl_pres_ops = {
    .resize = wlp_resize,
    .img_only = 1,
    .img_import = wlp_img_import,
    .img_ready = wlp_img_ready,
    .img_release = wlp_img_release,
    .cursor = wlp_cursor,
    .cursor_move = wlp_cursor_move,
    .deadline_ms = wlp_deadline,
    .tick = wlp_tick,
    .close = wlp_close,
};

/* The kqueue event of the socket (cookie GPU_CK_WL). */
void
wl_on_event(struct gpu_dev *g, const struct gpu_evt *ev)
{
    struct wl_pres *w = g->sc.pres_ctx;

    if (w == NULL || g->sc.pres != &wl_pres_ops || w->c.fd < 0 || !w->watch_armed || w->watch_gen != GPU_CK_GEN(ev->cookie))
        return;                                     /* stale */
    w->watch_armed = 0;                             /* one-shot: consumed */
    if ((ev->flags & LKL_KQ_EV_ERROR) != 0 || ((ev->flags & LKL_KQ_EV_EOF) != 0 && ev->data <= 0)) {
        wl_down(g, w);
        return;
    }
    wl_readable(g, w);
}

/* Presenter setup (sc_init / sc_start): allocate the state; the first connection is made by the first tick. */
int
wl_attach(struct gpu_dev *g)
{
    struct wl_pres *w = dev_alloc(sizeof(*w));

    if (w == NULL)
        return GB_ENOMEM;
    w->rx = dev_alloc(WL_RX_CAP);
    if (w->rx == NULL) {
        dev_free(w);
        return GB_ENOMEM;
    }
    w->present_tx = dev_alloc(sizeof(*w->present_tx));
    if (w->present_tx == NULL) {
        dev_free(w->rx);
        dev_free(w);
        return GB_ENOMEM;
    }
    w->g = g;
    w->c.fd = -1;
    w->cpool.fd = -1;
    wl_forget_objects(w);
    set_state(w, WS_DOWN);
    w->retry_at = gpu_now_ms();                     /* connect at once; a failure backs off */
    g->sc.pres_ctx = w;
    return 0;
}
