/* core_gpu_host_scanout.inc - the KMS scanout (core/dev/dev_gpu_scanout.c, plan 3.20): 2D resources, scanout binding, paced flushes, damage tracking across the
 * presenter's rotating buffers, cursor, fence order, hot-plug.  A piece of tests/core_gpu_host.c (#included in place; not compiled on its own).
 * The headless presenter hashes every presented frame (LKL_GPU_F_SCANOUT_CRC), so the tests compare what Linux would have shown with what the guest memory held. */

#define VC_FLUSH_2D 0x0104
#define VC_ATTACH_BACKING 0x0106
#define VC_DETACH_BACKING 0x0107
#define VC_UPDATE_CURSOR 0x0300
#define VC_MOVE_CURSOR 0x0301
#define VR_BAD_SCANOUT 0x1202
#define SF_XRGB 2u
#define SF_ARGB 1u

struct srect { u32 x, y, w, h; };

/* the presenter's frame hash (dev_gpu_scanout.c hash_frame; documented with lkl_gpu_stats.sc_crc) */
static u64 sc_hash(const u8 *p, u64 bytes)
{
    u64 h = 0xcbf29ce484222325ull, i;

    for (i = 0; i < bytes / 8; i++) {
        u64 w;

        memcpy(&w, p + 8 * i, 8);
        h = (h ^ w) * 0x100000001b3ull;
        h ^= h >> 29;
    }
    return h;
}

static u32 sc_hash32(const u8 *p, u32 n)
{
    u32 h = 2166136261u, i;

    for (i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

static u32 sc_create(u32 id, u32 fmt, u32 w, u32 h)
{
    struct { struct vh hd; u32 id, fmt, w, h; } c;

    mkh(&c.hd, VC_CREATE_2D, 0, 0, 0, 0);
    c.id = id; c.fmt = fmt; c.w = w; c.h = h;
    return vg_sync(&c, sizeof(c), NULL, 0, NULL, NULL);
}

/* Attach `bytes` of guest RAM at p as entries cut at the given lengths (the last entry takes the rest). */
static u32 sc_attach(u32 id, void *p, u32 bytes, const u32 *cuts, u32 ncuts)
{
    struct { struct vh hd; u32 id, n; } c;
    struct { u64 addr; u32 len, pad; } e[16];
    u32 i, off = 0;

    mkh(&c.hd, VC_ATTACH_BACKING, 0, 0, 0, 0);
    c.id = id;
    for (i = 0; i < ncuts; i++) {
        e[i].addr = (u64)(unsigned long)((u8 *)p + off);
        e[i].len = cuts[i];
        e[i].pad = 0;
        off += cuts[i];
    }
    e[ncuts].addr = (u64)(unsigned long)((u8 *)p + off);
    e[ncuts].len = bytes - off;
    e[ncuts].pad = 0;
    c.n = ncuts + 1;
    return vg_sync(&c, sizeof(c), e, (ncuts + 1) * 16, NULL, NULL);
}

static u32 sc_set_scanout(u32 scanout, u32 res, struct srect r)
{
    struct { struct vh hd; struct srect r; u32 scanout, res; } c;

    mkh(&c.hd, VC_SET_SCANOUT, 0, 0, 0, 0);
    c.r = r; c.scanout = scanout; c.res = res;
    return vg_sync(&c, sizeof(c), NULL, 0, NULL, NULL);
}

static u32 sc_xfer(u32 res, struct srect r, u64 offset)
{
    struct { struct vh hd; struct srect r; u64 off; u32 res, pad; } c;

    mkh(&c.hd, VC_TRANSFER_2D, 0, 0, 0, 0);
    c.r = r; c.off = offset; c.res = res; c.pad = 0;
    return vg_sync(&c, sizeof(c), NULL, 0, NULL, NULL);
}

static struct vreq sc_flush_post(u32 res, struct srect r, u32 flags, u64 fence)
{
    struct { struct vh hd; struct srect r; u32 res, pad; } c;

    mkh(&c.hd, VC_FLUSH_2D, flags, fence, 0, 0);
    c.r = r; c.res = res; c.pad = 0;
    return vg_post(&c, sizeof(c), NULL, 0, 64);
}

static struct vreq sc_xfer_post(u32 res, struct srect r, u64 offset, u32 flags, u64 fence)
{
    struct { struct vh hd; struct srect r; u64 off; u32 res, pad; } c;

    mkh(&c.hd, VC_TRANSFER_2D, flags, fence, 0, 0);
    c.r = r; c.off = offset; c.res = res; c.pad = 0;
    return vg_post(&c, sizeof(c), NULL, 0, 64);
}

/* Wait for a posted request; returns its response type (0 = timeout) and the header. */
static u32 sc_wait(const struct vreq *q, struct vh *h, long long *t_ns, int ms)
{
    u32 used = 0;

    if (vg_wait(q, &used, ms) != 0)
        return 0;
    if (t_ns)
        *t_ns = now_ns();
    if (h)
        resp_hdr(q, h);
    return resp_type(q);
}

static u32 sc_flush(u32 res, struct srect r)
{
    struct vreq q = sc_flush_post(res, r, 0, 0);

    return sc_wait(&q, NULL, NULL, 4000);
}

static u32 sc_cursor(u32 type, u32 scanout, u32 x, u32 y, u32 res, u32 hx, u32 hy)
{
    struct { struct vh hd; u32 scanout, x, y, pad, res, hx, hy, pad2; } c;
    struct vreq q;
    u32 used = 0;

    mkh(&c.hd, type, 0, 0, 0, 0);
    c.scanout = scanout; c.x = x; c.y = y; c.pad = 0; c.res = res; c.hx = hx; c.hy = hy; c.pad2 = 0;
    q = vg_post_q(1, &c, sizeof(c), NULL, 0, 0, 1, 0);
    return q.head >= 0 && vg_wait(&q, &used, 4000) == 0 ? 1 : 0;
}

static void sc_pixels(u8 *img, u32 w, struct srect r, u32 seed)
{
    u32 x, y;

    for (y = r.y; y < r.y + r.h; y++)
        for (x = r.x; x < r.x + r.w; x++) {
            u32 px = 0xff000000u | ((seed * 0x9e3779b1u) ^ (x * 0x10001u) ^ (y * 0x1010101u));

            memcpy(img + ((u64)y * w + x) * 4, &px, 4);
        }
}

static struct lkl_gpu_stats sc_stats_wait_frames(u32 frames, int ms)
{
    struct lkl_gpu_stats s;
    long long end = now_ns() + (long long)ms * 1000000ll;

    for (;;) {
        s = gs();
        if (s.sc_frames >= frames || now_ns() > end)
            return s;
        sleep_ms(1);
    }
}

#define SC_W 64u
#define SC_H 48u

static void test_scanout(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct { struct vh h; struct { u32 x, y, w, h, enabled, flags; } pm[16]; } di;
    struct lkl_gpu_stats s0, s1;
    struct srect full = { 0, 0, SC_W, SC_H }, a = { 5, 10, 16, 12 }, b = { 30, 30, 20, 9 }, c = { 0, 40, 64, 8 };
    u8 *img, *want;
    u32 cuts[] = { 1000, 3000, 5000 }, cfgw[4], t, used = 0;
    struct vreq q;
    struct vh h;
    int i;

    gc.flags = LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = SC_W; gc.sc_h = SC_H; gc.sc_hz = 50;
    srv_reset();
    CHECK(gpu_up(&gc) == 0);
    for (i = 0; i < 4; i++)
        CHECK(mmio_rc(R_CONFIG + 4u * (u32)i, &cfgw[i], 4, 0) == 0);
    CHECK(cfgw[0] == 0 && cfgw[2] == 1 && cfgw[3] == 1);                          /* num_scanouts = 1, num_capsets = 1, no pending event */
    mkh(&di.h, VC_DISPLAY_INFO, 0, 0, 0, 0);
    q = vg_post(&di.h, sizeof(di.h), NULL, 0, sizeof(di));
    CHECK(vg_wait(&q, &used, 4000) == 0 && used == sizeof(di));
    memcpy(&di, q.resp, sizeof(di));
    CHECK(di.h.type == VR_DISPLAY && di.pm[0].x == 0 && di.pm[0].y == 0 && di.pm[0].w == SC_W && di.pm[0].h == SC_H && di.pm[0].enabled == 1);
    for (i = 1; i < 16; i++)
        CHECK(di.pm[i].w == 0 && di.pm[i].enabled == 0);

    /* resources: ids are one namespace, formats and sizes are checked */
    CHECK(sc_create(1, SF_XRGB, SC_W, SC_H) == VR_OK);
    CHECK(sc_create(1, SF_XRGB, SC_W, SC_H) == VR_BAD_RES);
    CHECK(sc_create(0, SF_XRGB, SC_W, SC_H) == VR_BAD_RES);
    CHECK(sc_create(2, 67, SC_W, SC_H) == VR_BAD_PARAM);                          /* R8G8B8A8: not offered */
    CHECK(sc_create(2, SF_XRGB, 0, 4) == VR_BAD_PARAM && sc_create(2, SF_XRGB, 8193, 4) == VR_BAD_PARAM);
    img = ram_alloc(SC_W * SC_H * 4, 4096);
    want = malloc(SC_W * SC_H * 4);
    CHECK(img != NULL && want != NULL);
    memset(img, 0, SC_W * SC_H * 4);
    CHECK(sc_xfer(1, full, 0) == VR_UNSPEC);                                      /* no backing yet */
    CHECK(sc_attach(1, img, SC_W * SC_H * 4, cuts, 3) == VR_OK);
    CHECK(sc_attach(1, img, SC_W * SC_H * 4, cuts, 3) == VR_UNSPEC);              /* one attach until detached */
    CHECK(sc_attach(7, img, 4096, NULL, 0) == VR_BAD_RES);
    CHECK(sc_xfer(1, full, 0) == VR_OK);
    CHECK(sc_xfer(1, a, 0) == VR_BAD_PARAM);                                      /* offset must be y * stride + x * 4 */
    CHECK(sc_xfer(1, a, (u64)a.y * SC_W * 4 + a.x * 4) == VR_OK);
    {
        struct srect out = { 60, 0, 8, 4 };

        CHECK(sc_xfer(1, out, 60 * 4) == VR_BAD_PARAM);                           /* outside the resource */
    }
    CHECK(sc_xfer(9, full, 0) == VR_BAD_RES);

    /* scanout binding */
    CHECK(sc_set_scanout(1, 1, full) == VR_BAD_SCANOUT);
    CHECK(sc_set_scanout(0, 9, full) == VR_BAD_RES);
    {
        struct srect big = { 0, 0, SC_W + 1, SC_H };

        CHECK(sc_set_scanout(0, 1, big) == VR_BAD_PARAM);
    }
    s0 = gs();
    CHECK(sc_flush(1, full) == VR_OK);                                            /* not bound yet: completes at once, shows nothing */
    s1 = gs();
    CHECK(s1.sc_frames == s0.sc_frames);
    CHECK(sc_set_scanout(0, 1, full) == VR_OK);

    /* frame 1: the whole image */
    sc_pixels(img, SC_W, full, 1);
    memcpy(want, img, SC_W * SC_H * 4);
    {
        long long t0 = now_ns(), t1;

        q = sc_flush_post(1, full, VF_FENCE, 41);
        t = sc_wait(&q, &h, &t1, 4000);
        CHECK(t == VR_OK && (h.flags & VF_FENCE) && h.fence == 41);               /* the fence echoes */
        CHECK(t1 - t0 >= 10ll * 1000000ll);                                       /* held for the frame callback (20 ms) */
    }
    s1 = gs();
    CHECK(s1.sc_frames == 1 && s1.sc_copy_bytes == SC_W * SC_H * 4 && s1.sc_crc == sc_hash(want, SC_W * SC_H * 4));

    /* damage: only the flushed rectangles are copied, yet every buffer shows the whole current image */
    sc_pixels(img, SC_W, a, 2);                                                   /* frame 2 */
    sc_pixels(want, SC_W, a, 2);
    s0 = gs();
    CHECK(sc_xfer(1, a, (u64)a.y * SC_W * 4 + a.x * 4) == VR_OK && sc_flush(1, a) == VR_OK);
    s1 = gs();
    CHECK(s1.sc_frames == s0.sc_frames + 1 && s1.sc_crc == sc_hash(want, SC_W * SC_H * 4));
    CHECK(s1.sc_copy_bytes - s0.sc_copy_bytes == SC_W * SC_H * 4);                /* the second buffer never held a frame: whole */
    sc_pixels(img, SC_W, b, 3);                                                   /* frame 3: buffer 0 missed frame 2 (a) */
    sc_pixels(want, SC_W, b, 3);
    s0 = gs();
    CHECK(sc_flush(1, b) == VR_OK);
    s1 = gs();
    CHECK(s1.sc_crc == sc_hash(want, SC_W * SC_H * 4));
    {
        u32 x1 = a.x < b.x ? a.x : b.x, y1 = a.y < b.y ? a.y : b.y;
        u32 x2 = a.x + a.w > b.x + b.w ? a.x + a.w : b.x + b.w, y2 = a.y + a.h > b.y + b.h ? a.y + a.h : b.y + b.h;

        CHECK(s1.sc_copy_bytes - s0.sc_copy_bytes == 4ull * (x2 - x1) * (y2 - y1));   /* the bounding box of what it owed plus the new damage */
    }
    sc_pixels(img, SC_W, c, 4);                                                   /* frame 4 */
    sc_pixels(want, SC_W, c, 4);
    CHECK(sc_flush(1, c) == VR_OK);
    s1 = gs();
    CHECK(s1.sc_crc == sc_hash(want, SC_W * SC_H * 4));

    /* flushes that arrive while a frame is in flight merge into one frame; every one completes, fences in order, at the same callback */
    {
        struct vreq f[4];
        struct srect r[4] = { { 0, 0, 8, 8 }, { 8, 8, 8, 8 }, { 16, 16, 8, 8 }, { 24, 24, 8, 8 } };
        long long tm[4];
        struct vh hh;
        u32 k;

        s0 = gs();
        for (k = 0; k < 4; k++) {                                                 /* the guest owns its memory while no flush is outstanding */
            sc_pixels(img, SC_W, r[k], 10 + k);
            sc_pixels(want, SC_W, r[k], 10 + k);
        }
        for (k = 0; k < 4; k++)
            f[k] = sc_flush_post(1, r[k], VF_FENCE, 50 + k);
        for (k = 0; k < 4; k++) {
            CHECK(sc_wait(&f[k], &hh, &tm[k], 4000) == VR_OK && hh.fence == 50 + k);
        }
        s1 = sc_stats_wait_frames(s0.sc_frames + 2, 1000);
        CHECK(s1.sc_frames == s0.sc_frames + 2);                                  /* the first flush alone, the other three merged */
        CHECK(s1.sc_flushes == s0.sc_flushes + 4 && s1.sc_crc == sc_hash(want, SC_W * SC_H * 4));
        CHECK(tm[3] - tm[0] >= 10ll * 1000000ll);                                 /* pacing: the merged frame waited for the first one's callback */
    }

    /* a fenced command never completes before an earlier fenced flush that still waits */
    {
        struct vreq f, x;
        struct vh hf, hx;

        f = sc_flush_post(1, full, VF_FENCE, 70);
        x = sc_xfer_post(1, a, (u64)a.y * SC_W * 4 + a.x * 4, VF_FENCE, 71);
        sleep_ms(5);
        CHECK(!vq_done(0, f.head) && !vq_done(0, x.head));
        CHECK(sc_wait(&f, &hf, NULL, 4000) == VR_OK && hf.fence == 70);
        CHECK(sc_wait(&x, &hx, NULL, 4000) == VR_OK && hx.fence == 71);
    }

    /* cursor: the image is read from the backing at UPDATE time */
    {
        u8 *cur_img = ram_alloc(32 * 32 * 4, 4096);
        u8 padded[64 * 64 * 4];
        u32 y, hot_x = 3, hot_y = 5;

        CHECK(cur_img != NULL && sc_create(3, SF_ARGB, 32, 32) == VR_OK);
        for (y = 0; y < 32 * 32; y++) {
            u32 px = 0x80000000u | y * 0x10203u;

            memcpy(cur_img + 4u * y, &px, 4);
        }
        CHECK(sc_attach(3, cur_img, 32 * 32 * 4, cuts, 2) == VR_OK);
        s0 = gs();
        CHECK(sc_cursor(VC_UPDATE_CURSOR, 0, 7, 9, 3, hot_x, hot_y));
        s1 = gs();
        CHECK(s1.sc_cursor_updates == s0.sc_cursor_updates + 1 && s1.cursor_requests == s0.cursor_requests + 1);
        memset(padded, 0, sizeof(padded));
        for (y = 0; y < 32; y++)
            memcpy(padded + (u64)y * 64 * 4, cur_img + (u64)y * 32 * 4, 32 * 4);
        CHECK(s1.sc_cursor_hash == (sc_hash32(padded, sizeof(padded)) ^ (hot_x * 31u + hot_y * 131u + 1u)));
        CHECK(sc_cursor(VC_MOVE_CURSOR, 0, 20, 21, 3, 0, 0));
        CHECK(gs().sc_cursor_updates == s1.sc_cursor_updates);                    /* a move is no update */
        CHECK(sc_cursor(VC_UPDATE_CURSOR, 0, 0, 0, 0, 0, 0));                     /* resource 0 hides it */
        {
            static const u8 zero[64 * 64 * 4];

            CHECK(gs().sc_cursor_updates == s1.sc_cursor_updates + 1 && gs().sc_cursor_hash == sc_hash32(zero, sizeof(zero)));
        }
        CHECK(sc_cursor(VC_UPDATE_CURSOR, 1, 0, 0, 3, 0, 0));                     /* an unknown scanout: ignored */
        CHECK(gs().sc_cursor_updates == s1.sc_cursor_updates + 1);
        CHECK(sc_cursor(VC_UPDATE_CURSOR, 0, 0, 0, 3, 0, 0) && gs().sc_cursor_updates == s1.sc_cursor_updates + 2);
        CHECK(c_simple(VC_UNREF, 0, 3, 0) == VR_OK);
    }

    /* unbind, detach, unref */
    CHECK(sc_set_scanout(0, 0, full) == VR_OK);
    CHECK(sc_flush(1, full) == VR_OK);                                            /* unbound: nothing shown */
    CHECK(sc_set_scanout(0, 1, full) == VR_OK);
    {
        struct { struct vh hd; u32 id, pad; } d;
        u32 st;

        mkh(&d.hd, VC_DETACH_BACKING, 0, 0, 0, 0);
        d.id = 1; d.pad = 0;
        st = vg_sync(&d, sizeof(d), NULL, 0, NULL, NULL);
        CHECK(st == VR_OK);
        CHECK(sc_xfer(1, full, 0) == VR_UNSPEC);
        CHECK(sc_flush(1, full) == VR_OK);                                        /* detaching unbound the scanout */
    }
    CHECK(c_simple(VC_UNREF, 0, 1, 0) == VR_OK && c_simple(VC_UNREF, 0, 1, 0) == VR_BAD_RES);
    free(want);
    s1 = gs();
    CHECK(s1.fences_pending == 0);
    gpu_down();
    check_baseline("scanout");
}

static void test_scanout_overtakes_renderer(void)
{
    const struct srect full = {0, 0, SC_W, SC_H};
    struct gcfg gc = GC_DEFAULT;
    u8 stream[16] = {0}, *img;
    u32 bytes = SC_W * SC_H * 4;
    static const int delayed[] = {VT_CMD_SYNC_CREATE, VT_CMD_SYNC_WAIT};

    srv_reset();
    gc.flags = LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = SC_W; gc.sc_h = SC_H; gc.sc_hz = 60;
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(1, 4) == VR_OK);
    img = ram_alloc(bytes, 4096);
    CHECK(img != NULL);
    CHECK(sc_create(2, SF_XRGB, SC_W, SC_H) == VR_OK);
    CHECK(sc_attach(2, img, bytes, NULL, 0) == VR_OK);
    CHECK(sc_set_scanout(0, 2, full) == VR_OK);
    for (unsigned i = 0; i < sizeof(delayed) / sizeof(delayed[0]); i++) {
        int cmd = delayed[i], seen = srv_count(1, (u32)cmd);
        u64 frames = gs().sc_frames;
        struct vreq render, upload, flush;

        srv_misbehave(MB_DELAY, cmd, 1);
        render = c_submit_post(1, 0, VF_FENCE | VF_RING, i + 1u, stream, sizeof(stream), sizeof(stream), 1);
        CHECK(srv_wait_count(1, (u32)cmd, seen + 1, 100));
        sc_pixels(img, SC_W, full, i + 1u);
        upload = sc_xfer_post(2, full, 0, 0, 0);
        flush = sc_flush_post(2, full, VF_FENCE | VF_RING, 100u + i);
        CHECK(sc_wait(&flush, NULL, NULL, 200) == VR_OK);
        CHECK(vg_wait(&upload, NULL, 0) == 0 && resp_type(&upload) == VR_OK);
        CHECK(gs().sc_frames == frames + 1 && gs().sc_crc == sc_hash(img, bytes));
        CHECK(vg_wait(&render, NULL, 0) != 0);
        CHECK(srv_wait_count(1, VT_CMD_SUBMIT_CMD2, (int)i + 1, 800));
        srv_signal(1, 1, i + 1u);
        CHECK(vg_wait(&render, NULL, 1000) == 0 && expect_fence(&render, VR_OK, i + 1u, 1, 0));
    }
    CHECK(c_res(VC_UNREF, 0, 2) == VR_OK && c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("scanout-overtakes-renderer");
}

/* A bigger mode through SET_SCANOUT resizes the presenter; a smaller rect of a larger resource shows the right pixels. */
static void test_scanout_rect(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct srect whole = { 0, 0, 128, 96 }, win = { 32, 16, 48, 40 }, big = { 0, 0, 96, 64 };
    struct lkl_gpu_stats s0, s1;
    u8 *img, *want;
    u32 x, y;

    gc.flags = LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = 64; gc.sc_h = 48; gc.sc_hz = 100;
    srv_reset();
    CHECK(gpu_up(&gc) == 0);
    CHECK(sc_create(1, SF_ARGB, 128, 96) == VR_OK);
    img = ram_alloc(128 * 96 * 4, 4096);
    want = malloc(48 * 40 * 4);
    sc_pixels(img, 128, whole, 5);
    CHECK(sc_attach(1, img, 128 * 96 * 4, (const u32[]){ 4096 }, 1) == VR_OK);
    CHECK(sc_set_scanout(0, 1, win) == VR_OK);                                    /* a window of the resource, a mode of its own size */
    for (y = 0; y < win.h; y++)
        for (x = 0; x < win.w; x++)
            memcpy(want + ((u64)y * win.w + x) * 4, img + ((u64)(win.y + y) * 128 + win.x + x) * 4, 4);
    s0 = gs();
    CHECK(sc_flush(1, whole) == VR_OK);                                           /* clipped to the window */
    s1 = gs();
    CHECK(s1.sc_frames == s0.sc_frames + 1 && s1.sc_copy_bytes - s0.sc_copy_bytes == 48 * 40 * 4 && s1.sc_crc == sc_hash(want, 48 * 40 * 4));
    free(want);
    {
        struct srect miss = { 0, 0, 16, 8 };

        s0 = gs();
        CHECK(sc_flush(1, miss) == VR_OK);                                        /* outside the window: no frame */
        CHECK(gs().sc_frames == s0.sc_frames);
    }
    want = malloc(96 * 64 * 4);
    CHECK(sc_set_scanout(0, 1, big) == VR_OK);                                    /* size change: new buffers */
    for (y = 0; y < big.h; y++)
        memcpy(want + (u64)y * 96 * 4, img + (u64)y * 128 * 4, 96 * 4);
    CHECK(sc_flush(1, big) == VR_OK);
    CHECK(gs().sc_crc == sc_hash(want, 96 * 64 * 4));
    free(want);
    gpu_down();
    check_baseline("scanout_rect");
}

/* A noisy earlier launch cannot exhaust the payload logger for the next one. */
static void test_scanout_reject_capture(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct srect full = { 0, 0, 64, 48 }, bad = { 60, 0, 8, 48 };
    lkl_u64 cur = 0;
    lkl_u32 n, lost;
    char buf[512];
    unsigned i;

    gc.sc_w = 64; gc.sc_h = 48;
    srv_reset();
    CHECK(gpu_up(&gc) == 0);
    CHECK(sc_create(1, SF_XRGB, 64, 48) == VR_OK);
    for (i = 0; i < 33; i++)
        CHECK(sc_set_scanout(0, 1, bad) == VR_BAD_PARAM);
    CHECK(sc_set_scanout(0, 1, full) == VR_OK);
    do {
        n = lkl_host_log_read(&cur, buf, sizeof(buf) - 1, &lost);
    } while (n != 0);
    CHECK(sc_set_scanout(0, 1, bad) == VR_BAD_PARAM);
    n = lkl_host_log_read(&cur, buf, sizeof(buf) - 1, &lost);
    buf[n] = '\0';
    CHECK(lost == 0 && strstr(buf, "gpu SET_SCANOUT rejected check=rect-outside-resource response=0x1205") != NULL);
    CHECK(strstr(buf, "resource=1 resource_size=64x48 format=2 rect=60,0+8x48") != NULL);
    gpu_down();
    check_baseline("scanout-reject-capture");
}

/* The connector goes away and comes back: GET_DISPLAY_INFO follows, the DISPLAY event and the config interrupt are raised, held flushes complete. */
static void test_scanout_hotplug(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct srect full = { 0, 0, 64, 48 };
    struct { struct vh h; struct { u32 x, y, w, h, enabled, flags; } pm[16]; } di;
    struct lkl_gpu_stats s0, s1;
    struct vreq q, f;
    struct vh h;
    u8 *img;
    u32 ev, gen0 = 0, gen1 = 0, one = 1, used = 0;
    long long t1;

    gc.flags = LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = 64; gc.sc_h = 48; gc.sc_hz = 5;                                     /* 200 ms frames: a held flush is clearly different from an immediate one */
    srv_reset();
    CHECK(gpu_up(&gc) == 0);
    CHECK(lkl_dev_gpu_display(1, 31, 40) == LKL_EINVAL);
    img = ram_alloc(64 * 48 * 4, 4096);
    sc_pixels(img, 64, full, 9);
    CHECK(sc_create(1, SF_XRGB, 64, 48) == VR_OK && sc_attach(1, img, 64 * 48 * 4, NULL, 0) == VR_OK && sc_set_scanout(0, 1, full) == VR_OK);
    CHECK(bar_rc(0x15, &gen0, 1, 0) == 0);
    gen0 &= 0xff;
    f = sc_flush_post(1, full, VF_FENCE, 5);
    sleep_ms(10);
    CHECK(!vq_done(0, f.head));                                                    /* held for the frame callback */
    s0 = gs();
    CHECK(lkl_dev_gpu_display(0, 0, 0) == 0);
    CHECK(sc_wait(&f, &h, &t1, 4000) == VR_OK && h.fence == 5);
    CHECK(gs().sc_frames == s0.sc_frames);                                         /* completed by the unplug, not by a frame (counted, not timed: no wall-clock bound to flake on a loaded machine) */
    for (ev = 0, used = 0; used < 200 && ev == 0; used++) {
        CHECK(mmio_rc(R_CONFIG, &ev, 4, 0) == 0);
        if (ev == 0)
            sleep_ms(2);
    }
    CHECK(ev == 1);                                                                /* VIRTIO_GPU_EVENT_DISPLAY */
    CHECK((mmio_r(R_INT_STATUS) & 2u) != 0);                                       /* the config-change interrupt bit */
    CHECK(bar_rc(0x15, &gen1, 1, 0) == 0 && (gen1 & 0xff) != gen0);                /* config generation moved */
    mkh(&di.h, VC_DISPLAY_INFO, 0, 0, 0, 0);
    q = vg_post(&di.h, sizeof(di.h), NULL, 0, sizeof(di));
    CHECK(vg_wait(&q, &used, 4000) == 0);
    memcpy(&di, q.resp, sizeof(di));
    CHECK(di.pm[0].enabled == 0 && di.pm[0].w == 64);
    one = 1;
    CHECK(mmio_rc(R_CONFIG + 4, &one, 4, 1) == 0);                                 /* events_clear */
    CHECK(mmio_rc(R_CONFIG, &ev, 4, 0) == 0 && ev == 0);
    s0 = gs();
    CHECK(sc_flush(1, full) == VR_OK);                                             /* unplugged: no hold, no frame presented */
    CHECK(gs().sc_frames == s0.sc_frames);
    CHECK(lkl_dev_gpu_display(1, 80, 60) == 0);
    for (used = 0; used < 200; used++) {
        CHECK(mmio_rc(R_CONFIG, &ev, 4, 0) == 0);
        if (ev != 0)
            break;
        sleep_ms(2);
    }
    CHECK(ev == 1);
    CHECK((mmio_r(R_INT_STATUS) & 2u) != 0);
    mkh(&di.h, VC_DISPLAY_INFO, 0, 0, 0, 0);
    q = vg_post(&di.h, sizeof(di.h), NULL, 0, sizeof(di));
    CHECK(vg_wait(&q, &used, 4000) == 0);
    memcpy(&di, q.resp, sizeof(di));
    CHECK(di.pm[0].enabled == 1 && di.pm[0].w == 80 && di.pm[0].h == 60);         /* the mode follows the new display */
    one = 1;
    CHECK(mmio_rc(R_CONFIG + 4, &one, 4, 1) == 0);
    s0 = gs();
    CHECK(sc_flush(1, full) == VR_OK);                                             /* replugged: frames again, the whole image (every buffer is stale) */
    s1 = gs();
    CHECK(s1.sc_frames == s0.sc_frames + 1 && s1.sc_crc == sc_hash(img, 64 * 48 * 4));
    gpu_down();
    check_baseline("scanout_hotplug");
}

/* Hostile and malformed 2D requests: nothing crashes, nothing leaks, errors are answered. */
static void test_scanout_hostile(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct srect full = { 0, 0, 64, 48 };
    u8 *img;
    u32 i;

    gc.sc_w = 64; gc.sc_h = 48; gc.sc_hz = 100;
    srv_reset();
    CHECK(gpu_up(&gc) == 0);
    img = ram_alloc(64 * 48 * 4, 4096);
    CHECK(sc_create(1, SF_XRGB, 64, 48) == VR_OK);
    {   /* backing entries outside LKL RAM, zero length, too many */
        struct { struct vh hd; u32 id, n; } c;
        struct { u64 addr; u32 len, pad; } e[2];

        mkh(&c.hd, VC_ATTACH_BACKING, 0, 0, 0, 0);
        c.id = 1; c.n = 1;
        e[0].addr = 0x1000; e[0].len = 4096; e[0].pad = 0;
        CHECK(vg_sync(&c, sizeof(c), e, 16, NULL, NULL) == VR_BAD_PARAM);
        e[0].addr = (u64)(unsigned long)img; e[0].len = 0;
        CHECK(vg_sync(&c, sizeof(c), e, 16, NULL, NULL) == VR_BAD_PARAM);
        e[0].len = 4096;
        e[1].addr = (u64)(unsigned long)img + 4096; e[1].len = 4096; e[1].pad = 0;
        c.n = 2;
        CHECK(vg_sync(&c, sizeof(c), e, 16, NULL, NULL) == VR_BAD_PARAM);          /* the request is shorter than its entry count */
        c.n = 0;
        CHECK(vg_sync(&c, sizeof(c), e, 32, NULL, NULL) == VR_BAD_PARAM);
        c.n = 0xffffffffu;
        CHECK(vg_sync(&c, sizeof(c), e, 32, NULL, NULL) == VR_BAD_PARAM);
        c.n = 2;
        CHECK(vg_sync(&c, sizeof(c), e, 32, NULL, NULL) == VR_OK);                 /* a short backing (8 KiB of 12 KiB) is accepted ... */
    }
    CHECK(sc_xfer(1, full, 0) == VR_BAD_PARAM);                                    /* ... but a transfer beyond it is not */
    CHECK(sc_set_scanout(0, 1, full) == VR_OK);
    CHECK(sc_flush(1, full) == VR_OK);                                             /* a frame is still presented (the missing rows stay as they are) */
    {
        struct srect zero = { 0, 0, 0, 4 }, off = { 60, 40, 8, 8 };

        CHECK(sc_flush(1, zero) == VR_BAD_PARAM && sc_flush(1, off) == VR_BAD_PARAM);
        CHECK(sc_set_scanout(0, 1, zero) == VR_BAD_PARAM);
    }
    CHECK(sc_flush(5, full) == VR_BAD_RES);
    for (i = 0; i < 2000; i++) {                                                   /* resource churn: the table does not fill up */
        CHECK(sc_create(100 + (i & 7), SF_ARGB, 8, 8) == VR_OK);
        CHECK(c_simple(VC_UNREF, 0, 100 + (i & 7), 0) == VR_OK);
        if (g_fail)
            break;
    }
    CHECK(c_simple(VC_UNREF, 0, 1, 0) == VR_OK);                                   /* unref of the bound resource unbinds */
    CHECK(sc_flush(1, full) == VR_BAD_RES);
    gpu_down();
    check_baseline("scanout_hostile");
}

/* Without a scanout the 2D commands stay refused and nothing changed for the 3D side. */
static void test_scanout_off(void)
{
    struct srect full = { 0, 0, 64, 48 };
    u32 cfgw;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(mmio_rc(R_CONFIG + 8, &cfgw, 4, 0) == 0 && cfgw == 0);
    CHECK(sc_create(1, SF_XRGB, 64, 48) == VR_UNSPEC && sc_flush(1, full) == VR_UNSPEC && sc_set_scanout(0, 1, full) == VR_UNSPEC);
    CHECK(sc_cursor(VC_UPDATE_CURSOR, 0, 0, 0, 1, 0, 0));
    CHECK(lkl_dev_gpu_display(0, 0, 0) == LKL_EINVAL);
    gpu_down();
    check_baseline("scanout_off");
}

/* The presenter accepted a frame but never supplied its callback. Both the
 * committed flip and its queued successor must echo their fences with errors
 * within the advertised frame deadline; a late callback cannot signal the
 * successor or poison the next successful presentation. */
static void test_scanout_frame_timeout(void)
{
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = { 0, 0, 64, 48 };
    struct vreq first, queued, stalled, next;
    struct vh h;
    u8 *img;
    long long start, answered;

    srv_reset();
    gc.sc_w = 64; gc.sc_h = 48; gc.sc_hz = 50;
    CHECK(gpu_up(&gc) == 0);
    img = ram_alloc(64 * 48 * 4, 4096);
    sc_pixels(img, 64, full, 7);
    CHECK(sc_create(1, SF_XRGB, 64, 48) == VR_OK);
    CHECK(sc_attach(1, img, 64 * 48 * 4, NULL, 0) == VR_OK);
    CHECK(sc_set_scanout(0, 1, full) == VR_OK);
    __atomic_store_n(&gpu_test_frame_swallow, 1, __ATOMIC_RELAXED);
    start = now_ns();
    first = sc_flush_post(1, full, VF_FENCE | VF_RING, 101);
    queued = sc_flush_post(1, full, VF_FENCE | VF_RING, 102);
    sleep_ms(30);
    CHECK(!vq_done(0, first.head) && !vq_done(0, queued.head));
    CHECK(sc_wait(&first, &h, &answered, 1000) == VR_UNSPEC);
    CHECK((h.flags & (VF_FENCE | VF_RING)) == (VF_FENCE | VF_RING) && h.fence == 101);
    CHECK(answered - start >= 90ll * 1000000ll && answered - start < 1000ll * 1000000ll);
    CHECK(sc_wait(&queued, &h, NULL, 1000) == VR_UNSPEC);
    CHECK((h.flags & (VF_FENCE | VF_RING)) == (VF_FENCE | VF_RING) && h.fence == 102);
    CHECK(gs().fences_pending == 0 && gs().sc_frames == 1);
    /* Still swallow callbacks: recovery must attempt another presentation
     * rather than timing out queued flips forever behind the old infl_idx. */
    stalled = sc_flush_post(1, full, VF_FENCE | VF_RING, 103);
    CHECK(sc_wait(&stalled, &h, NULL, 1000) == VR_UNSPEC && h.fence == 103);
    CHECK(gs().sc_frames >= 2);
    __atomic_store_n(&gpu_test_frame_swallow, 0, __ATOMIC_RELAXED);
    next = sc_flush_post(1, full, VF_FENCE | VF_RING, 104);
    CHECK(sc_wait(&next, &h, NULL, 1000) == VR_OK);
    CHECK((h.flags & (VF_FENCE | VF_RING)) == (VF_FENCE | VF_RING) && h.fence == 104);
    CHECK(c_simple(VC_UNREF, 0, 1, 0) == VR_OK);
    gpu_down();
    check_baseline("scanout_frame_timeout");
}

/* ---- SET_SCANOUT_BLOB: a host-3D blob as the scanout (Venus / GBM framebuffers) ------------------------------------------------------------------- */

static u32 sc_set_blob(u32 res, struct srect r, u32 w, u32 h, u32 fmt, u32 stride, u32 offset)
{
    struct { struct vh hd; struct srect r; u32 scanout, res, w, h, fmt, pad, strides[4], offsets[4]; } c;

    memset(&c, 0, sizeof(c));
    mkh(&c.hd, 0x010d, 0, 0, 0, 0);
    c.r = r; c.res = res; c.w = w; c.h = h; c.fmt = fmt;
    c.strides[0] = stride;
    c.offsets[0] = offset;
    return vg_sync(&c, sizeof(c), NULL, 0, NULL, NULL);
}

/* what the guest framebuffer holds: the mock server fills every blob with blob_byte(blob_id, offset) */
static u64 blob_frame_hash(u64 blob_id, u32 stride, u32 offset, struct srect r, u32 fw)
{
    u8 *img = malloc((size_t)r.w * r.h * 4);
    u32 x, y, k;
    u64 h;

    (void)fw;
    for (y = 0; y < r.h; y++)
        for (x = 0; x < r.w; x++)
            for (k = 0; k < 4; k++)
                img[((u64)y * r.w + x) * 4 + k] = blob_byte(blob_id, (u64)offset + (u64)(r.y + y) * stride + 4ull * (r.x + x) + k);
    h = sc_hash(img, (u64)r.w * r.h * 4);
    free(img);
    return h;
}

static void test_scanout_blob(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct srect full = { 0, 0, 64, 48 };
    struct lkl_gpu_stats s0;
    u64 id1 = 0x00c0ffee12345678ull;

    gc.flags = LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = 64; gc.sc_h = 48; gc.sc_hz = 100;
    srv_reset();
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    CHECK(c_blob(1, 20, 2, 3, id1, 64 * 48 * 4 + 8192, 0) == VR_OK);
    CHECK(sc_create(1, SF_XRGB, 8, 8) == VR_OK);                                  /* a 2D resource is not a blob */
    /* refused bindings */
    CHECK(sc_set_blob(21, full, 64, 48, 2, 256, 0) == VR_BAD_RES);                /* unknown */
    CHECK(sc_set_blob(1, full, 64, 48, 2, 256, 0) == VR_BAD_RES);                 /* a 2D resource */
    CHECK(sc_set_blob(20, full, 64, 48, 67, 256, 0) == VR_BAD_PARAM);             /* R8G8B8A8: not offered */
    CHECK(sc_set_blob(20, full, 64, 48, 2, 252, 0) == VR_BAD_PARAM);              /* stride below the row */
    CHECK(sc_set_blob(20, full, 64, 48, 2, 258, 0) == VR_BAD_PARAM);              /* unaligned */
    CHECK(sc_set_blob(20, full, 64, 48, 2, 256, 8193 + 4096 * 2) == VR_BAD_PARAM);    /* beyond the object */
    CHECK(sc_set_blob(20, (struct srect){ 0, 0, 65, 48 }, 64, 48, 2, 256, 0) == VR_BAD_PARAM);   /* the rect leaves the framebuffer */
    CHECK(sc_set_blob(20, full, 0, 48, 2, 256, 0) == VR_BAD_PARAM);
    {
        struct { struct vh hd; struct srect r; u32 scanout, res, w, h, fmt, pad, strides[4], offsets[4]; } c;

        memset(&c, 0, sizeof(c));
        mkh(&c.hd, 0x010d, 0, 0, 0, 0);
        c.r = full; c.scanout = 1; c.res = 20; c.w = 64; c.h = 48; c.fmt = 2; c.strides[0] = 256;
        CHECK(vg_sync(&c, sizeof(c), NULL, 0, NULL, NULL) == VR_BAD_SCANOUT);
    }
    s0 = gs();
    CHECK(s0.sc_blob_binds == 0);
    /* This server does not offer scanout exports. A validated blob bind must
     * fail rather than reverting to CPU copying or reporting a shown frame. */
    CHECK(sc_set_blob(20, full, 64, 48, 2, 256, 0) == VR_UNSPEC);
    CHECK(gs().sc_blob_binds == s0.sc_blob_binds && gs().sc_frames == s0.sc_frames);
    CHECK(gs().sc_copy_bytes == s0.sc_copy_bytes);
    CHECK(sc_flush(20, full) == VR_OK);                                          /* no bound image */
    CHECK(sc_flush(99, full) == VR_BAD_RES);
    CHECK(c_simple(VC_UNREF, 0, 20, 0) == VR_OK);
    CHECK(c_simple(VC_UNREF, 0, 1, 0) == VR_OK);
    CHECK(gs().fences_pending == 0);
    gpu_down();
    check_baseline("scanout_blob");
}

/* ---- VIRTIO_GPU_F_EDID (docs/PS5_GPU_EDID.md) -------------------------------------------------------------------------------------------------------------- */

#define VR_EDID 0x1104
static u32 edid_fetch(u32 scanout, u8 edid[128], u32 *size)
{
    struct { struct vh h; u32 scanout, pad; } rq;
    struct vreq q;
    u32 used = 0;

    mkh(&rq.h, VC_EDID, 0, 0, 0, 0);
    rq.scanout = scanout;
    rq.pad = 0;
    q = vg_post(&rq, sizeof(rq), NULL, 0, 24 + 8 + 1024);
    if (vg_wait(&q, &used, 4000) != 0)
        return 0;
    if (resp_type(&q) == VR_EDID) {
        CHECK(used == 24 + 8 + 1024);
        memcpy(size, q.resp + 24, 4);
        memcpy(edid, q.resp + 32, 128);
    }
    return resp_type(&q);
}

static u32 dev_features_lo(void)
{
    mmio_w(R_DEV_FEATURES_SEL, 0);
    return mmio_r(R_DEV_FEATURES);
}

static int edid_ok(const u8 *e, u32 w, u32 h)
{
    u32 i, sum = 0;

    for (i = 0; i < 128; i++)
        sum += e[i];
    return (sum & 255u) == 0 && e[0] == 0 && e[1] == 0xff && e[7] == 0 && e[18] == 1 && e[19] == 4 &&
           (u32)(e[56] | (e[58] >> 4) << 8) == w && (u32)(e[59] | (e[61] >> 4) << 8) == h &&      /* the first detailed timing = the preferred mode */
           (e[24] & 2u) != 0 && e[108 + 3] == 0xfc && memcmp(&e[108 + 5], "InnerOS\n     ", 13) == 0;
}

static void test_edid(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct { struct vh h; u32 scanout, pad; } rq;
    u8 e[128];
    u32 size = 0, ev, i;

    /* no scanout: no feature, the legacy answer */
    gpu_edid_enable = 1;                                                              /* whatever the build's default: this test runs both values */
    srv_reset();
    CHECK(gpu_up(&gc) == 0);
    CHECK((dev_features_lo() >> 1 & 1u) == 0);
    CHECK(edid_fetch(0, e, &size) == VR_UNSPEC);
    gpu_down();
    check_baseline("edid-none");
    /* a scanout: the feature is offered and GET_EDID describes the current mode */
    gc.sc_w = 1920; gc.sc_h = 1080; gc.sc_hz = 5;
    srv_reset();
    CHECK(gpu_up(&gc) == 0);
    CHECK((dev_features_lo() >> 1 & 1u) == 1);
    CHECK(edid_fetch(0, e, &size) == VR_EDID && size == 256 && edid_ok(e, 1920, 1080));     /* our own identity: base block + extension */
    CHECK(edid_fetch(1, e, &size) == VR_BAD_PARAM);                                 /* only scanout 0 exists */
    mkh(&rq.h, VC_EDID, 0, 0, 0, 0);
    CHECK(vg_sync(&rq.h, sizeof(rq.h), NULL, 0, NULL, NULL) == VR_BAD_PARAM);       /* a header only */
    /* a mode change: the DISPLAY event, then the EDID of the new mode (a fresh read, the preferred timing follows) */
    CHECK(mmio_rc(R_CONFIG, &ev, 4, 0) == 0);
    ev = 1;
    CHECK(mmio_rc(R_CONFIG + 4, &ev, 4, 1) == 0);                                   /* events_clear */
    CHECK(lkl_dev_gpu_display(1, 1280, 720) == 0);
    for (i = 0, ev = 0; i < 200 && ev == 0; i++) {
        CHECK(mmio_rc(R_CONFIG, &ev, 4, 0) == 0);
        if (ev == 0)
            sleep_ms(2);
    }
    CHECK(ev == 1);
    CHECK(edid_fetch(0, e, &size) == VR_EDID && edid_ok(e, 1280, 720));
    CHECK(lkl_dev_gpu_display(1, 3840, 2160) == 0);
    for (i = 0; i < 200; i++) {
        if (edid_fetch(0, e, &size) == VR_EDID && edid_ok(e, 3840, 2160))
            break;
        sleep_ms(5);
    }
    CHECK(i < 200);
    gpu_down();
    check_baseline("edid-scanout");
    /* the legacy device (the FreeBSD value): no feature even with a scanout, GET_EDID is ERR_UNSPEC */
    gpu_edid_enable = 0;
    srv_reset();
    CHECK(gpu_up(&gc) == 0);
    CHECK((dev_features_lo() >> 1 & 1u) == 0);
    CHECK(edid_fetch(0, e, &size) == VR_UNSPEC);
    gpu_down();
    gpu_edid_enable = LKL_GPU_EDID;
    check_baseline("edid-off");
}
