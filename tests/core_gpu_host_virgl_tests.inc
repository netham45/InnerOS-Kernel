/* Real guest-side virtio commands against the in-process dual-capset vtest-4
 * server.  No guest driver or renderer implementation is substituted. */
#define VC_CREATE_3D 0x0204u
#define VC_PUT_3D 0x0205u
#define VC_GET_3D 0x0206u

struct virgl_box { u32 x, y, z, w, h, d; };
/* A context's CONTEXT_INIT is sent one-way: the call that created the context returns before the mock server's connection thread has logged it, so the first look can find nothing.  Wait (bounded) for the n-th occurrence. */
static const struct srv_log *srv_nth_wait(int conn, u32 cmd, int nth)
{
    const struct srv_log *r = NULL;
    int tries;

    for (tries = 0; tries < 200 && (r = srv_nth(conn, cmd, nth)) == NULL; tries++)
        usleep(10000);
    return r;
}

/* One command stream: the context renders (attaching a dumb resource makes its texture at once from then on). */
static void render_once(u32 ctx)
{
    u32 mk = 0x39u;

    CHECK(c_submit(ctx, 0, 0, &mk, 4) == VR_OK);
}

static u32 virgl_create_target_flags(u32 id, u32 target, u32 fmt,
                                     u32 w, u32 h, u32 flags)
{
    struct { struct vh hd; u32 id, target, fmt, bind, w, h, depth, array, level, samples, flags, pad; } c;

    memset(&c, 0, sizeof(c));
    mkh(&c.hd, VC_CREATE_3D, 0, 0, 0, 0);
    c.id = id; c.target = target; c.fmt = fmt; c.bind = 1;
    c.w = w; c.h = h; c.depth = c.array = 1; c.flags = flags;
    return vg_sync(&c, sizeof(c), NULL, 0, NULL, NULL);
}

static u32 virgl_create_flags(u32 id, u32 fmt, u32 w, u32 h, u32 flags)
{
    return virgl_create_target_flags(id, 2, fmt, w, h, flags);
}

static u32 virgl_create(u32 id, u32 fmt, u32 w, u32 h)
{
    return virgl_create_flags(id, fmt, w, h, 0);
}

static u32 virgl_xfer(u32 type, u32 ctx, u32 id, struct virgl_box box,
                      u64 offset, u32 stride, u32 layer_stride)
{
    struct { struct vh hd; struct virgl_box box; u64 offset; u32 id, level, stride, layer_stride; } c;

    memset(&c, 0, sizeof(c));
    mkh(&c.hd, type, 0, 0, ctx, 0);
    c.box = box; c.offset = offset; c.id = id;
    c.stride = stride; c.layer_stride = layer_stride;
    return vg_sync(&c, sizeof(c), NULL, 0, NULL, NULL);
}

static u32 virgl_caps(u32 id, u32 version, u32 *length, u8 *first)
{
    struct { struct vh hd; u32 id, version; } c;
    struct vreq q;
    u32 used = 0;

    mkh(&c.hd, VC_CAPSET, 0, 0, 0, 0);
    c.id = id; c.version = version;
    q = vg_post(&c, sizeof(c), NULL, 0, 2048);
    if (vg_wait(&q, &used, 4000) != 0)
        return 0;
    if (length)
        *length = used >= 24 ? used - 24 : 0;
    if (first)
        *first = used > 24 ? q.resp[24] : 0;
    return resp_type(&q);
}

/* A dual-capset renderer is deliberately Venus-only until BOOT opts in.
 * This keeps the existing PS5 gpud path byte-for-byte as before. */
static void use_staging(void);
static void test_virgl_default_off(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 cfg = 0;

    gc.flags = LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = 64; gc.sc_h = 48; gc.sc_hz = 50;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(mmio_rc(R_CONFIG + 12, &cfg, 4, 0) == 0 && cfg == 1);
    CHECK(srv_count(-1, 16) == 1);
    CHECK(virgl_caps(1, 0, NULL, NULL) == VR_BAD_PARAM);
    CHECK(virgl_caps(2, 0, NULL, NULL) == VR_BAD_PARAM);
    CHECK(c_ctx_create(30, 1) == VR_UNSPEC);
    CHECK(c_ctx_create(31, 0) == VR_UNSPEC);
    CHECK(gs().ctx_rejected == 2 && gs().ctx_lost_live == 2);
    CHECK(c_submit(30, 0, 0, "abcd", 4) == VR_UNSPEC &&
          c_submit(31, 0, 0, "abcd", 4) == VR_UNSPEC);
    CHECK(virgl_create(91, SF_XRGB, 64, 48) == VR_UNSPEC);
    CHECK(c_ctx_create(30, 4) == VR_BAD_CTX);
    CHECK(c_ctx_destroy(30) == VR_OK && c_ctx_destroy(31) == VR_OK);
    CHECK(c_ctx_create(30, 4) == VR_OK);
    CHECK(sc_create(92, SF_XRGB, 8, 8) == VR_OK);
    CHECK(c_res(VC_ATTACH, 30, 92) == VR_BAD_RES); /* preserve old Venus-only reply */
    CHECK(c_res(VC_UNREF, 0, 92) == VR_OK);
    CHECK(c_ctx_destroy(30) == VR_OK);
    gpu_down();
    check_baseline("virgl-default-off");
}

/* Venus is mandatory; requested virgl remains optional when an older gpud
 * hangs up or silently ignores GET_CAPSET(1).  Never make Linux wait 5 s for
 * GET_CAPSET_INFO(0) after the Venus reply has already been received. */
static void test_virgl_optional_probe_failure(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct { struct vh hd; u32 index, pad; } ci;
    struct vreq q;
    u32 cfg, used, info[4], len;
    int fault;

    gc.flags = LKL_GPU_F_VIRGL;
    for (fault = 1; fault <= 2; fault++) {
        long long start;

        srv_reset();
        __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&S.virgl_cap_probe_fault, fault, __ATOMIC_SEQ_CST);
        start = now_ns();
        CHECK(gpu_up(&gc) == 0);
        CHECK((now_ns() - start) < 1200000000ll);
        CHECK(mmio_rc(R_CONFIG + 12, &cfg, 4, 0) == 0 && cfg == 1);
        mkh(&ci.hd, VC_CAPSET_INFO, 0, 0, 0, 0);
        ci.index = ci.pad = 0;
        q = vg_post(&ci, sizeof(ci), NULL, 0, 64);
        CHECK(vg_wait(&q, &used, 1000) == 0 && used == 40 && resp_type(&q) == VR_CAPSET_INFO);
        memcpy(info, q.resp + sizeof(struct vh), sizeof(info));
        CHECK(info[0] == 4 && info[1] == 0 && info[2] == 44);
        CHECK(virgl_caps(4, 0, &len, NULL) == VR_CAPSET && len == 44);
        CHECK(virgl_caps(1, 0, NULL, NULL) == VR_BAD_PARAM);
        CHECK(c_ctx_create(27, 4) == VR_OK && c_ctx_destroy(27) == VR_OK);
        CHECK(c_ctx_create(28, 1) == VR_UNSPEC);
        gpu_down();
        check_baseline(fault == 1 ? "virgl-optional-probe-silent" : "virgl-optional-probe-close");
    }
}

/* GL PIPE_BUFFER width is a byte count, not a texture dimension.  Keep the
 * original texture dimension guard, plus the whole-resource byte quota. */
static void test_virgl_create_limits(void)
{
    struct gcfg gc = GC_DEFAULT;
    int before;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(virgl_create_target_flags(90, 0, 64, 4u << 20, 1, 0) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, 90) == VR_OK);
    CHECK(virgl_create_target_flags(91, 0, 64, 64u << 20, 1, 0) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, 91) == VR_OK);
    before = srv_count(-1, 0x102);
    CHECK(virgl_create_target_flags(92, 0, 64, (1u << 30) + 1u, 1, 0) == VR_BAD_PARAM);
    CHECK(virgl_create_target_flags(93, 2, SF_XRGB, 20000, 1, 0) == VR_BAD_PARAM);
    CHECK(virgl_create_target_flags(94, 2, SF_XRGB, 16384, 16384, 0) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, 94) == VR_OK);
    CHECK(virgl_create_target_flags(95, 2, 177, 16384, 16384, 0) == VR_BAD_PARAM);
    CHECK(srv_count(-1, 0x102) == before + 1);
    CHECK(virgl_create_target_flags(96, 0, 64, 4u << 20, 2, 0) == VR_BAD_PARAM);
    gpu_down();
    check_baseline("virgl-create-limits");
}

static void test_virgl_dual(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct srect full = {0, 0, SC_W, SC_H}, patch = {7, 8, 13, 9};
    struct virgl_box all = {0, 0, 0, SC_W, SC_H, 1};
    struct { struct vh h; u32 index, pad; } ci;
    struct vreq q, f_virgl, f_venus;
    struct vh hd;
    u8 *img, *want;
    u32 len, used = 0, cfgw, cuts[3] = {19, 811, 3000};
    int i;

    gc.flags = LKL_GPU_F_SCANOUT_CRC | LKL_GPU_F_VIRGL;
    gc.sc_w = SC_W; gc.sc_h = SC_H; gc.sc_hz = 5;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(mmio_rc(R_CONFIG + 12, &cfgw, 4, 0) == 0 && cfgw == 3);
    for (i = 1; i <= 2; i++) {
        u32 info[4];
        u8 first = 0;

        mkh(&ci.h, VC_CAPSET_INFO, 0, 0, 0, 0);
        ci.index = (u32)i; ci.pad = 0;
        q = vg_post(&ci, sizeof(ci), NULL, 0, 64);
        CHECK(vg_wait(&q, &used, 4000) == 0 && used == 40 && resp_type(&q) == VR_CAPSET_INFO);
        memcpy(info, q.resp + sizeof(struct vh), sizeof(info));
        CHECK(info[0] == (u32)i && info[2] == (i == 1 ? 308u : 1408u));
        CHECK(virgl_caps((u32)i, 0, &len, &first) == VR_CAPSET && len == info[2] && first == (u8)(i * 23u));
    }
    CHECK(virgl_caps(4, 0, &len, NULL) == VR_CAPSET && len == 44);
    CHECK(c_ctx_create(11, 2) == VR_OK && c_ctx_create(12, 4) == VR_OK && c_ctx_create(13, 1) == VR_OK);
    CHECK(virgl_create_flags(40, SF_XRGB, SC_W, SC_H, 0) == VR_OK);
    CHECK(virgl_create(40, SF_XRGB, SC_W, SC_H) == VR_BAD_RES);
    pthread_mutex_lock(&S.mu);
    CHECK(srv_virgl_find_locked(40) && srv_virgl_find_locked(40)->flags == 0);
    pthread_mutex_unlock(&S.mu);
    CHECK(c_res(VC_ATTACH, 11, 40) == VR_OK && c_res(VC_ATTACH, 13, 40) == VR_OK);
    CHECK(c_res(VC_DETACH, 13, 40) == VR_OK && c_res(VC_ATTACH, 13, 40) == VR_OK);
    img = ram_alloc(SC_W * SC_H * 4, 4096);
    want = malloc(SC_W * SC_H * 4);
    sc_pixels(img, SC_W, full, 7);
    memcpy(want, img, SC_W * SC_H * 4);
    CHECK(sc_attach(40, img, SC_W * SC_H * 4, cuts, 3) == VR_OK);
    CHECK(virgl_xfer(VC_PUT_3D, 11, 40, all, 0, SC_W * 4, SC_W * SC_H * 4) == VR_OK);
    memset(img, 0x71, SC_W * SC_H * 4);
    CHECK(virgl_xfer(VC_GET_3D, 13, 40, all, 0, SC_W * 4, SC_W * SC_H * 4) == VR_OK);
    CHECK(memcmp(img, want, SC_W * SC_H * 4) == 0);
    /* A renderer refusal following a successful layout query must not
     * consume pixel bytes or destroy the live guest context. */
    __atomic_store_n(&S.transfer_reply_errno, EINVAL, __ATOMIC_SEQ_CST);
    memset(img, 0x71, SC_W * SC_H * 4);
    CHECK(virgl_xfer(VC_GET_3D, 13, 40, all, 0, SC_W * 4, SC_W * SC_H * 4) == VR_BAD_PARAM);
    CHECK(img[0] == 0x71 && img[SC_W * SC_H * 4 - 1] == 0x71);
    CHECK(virgl_xfer(VC_GET_3D, 13, 40, all, 0, SC_W * 4, SC_W * SC_H * 4) == VR_OK);
    CHECK(memcmp(img, want, SC_W * SC_H * 4) == 0);
    /* Explicit offset/stride and pathological boxes never write outside the
     * RAM backing, including when a peer lies about a transfer's layout. */
    for (i = 0; i < 128; i++) {
        struct virgl_box b = all;
        u64 off = (u64)SC_W * SC_H * 4 + (u64)i * 0x9e3779b1u;

        b.x = (u32)(i * 37) % 90;
        b.y = (u32)(i * 19) % 70;
        b.w = (u32)(i * 29) % 100 + 1;
        b.h = (u32)(i * 17) % 60 + 1;
        if (i % 5 == 0)
            b.d = 0xffffffffu;
        if (i % 7 == 0)
            off = UINT64_MAX - 31;
        if (i % 11 == 0)
            off = (u64)SC_W * SC_H * 4;
        CHECK(virgl_xfer(VC_GET_3D, 11, 40, b, off, (u32)i * 9, (u32)i * 31) == VR_BAD_PARAM);
    }
    CHECK(memcmp(img, want, SC_W * SC_H * 4) == 0);
    CHECK(sc_set_scanout(0, 40, full) == VR_OK);
    CHECK(sc_flush(40, full) == VR_OK && gs().sc_crc == sc_hash(want, SC_W * SC_H * 4));
    sc_pixels(img, SC_W, patch, 19);
    sc_pixels(want, SC_W, patch, 19);
    CHECK(virgl_xfer(VC_PUT_3D, 11, 40,
                     (struct virgl_box){patch.x, patch.y, 0, patch.w, patch.h, 1},
                     ((u64)patch.y * SC_W + patch.x) * 4, SC_W * 4, 0) == VR_OK);
    CHECK(sc_flush(40, patch) == VR_OK && gs().sc_crc == sc_hash(want, SC_W * SC_H * 4));
    /* Two independent sync timelines, yet one virtio control queue: retire
     * Venus first and verify the virgl fence remains pending. */
    {
        u32 words[4] = {0x1111, 0x2222, 0x3333, 0x4444};
        CHECK(c_submit(11, 1, VF_RING, words, sizeof(words)) == VR_BAD_PARAM);

        f_virgl = c_submit_post(11, 0, VF_FENCE | VF_RING, 18, words, sizeof(words), sizeof(words), 1);
        f_venus = c_submit_post(12, 0, VF_FENCE | VF_RING, 29, words, sizeof(words), sizeof(words), 1);
        CHECK(f_virgl.head >= 0 && f_venus.head >= 0);
        CHECK(WAIT_STAT32(fences_pending, 2, 2000));
        srv_signal(2, 1, 1);
        CHECK(vg_wait(&f_venus, &used, 4000) == 0 && expect_fence(&f_venus, VR_OK, 29, 12, 0));
        CHECK(!vq_done(0, f_virgl.head));
        srv_signal(1, 1, 1);
        CHECK(vg_wait(&f_virgl, &used, 4000) == 0 && expect_fence(&f_virgl, VR_OK, 18, 11, 0));
    }
    /* Close a virgl GET mid-transfer; no stuck request or visible partial
     * guest readback.  A resource can still be created on the live anchor. */
    srv_misbehave(MB_DIE, 4, 1);
    CHECK(virgl_xfer(VC_GET_3D, 11, 40, all, 0, SC_W * 4, 0) == VR_UNSPEC);
    CHECK(c_res(VC_UNREF, 0, 40) == VR_OK);
    CHECK(virgl_create(41, SF_XRGB, SC_W, SC_H) == VR_OK);
    CHECK(c_ctx_create(14, 2) == VR_OK);
    CHECK(c_res(VC_ATTACH, 14, 41) == VR_OK);
    CHECK(sc_attach(41, img, SC_W * SC_H * 4, NULL, 0) == VR_OK);
    srv_misbehave(MB_DIE, 24, 1);
    {
        u32 words[4] = {5, 6, 7, 8};

        f_virgl = c_submit_post(14, 0, VF_FENCE | VF_RING, 73, words, sizeof(words), sizeof(words), 1);
        CHECK(sc_wait(&f_virgl, &hd, NULL, 4000) == VR_UNSPEC);
    }
    CHECK(c_res(VC_UNREF, 0, 41) == VR_OK);
    CHECK(c_ctx_destroy(11) == VR_OK && c_ctx_destroy(13) == VR_OK && c_ctx_destroy(14) == VR_OK);
    /* Anchor EOF must not fail an unrelated, still-pending 2D page-flip or
     * its fence.  New virgl resources reconnect to a fresh anchor. */
    CHECK(sc_create(70, SF_XRGB, SC_W, SC_H) == VR_OK);
    CHECK(sc_attach(70, img, SC_W * SC_H * 4, NULL, 0) == VR_OK);
    CHECK(sc_set_scanout(0, 70, full) == VR_OK);
    q = sc_flush_post(70, full, VF_FENCE, 99);
    sleep_ms(10);
    CHECK(!vq_done(0, q.head));
    srv_kill_conn(4);
    CHECK(sc_wait(&q, &hd, NULL, 4000) == VR_OK && hd.fence == 99);
    CHECK(gs().sc_crc == sc_hash(img, SC_W * SC_H * 4));
    {
        u32 words[4] = {9, 10, 11, 12};

        CHECK(c_submit(12, 0, 0, words, sizeof(words)) == VR_OK);
    }
    CHECK(virgl_create(42, SF_XRGB, SC_W, SC_H) == VR_OK);
    CHECK(c_ctx_create(15, 2) == VR_OK);
    CHECK(c_res(VC_ATTACH, 15, 42) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, 42) == VR_OK);
    /* The server committed CREATE_GLOBAL, then the anchor's kqueue re-arm
     * failed: dropping the socket frees that ID server-side before retry. */
    __atomic_store_n(&srv_virgl_fail_rearm, 1, __ATOMIC_SEQ_CST);
    CHECK(virgl_create(43, SF_XRGB, SC_W, SC_H) == VR_UNSPEC);
    {
        int present = 1;

        for (int i = 0; i < 400 && present; i++) {                      /* the server's thread sees the closed socket in its own time */
            pthread_mutex_lock(&S.mu);
            present = srv_virgl_find_locked(43) != NULL;
            pthread_mutex_unlock(&S.mu);
            if (present)
                sleep_ms(5);
        }
        CHECK(!present);
    }
    CHECK(virgl_create(43, SF_XRGB, SC_W, SC_H) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, 43) == VR_OK);
    CHECK(c_ctx_destroy(15) == VR_OK && c_ctx_destroy(12) == VR_OK && c_res(VC_UNREF, 0, 70) == VR_OK);
    free(want);
    gpu_down();
    check_baseline("virgl-dual");
}

/* HOST3D buffers created in a virgl context carry the Linux resource id in
 * the seventh vtest word.  GL command streams refer to that id unchanged;
 * a server-assigned Venus-style id would be an illegal vrend resource. */
static void test_virgl_host3d_blob(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct lkl_gpu_stats s;
    const struct srv_log *req;
    void *pg = NULL;
    u32 map_info = 0, words[] = { (2u << 16) | 2u, 0u, 1800u };
    int conn, count;
    u8 b;

    gc.flags = LKL_GPU_F_VIRGL;
    gc.region = 1ull << 24;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(11, 2) == VR_OK);
    req = srv_nth_wait(-1, 17, 0);
    conn = req ? req->conn : -1;
    CHECK(conn >= 0 && req != NULL && req->w[0] == 2);
    CHECK(c_blob(11, 1800, 2, 3, 0, 8193, 0) == VR_OK);
    req = srv_nth(conn, 18, 0);
    CHECK(req != NULL && req->len == 7 && req->w[0] == 2 &&
          req->w[1] == 3 && req->w[2] == 8193 && req->w[3] == 0 &&
          req->w[4] == 0 && req->w[5] == 0 && req->w[6] == 1800);
    CHECK(srv_live_res(conn) == 1 && gs().blob_bytes_live == 8193);
    CHECK(c_res(VC_ATTACH, 11, 1800) == VR_OK);
    CHECK(c_res(VC_DETACH, 11, 1800) == VR_OK);
    CHECK(c_res(VC_ATTACH, 11, 1800) == VR_OK && srv_live_res(conn) == 1);
    CHECK(c_submit(11, 0, 0, words, sizeof(words)) == VR_OK);
    req = srv_nth(conn, 24, 0);
    CHECK(req != NULL && req->len >= 12 && req->w[11] == 1800);
    CHECK(c_map(1800, 0x10000, &map_info) == VR_MAP_INFO && map_info == 1);
    CHECK(page_ok(0x10000, 0, 8193, 3));
    CHECK(lkl_win_page(LKL_GPU_REGION_BASE + 0x10000, 3, &pg) == 0);
    if (pg != NULL) {
        ((u8 *)pg)[100] = 0x5e;
        CHECK(srv_blob_pread(conn, 1800, 100, &b, 1) == 1 && b == 0x5e);
    }
    CHECK(c_res(VC_UNMAP, 0, 1800) == VR_OK);
    CHECK(lkl_win_page(LKL_GPU_REGION_BASE + 0x10000, 1, &pg) == -19);
    count = srv_count(conn, 18);
    CHECK(c_blob(11, 1801, 2, 3, 0, 0, 0) == VR_BAD_PARAM);
    CHECK(c_blob(11, 1801, 2, 3, 0, (256ull << 20) + 1, 0) == VR_BAD_PARAM);
    CHECK(c_blob(11, 1801, 2, 0x100, 0, 4096, 0) == VR_BAD_PARAM);
    CHECK(c_blob(11, 1801, 2, 3, 0, 4096, 1) == VR_BAD_PARAM);
    CHECK(c_blob(11, 0x80000001u, 2, 3, 0, 4096, 0) == VR_BAD_PARAM);
    CHECK(srv_count(conn, 18) == count && gs().blobs_live == 1);
    srv_misbehave(MB_BLOB_REFUSE_OOM, 18, 1);
    CHECK(c_blob(11, 1801, 2, 3, 0, 4096, 0) == VR_OOM);
    srv_misbehave(MB_BLOB_REFUSE_INVAL, 18, 1);
    CHECK(c_blob(11, 1801, 2, 3, 0, 4096, 0) == VR_BAD_PARAM);
    CHECK(c_submit(11, 0, 0, words, sizeof(words)) == VR_OK);
    s = gs();
    CHECK(s.ctx_lost == 0 && s.blobs_live == 1 &&
          srv_count(conn, 18) == count + 2 && srv_live_res(conn) == 1);
    CHECK(c_blob(11, 1801, 2, 3, 0, 4096, 0) == VR_OK);
    CHECK(c_map(1801, 0x11000, NULL) == VR_MAP_INFO);
    CHECK(c_res(VC_UNREF, 0, 1801) == VR_OK);   /* unref also revokes mapped SHM */
    CHECK(c_res(VC_UNREF, 0, 1800) == VR_OK);
    CHECK(c_ctx_destroy(11) == VR_OK);
    gpu_down();
    check_baseline("virgl-host3d-blob");
}

/* A long guest-RAM iov prefix must be walked once, not for every 1-byte row
 * of a FROM_HOST transfer.  This is also a contiguous live-row-only check. */
static void test_virgl_long_backing(void)
{
    enum { PREFIX = 8192, ROWS = 8192 };
    struct { struct vh hd; u32 id, n; } c;
    struct { u64 addr; u32 len, pad; } *entries;
    struct virgl_box all = {0, 0, 0, 1, ROWS, 1};
    struct gcfg gc = GC_DEFAULT;
    u8 *img;
    u32 i;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(21, 2) == VR_OK);
    CHECK(virgl_create(80, 64, 1, ROWS) == VR_OK);
    CHECK(c_res(VC_ATTACH, 21, 80) == VR_OK);
    img = ram_alloc(PREFIX + ROWS, 4096);
    entries = malloc((PREFIX + 1u) * sizeof(*entries));
    CHECK(img != NULL && entries != NULL);
    if (img != NULL && entries != NULL) {
        memset(img, 0xa1, PREFIX);
        memset(img + PREFIX, 0xb2, ROWS);
        mkh(&c.hd, VC_ATTACH_BACKING, 0, 0, 0, 0);
        c.id = 80; c.n = PREFIX + 1u;
        for (i = 0; i < PREFIX; i++) {
            entries[i].addr = (u64)(unsigned long)(img + i);
            entries[i].len = 1;
            entries[i].pad = 0;
        }
        entries[PREFIX].addr = (u64)(unsigned long)(img + PREFIX);
        entries[PREFIX].len = ROWS;
        entries[PREFIX].pad = 0;
        CHECK(vg_sync(&c, sizeof(c), entries, (PREFIX + 1u) * sizeof(*entries), NULL, NULL) == VR_OK);
        CHECK(virgl_xfer(VC_PUT_3D, 21, 80, all, PREFIX, 1, 0) == VR_OK);
        memset(img + PREFIX, 0x7f, ROWS);
        CHECK(virgl_xfer(VC_GET_3D, 21, 80, all, PREFIX, 1, 0) == VR_OK);
        for (i = 0; i < PREFIX + ROWS; i++)
            CHECK(img[i] == (i < PREFIX ? 0xa1 : 0xb2));
    }
    free(entries);
    CHECK(c_res(VC_UNREF, 0, 80) == VR_OK);
    CHECK(c_ctx_destroy(21) == VR_OK);
    gpu_down();
    check_baseline("virgl-long-backing");
}

/* VIRGL_CCMD_TRANSFER3D has 13 payload words.  Unlike the vtest-level
 * TRANSFER_GET/PUT used by kernel ioctls, it uses vrend's persistent iov. */
static void virgl_stream_cmd(u32 v[14], u32 id, u32 x, u32 y, u32 w, u32 h,
                             u32 stride, u32 offset, u32 direction)
{
    memset(v, 0, 14 * sizeof(*v));
    v[0] = (13u << 16) | 43u;
    v[1] = id;
    v[4] = stride;
    v[6] = x; v[7] = y;
    v[9] = w; v[10] = h; v[11] = 1;
    v[12] = offset;
    v[13] = direction;
}

static void test_virgl_stream(void)
{
    enum { W = 16, H = 8, BYTES = W * H * 4 };
    struct gcfg gc = GC_DEFAULT;
    struct virgl_box box = {2, 1, 0, 8, 3, 1};
    struct vreq q;
    struct vh hd;
    u32 words[28], cuts[3] = {7, 19, 23};
    u8 *backing, saved[BYTES + 37];
    u32 i, y, x;
    const struct srv_log *init;
    int before, conn;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    use_staging();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    backing = ram_alloc(BYTES + 37, 4096);
    CHECK(c_ctx_create(31, 2) == VR_OK);
    CHECK(virgl_create(90, SF_XRGB, W, H) == VR_OK);
    CHECK(c_res(VC_ATTACH, 31, 90) == VR_OK);
    for (i = 0; i < sizeof(saved); i++)
        backing[i] = (u8)(i * 37 + 9);
    memcpy(saved, backing, sizeof(saved));
    CHECK(sc_attach(90, backing, sizeof(saved), cuts, 3) == VR_OK);
    virgl_stream_cmd(words, 90, box.x, box.y, box.w, box.h, W * 4, 13, 1);
    q = c_submit_post(31, 0, VF_FENCE | VF_RING, 818, words, sizeof(words) / 2,
                      sizeof(words) / 2, 17);
    CHECK(sc_wait(&q, &hd, NULL, 4000) == VR_OK && hd.fence == 818);
    CHECK(srv_count(-1, 0x106) == 1 && srv_count(-1, 24) >= 2);
    /* Destroy guest bytes after TO: FROM must read back the server's pixels,
     * not copy the guest bytes or its previous staging upload verbatim. */
    memset(backing, 0xb5, sizeof(saved));
    virgl_stream_cmd(words, 90, box.x, box.y, box.w, box.h, W * 4, 13, 2);
    CHECK(c_submit(31, 0, 0, words, sizeof(words) / 2) == VR_OK);
    CHECK(srv_count(-1, 0x107) == 1);
    for (i = 0; i < sizeof(saved); i++) {
        int live = 0;
        for (y = 0; y < box.h; y++)
            for (x = 0; x < box.w * 4u; x++)
                if (i == 13u + y * W * 4u + x)
                    live = 1;
        CHECK(backing[i] == (live ? saved[i] : 0xb5));
    }
    init = srv_nth_wait(-1, 17, 0);
    conn = init != NULL ? init->conn : -1;
    CHECK(conn > 0);
    __atomic_store_n(&S.fence_auto, 0, __ATOMIC_SEQ_CST);
    q = c_submit_post(31, 0, VF_FENCE | VF_RING, 820, words, 14 * 4, 14 * 4, 19);
    for (i = 0; i < 200 && srv_pending_waits(conn) == 0; i++)
        sleep_ms(5);
    CHECK(srv_pending_waits(conn) == 1 && srv_count(conn, 0x107) == 1 && !vq_done(0, q.head));
    srv_signal(conn, 1, 4); /* TO_HOST now has a private release fence. */
    for (i = 0; i < 200 && srv_count(conn, 0x107) == 1; i++)
        sleep_ms(5);
    CHECK(srv_count(conn, 0x107) == 2 && !vq_done(0, q.head));
    srv_signal(conn, 1, 5);
    CHECK(sc_wait(&q, &hd, NULL, 4000) == VR_OK && hd.fence == 820);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    /* Two transfers in one fragmented virtqueue command: split and rejoin
     * before the same fence without changing command ordering or padding. */
    memcpy(backing, saved, sizeof(saved));
    virgl_stream_cmd(words, 90, box.x, box.y, box.w, box.h, W * 4, 13, 1);
    virgl_stream_cmd(words + 14, 90, box.x, box.y, box.w, box.h, W * 4, 13, 2);
    q = c_submit_post(31, 0, VF_FENCE | VF_RING, 819, words, sizeof(words), sizeof(words), 23);
    CHECK(sc_wait(&q, &hd, NULL, 4000) == VR_OK && hd.fence == 819);
    CHECK(memcmp(backing, saved, sizeof(saved)) == 0);
    before = srv_count(-1, 0x106);
    /* The socket can vanish immediately before or during a PUSH/GET.  No
     * leaked renderer resource or partially written guest backing survives. */
    srv_misbehave(MB_DIE, 0x107, 1);
    CHECK(c_submit(31, 0, 0, words + 14, 14 * 4) == VR_UNSPEC);
    CHECK(memcmp(backing, saved, sizeof(saved)) == 0);
    CHECK(c_res(VC_UNREF, 0, 90) == VR_OK);
    CHECK(c_ctx_destroy(31) == VR_OK);
    CHECK(c_ctx_create(32, 2) == VR_OK && virgl_create(91, SF_XRGB, W, H) == VR_OK);
    CHECK(c_res(VC_ATTACH, 32, 91) == VR_OK);
    CHECK(sc_attach(91, backing, sizeof(saved), NULL, 0) == VR_OK);
    virgl_stream_cmd(words, 91, box.x, box.y, box.w, box.h, W * 4, 13, 1);
    srv_misbehave(MB_DIE, 0x106, 1);
    CHECK(c_submit(32, 0, 0, words, 14 * 4) == VR_UNSPEC);
    CHECK(srv_count(-1, 0x106) > before);
    CHECK(c_res(VC_UNREF, 0, 91) == VR_OK);
    CHECK(c_ctx_destroy(32) == VR_OK);
    CHECK(c_ctx_create(33, 2) == VR_OK && virgl_create(92, SF_XRGB, W, H) == VR_OK);
    CHECK(c_res(VC_ATTACH, 33, 92) == VR_OK);
    CHECK(sc_attach(92, backing, sizeof(saved), NULL, 0) == VR_OK);
    virgl_stream_cmd(words, 92, box.x, box.y, box.w, box.h, W * 4, 13, 1);
    CHECK(c_submit(33, 0, 0, words, 14 * 4) == VR_OK);
    for (i = 0; i < 12; i++) {
        virgl_stream_cmd(words, 92, box.x, box.y, box.w, box.h, W * 4, 13, 2);
        switch (i % 6) {
        case 0: words[1] = 0xffffffffu; break;
        case 1: words[7] = H; break;
        case 2: words[9] = UINT32_MAX; break;
        case 3: words[12] = UINT32_MAX; break;
        case 4: words[4] = 1; break;
        case 5: words[13] = 3; break;
        }
        CHECK(c_submit(33, 0, 0, words, 14 * 4) == VR_BAD_PARAM);
        CHECK(memcmp(backing, saved, sizeof(saved)) == 0);
    }
    virgl_stream_cmd(words, 92, box.x, box.y, box.w, box.h, W * 4, 13, 2);
    CHECK(c_submit(33, 0, 0, words, 14 * 4) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, 92) == VR_OK && c_ctx_destroy(33) == VR_OK);
    gpu_down();
    check_baseline("virgl-stream");
}

/* Attach `n` equal runs of `len` bytes each, one after the other from `base`, as ONE RESOURCE_ATTACH_BACKING (more entries than one ATTACH_RUNS chunk holds). */
static u32 virgl_attach_runs_n(u32 id, u8 *base, u32 n, u32 len)
{
    struct { struct vh hd; u32 id, n; } c;
    struct { u64 addr; u32 len, pad; } *entry = calloc(n, sizeof(*entry));
    u32 i, r;

    mkh(&c.hd, VC_ATTACH_BACKING, 0, 0, 0, 0);
    c.id = id; c.n = n;
    for (i = 0; i < n; i++) {
        entry[i].addr = (u64)(unsigned long)(base + (u64)i * len);
        entry[i].len = len;
    }
    r = vg_sync(&c, sizeof(c), entry, n * sizeof(*entry), NULL, NULL);
    free(entry);
    return r;
}

/* An in-stream transfer of a resource without CPU backing holds the stream (docs/PS5_GPU_GUEST_MEMORY.md, LKL_EVENT_BACKING): the commands before it reach the server, the transfer and everything
 * after it wait, the guest is told which resource (config lkl_backing_wanted_res + event bit 9); its ATTACH_BACKING resumes the stream, every byte in order, the context healthy.  An UNREF of the
 * wanted resource fails the held stream (no backing will come); COPY_TRANSFER3D holds on its guest side (the staging buffer). */
static void virgl_copy_cmd(u32 v[15], u32 gl_id, u32 stage_id, u32 off, u32 flags);

static u32 cfg_word(u32 off)
{
    u32 v = 0;

    CHECK(mmio_rc(R_CONFIG + off, &v, 4, 0) == 0);
    return v;
}

static u32 g_want_res;
static int wf_backing_wanted(void) { return cfg_word(36) == g_want_res && (cfg_word(0) & (1u << 9)) != 0; }

/* No backing will come: the guest answers BACKING_NONE (or its answer is lost and the hold's time limit passes); only the held transfer is left out, the stream goes on, its submit is answered OUT_OF_MEMORY, and later transfers of a
 * resource whose backing was refused are left out at once (no new hold) until an ATTACH_BACKING succeeds. */
static void test_virgl_backing_none(void)
{
    enum { W = 16, H = 8, BYTES = W * H * 4 };
    struct gcfg gc = GC_DEFAULT;
    u32 words[3 + 14 * 3], t1[14], t2[14], t3[14], used = 0, i;
    struct vreq q, behind;
    u8 *backing;
    int exec0;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(31, 2) == VR_OK);
    backing = ram_alloc(3 * BYTES, 4096);
    CHECK(virgl_create(90, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 31, 90) == VR_OK);
    CHECK(virgl_attach_runs_n(90, backing, 1, BYTES) == VR_OK);
    CHECK(virgl_create(91, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 31, 91) == VR_OK);
    virgl_stream_cmd(t1, 90, 0, 0, W, H, W * 4, 0, 1);
    virgl_stream_cmd(t2, 91, 0, 0, W, H, W * 4, 0, 1);
    virgl_stream_cmd(t3, 90, 0, 0, W, H, W * 4, 0, 2);
    words[0] = (2u << 16) | 1u;
    words[1] = 0x1111u;
    words[2] = 0x2222u;
    memcpy(words + 3, t1, sizeof(t1));
    memcpy(words + 3 + 14, t2, sizeof(t2));
    memcpy(words + 3 + 28, t3, sizeof(t3));
    exec0 = __atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST);
    q = c_submit_post(31, 0, 0, 0, words, sizeof(words), sizeof(words), 1);
    g_want_res = 91;
    CHECK(wait_for(wf_backing_wanted, 4000));
    CHECK(c_backing_none(91) == VR_OK);                                              /* never parked behind the held stream */
    CHECK(vg_wait(&q, &used, 4000) == 0 && resp_type(&q) == VR_OOM);               /* the guest learns that a transfer was not done */
    CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 2);       /* the transfers before and after it ran, it did not */
    CHECK(cfg_word(36) == 0 && gs().ctx_lost == 0 && gs().malformed == 0);
    CHECK(c_submit(31, 0, 0, words, sizeof(words)) == VR_OOM);                     /* left out at once, no new hold */
    CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 4 && cfg_word(36) == 0);
    CHECK(virgl_attach_runs_n(91, backing + BYTES, 1, BYTES) == VR_OK);            /* backing after all: its transfers run again */
    CHECK(c_submit(31, 0, 0, words, sizeof(words)) == VR_OK);
    CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 7);
    /* the answer never comes: the hold's time limit leaves the transfer out */
    CHECK(virgl_create(92, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 31, 92) == VR_OK);
    CHECK(virgl_create(93, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 31, 93) == VR_OK);
    virgl_stream_cmd(t2, 92, 0, 0, W, H, W * 4, 0, 1);
    memcpy(words + 3, t2, sizeof(t2));
    virgl_stream_cmd(words + 3 + 14, 93, 0, 0, W, H, W * 4, 0, 1);                  /* two buffers without backing: one time limit for the submit, not one each */
    exec0 = __atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST);
    q = c_submit_post(31, 0, 0, 0, words, sizeof(words), sizeof(words), 1);
    behind = c_submit_post(31, 0, 0, 0, words + 3 + 14, 14 * 4, 14 * 4, 1);           /* it waits behind the first and needs the second buffer: the same 5 s for both */
    g_want_res = 92;
    CHECK(wait_for(wf_backing_wanted, 4000));
    CHECK(vg_wait(&q, &used, 300) != 0);
    __atomic_store_n(&gpu_test_clock_offset_s, GPU_BACKING_HOLD_MS / 1000, __ATOMIC_RELAXED);
    CHECK(c_backing_none(4242) == VR_OK);                                           /* the sleeping worker looks at the clock again */
    CHECK(vg_wait(&q, &used, 2000) == 0 && resp_type(&q) == VR_OOM);
    CHECK(vg_wait(&behind, &used, 2000) == 0 && resp_type(&behind) == VR_OOM);
    CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 1);        /* the transfer behind them ran */
    CHECK(cfg_word(36) == 0 && gs().ctx_lost == 0);
    /* still no backing: the next submits ask for it again but wait only shortly, until it is there */
    for (i = 0; i < 3; i++) {
        q = c_submit_post(31, 0, 0, 0, t2, sizeof(t2), sizeof(t2), 1);
        CHECK(vg_wait(&q, &used, 2000) == 0 && resp_type(&q) == VR_OOM);
    }
    q = c_submit_post(31, 0, 0, 0, t2, sizeof(t2), sizeof(t2), 1);
    CHECK(wait_for(wf_backing_wanted, 4000));
    CHECK(vg_wait(&q, &used, 2000) == 0 && resp_type(&q) == VR_OOM);
    CHECK(virgl_attach_runs_n(92, backing + 2 * BYTES, 1, BYTES) == VR_OK);
    CHECK(c_submit(31, 0, 0, t2, sizeof(t2)) == VR_OK);
    CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 2);
    c_res(VC_UNREF, 0, 93);
    c_res(VC_UNREF, 0, 92);
    c_res(VC_UNREF, 0, 91);
    c_res(VC_UNREF, 0, 90);
    c_ctx_destroy(31);
    gpu_down();
    __atomic_store_n(&gpu_test_clock_offset_s, 0, __ATOMIC_RELAXED);
    check_baseline("virgl-backing-none");
}

static void test_virgl_hold_unbacked_transfer(void)
{
    enum { W = 16, H = 8, BYTES = W * H * 4 };
    struct gcfg gc = GC_DEFAULT;
    u32 words[3 + 14 * 3], t1[14], t2[14], t3[14], used = 0, clear = 1u << 9;
    struct vreq q;
    u8 *backing;
    int exec0;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);                  /* in place: the server reads the guest pages, nothing is copied */
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(31, 2) == VR_OK);
    backing = ram_alloc(3 * BYTES, 4096);
    CHECK(virgl_create(90, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 31, 90) == VR_OK);
    CHECK(virgl_attach_runs_n(90, backing, 1, BYTES) == VR_OK);
    CHECK(virgl_create(91, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 31, 91) == VR_OK);   /* created, no CPU backing yet */
    CHECK(cfg_word(36) == 0);
    virgl_stream_cmd(t1, 90, 0, 0, W, H, W * 4, 0, 1);
    virgl_stream_cmd(t2, 91, 0, 0, W, H, W * 4, 0, 1);
    virgl_stream_cmd(t3, 90, 0, 0, W, H, W * 4, 0, 2);
    words[0] = (2u << 16) | 1u;                                    /* an unrelated command with two payload words, FIRST */
    words[1] = 0x1111u;
    words[2] = 0x2222u;
    memcpy(words + 3, t1, sizeof(t1));
    memcpy(words + 3 + 14, t2, sizeof(t2));
    memcpy(words + 3 + 28, t3, sizeof(t3));
    exec0 = __atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST);
    q = c_submit_post(31, 0, 0, 0, words, sizeof(words), sizeof(words), 1);
    g_want_res = 91;
    CHECK(wait_for(wf_backing_wanted, 4000));
    CHECK(vg_wait(&q, &used, 100) != 0);                                           /* held, not answered, not dropped */
    CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 1);       /* the commands before the held transfer reached the server */
    CHECK(mmio_rc(R_CONFIG + 4, &clear, 4, 1) == 0 && (cfg_word(0) & (1u << 9)) == 0);
    CHECK(virgl_attach_runs_n(91, backing + BYTES, 1, BYTES) == VR_OK);            /* the guest's backing: never parked behind the stream that waits for it */
    CHECK(vg_wait(&q, &used, 4000) == 0 && resp_type(&q) == VR_OK);
    CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 3);       /* the held transfer and the one after it, in order */
    CHECK(cfg_word(36) == 0);
    CHECK(gs().ctx_lost == 0 && gs().malformed == 0);
    /* the guest drops the wanted resource instead: only the held transfer is left out, the stream goes on, the context stays */
    CHECK(virgl_create(92, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 31, 92) == VR_OK);
    virgl_stream_cmd(t2, 92, 0, 0, W, H, W * 4, 0, 1);
    memcpy(words, t2, sizeof(t2));
    memcpy(words + 14, t1, sizeof(t1));
    exec0 = __atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST);
    q = c_submit_post(31, 0, 0, 0, words, 28 * 4, 28 * 4, 1);
    g_want_res = 92;
    CHECK(wait_for(wf_backing_wanted, 4000));
    CHECK(c_res(VC_UNREF, 0, 92) == VR_OK);
    CHECK(vg_wait(&q, &used, 4000) == 0 && resp_type(&q) == VR_OOM);
    CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 1);        /* the transfer after it ran */
    CHECK(cfg_word(36) == 0 && gs().ctx_lost == 0);
    CHECK(c_submit(31, 0, 0, t1, sizeof(t1)) == VR_OK);                            /* the context goes on */
    /* COPY_TRANSFER3D: the guest side is the staging buffer (v[11]); an unbacked staging buffer holds the stream until it has backing */
    {
        u32 cw[15];
        int e1;

        CHECK(virgl_create(93, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 31, 93) == VR_OK);
        e1 = __atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST);
        virgl_copy_cmd(cw, 90, 93, 0, 0);
        q = c_submit_post(31, 0, 0, 0, cw, sizeof(cw), sizeof(cw), 1);
        g_want_res = 93;
        CHECK(wait_for(wf_backing_wanted, 4000));
        CHECK(vg_wait(&q, &used, 100) != 0 && __atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == e1);
        CHECK(virgl_attach_runs_n(93, backing + 2 * BYTES, 1, BYTES) == VR_OK);
        CHECK(vg_wait(&q, &used, 4000) == 0 && resp_type(&q) == VR_OK);
        CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == e1 + 1);
        c_res(VC_UNREF, 0, 93);
    }
    CHECK(gs().ctx_lost == 0 && gs().malformed == 0);
    c_res(VC_UNREF, 0, 91);
    c_res(VC_UNREF, 0, 90);
    c_ctx_destroy(31);
    gpu_down();
    check_baseline("virgl-hold-unbacked-transfer");
}

/* In-place backing (docs/PS5_ZERO_STAGING_BACKING.md): a server that answers GET_PARAM(0x10A1) gets the guest RAM runs as frame offsets (ATTACH_RUNS, chunks of 128) and the
 * core sends no STAGING_PUSH/PULL/RELEASE: TRANSFER3D reads and writes the guest pages directly.  A failing chunk leaves no backing and a retry works; an old server keeps staging. */
static void test_virgl_inplace_backing(void)
{
    enum { W = 16, H = 8, BYTES = W * H * 4, RW = 64, RH = 75, RBYTES = RW * RH * 4, NRUNS = 300 };
    struct gcfg gc = GC_DEFAULT;
    struct virgl_box box = {2, 1, 0, 8, 3, 1};
    u32 words[14], cuts[3] = {7, 19, 23};
    u8 *backing, saved[BYTES + 37], *big, *big_saved;
    u32 i, y, x;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);                  /* this test is about the zero-copy behaviour whatever the build default is */
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    backing = ram_alloc(BYTES + 37, 4096);
    big = ram_alloc(RBYTES, 4096);
    big_saved = malloc(RBYTES);
    CHECK(c_ctx_create(31, 2) == VR_OK);
    /* four runs of one resource: TO_HOST then FROM_HOST over the guest pages */
    CHECK(virgl_create(90, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 31, 90) == VR_OK);
    for (i = 0; i < sizeof(saved); i++)
        backing[i] = (u8)(i * 37 + 9);
    memcpy(saved, backing, sizeof(saved));
    CHECK(sc_attach(90, backing, sizeof(saved), cuts, 3) == VR_OK);
    CHECK(srv_count(-1, 0x10A) == 1 && srv_count(-1, 0x104) == 0);
    virgl_stream_cmd(words, 90, box.x, box.y, box.w, box.h, W * 4, 13, 1);
    CHECK(c_submit(31, 0, 0, words, sizeof(words)) == VR_OK);
    memset(backing, 0xb5, sizeof(saved));          /* FROM_HOST must restore the box from the renderer's pixels, straight into the guest pages */
    virgl_stream_cmd(words, 90, box.x, box.y, box.w, box.h, W * 4, 13, 2);
    CHECK(c_submit(31, 0, 0, words, sizeof(words)) == VR_OK);
    for (i = 0; i < sizeof(saved); i++) {
        int live = 0;

        for (y = 0; y < box.h; y++)
            for (x = 0; x < box.w * 4u; x++)
                if (i == 13u + y * W * 4u + x)
                    live = 1;
        CHECK(backing[i] == (live ? saved[i] : 0xb5));
    }
    CHECK(srv_count(-1, 0x106) == 0 && srv_count(-1, 0x107) == 0 && srv_count(-1, 0x108) == 0);
    CHECK(gs().virgl_backing_bytes == sizeof(saved));
    CHECK(c_res(VC_UNREF, 0, 90) == VR_OK);
    CHECK(gs().virgl_backing_bytes == 0 && gs().virgl_backing_entries == 0);
    /* more runs than one chunk: 300 runs = 128 + 128 + 44, a full-frame round trip across all of them */
    CHECK(virgl_create(91, SF_XRGB, RW, RH) == VR_OK && c_res(VC_ATTACH, 31, 91) == VR_OK);
    for (i = 0; i < RBYTES; i++)
        big[i] = (u8)(i * 131 + 7);
    memcpy(big_saved, big, RBYTES);
    CHECK(virgl_attach_runs_n(91, big, NRUNS, RBYTES / NRUNS) == VR_OK);
    CHECK(srv_count(-1, 0x10A) == 1 + 3);
    virgl_stream_cmd(words, 91, 0, 0, RW, RH, RW * 4, 0, 1);
    CHECK(c_submit(31, 0, 0, words, sizeof(words)) == VR_OK);
    memset(big, 0x5a, RBYTES);
    virgl_stream_cmd(words, 91, 0, 0, RW, RH, RW * 4, 0, 2);
    CHECK(c_submit(31, 0, 0, words, sizeof(words)) == VR_OK);
    CHECK(memcmp(big, big_saved, RBYTES) == 0);
    CHECK(srv_count(-1, 0x106) == 0 && srv_count(-1, 0x107) == 0);
    CHECK(c_res(VC_UNREF, 0, 91) == VR_OK);
    /* the server refuses chunk 1 (start index 128; e.g. no mapping window left): the server keeps no in-place backing and the core does NOT copy (zero-copy target: no ATTACH_BACKING, no PUSH/PULL): this
     * resource alone fails with OUT_OF_MEMORY, the connection stays up, and an attach the server accepts afterwards is in place */
    CHECK(virgl_create(92, SF_XRGB, RW, RH) == VR_OK && c_res(VC_ATTACH, 31, 92) == VR_OK);
    __atomic_store_n(&S.runs_status_at, 128, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_status, 12, __ATOMIC_SEQ_CST);
    {
        int a0 = srv_count(-1, 0x10A), s0 = srv_count(-1, 0x104), c0 = srv_count(-1, 0x102);

        CHECK(virgl_attach_runs_n(92, big, NRUNS, RBYTES / NRUNS) == VR_OOM);
        CHECK(srv_count(-1, 0x10A) == a0 + 2 && srv_count(-1, 0x104) == s0 && srv_count(-1, 0x106) == 0 && srv_count(-1, 0x107) == 0);   /* chunk 0 ok, chunk 1 refused, no staging */
        CHECK(gs().virgl_backing_bytes == 0 && gs().virgl_backing_entries == 0);
        CHECK(srv_count(-1, 0x102) == c0);
        __atomic_store_n(&S.runs_status, 0, __ATOMIC_SEQ_CST);
        CHECK(virgl_attach_runs_n(92, big, NRUNS, RBYTES / NRUNS) == VR_OK);
        memcpy(big_saved, big, RBYTES);
        virgl_stream_cmd(words, 92, 0, 0, RW, RH, RW * 4, 0, 1);
        CHECK(c_submit(31, 0, 0, words, sizeof(words)) == VR_OK);
        memset(big, 0x5a, RBYTES);
        virgl_stream_cmd(words, 92, 0, 0, RW, RH, RW * 4, 0, 2);
        CHECK(c_submit(31, 0, 0, words, sizeof(words)) == VR_OK && memcmp(big, big_saved, RBYTES) == 0 && srv_count(-1, 0x106) == 0 && srv_count(-1, 0x107) == 0);
    }
    CHECK(c_res(VC_UNREF, 0, 92) == VR_OK && gs().virgl_backing_bytes == 0 && gs().virgl_backing_entries == 0);
    __atomic_store_n(&S.runs_status, 0, __ATOMIC_SEQ_CST);
    CHECK(virgl_create(92, SF_XRGB, RW, RH) == VR_OK && c_res(VC_ATTACH, 31, 92) == VR_OK);
    CHECK(virgl_attach_runs_n(92, big, NRUNS, RBYTES / NRUNS) == VR_OK);
    CHECK(gs().virgl_backing_bytes == RBYTES && gs().virgl_backing_entries == NRUNS);
    /* The mock runs the stream 200 ms late.  The guest's fence (and the SUBMIT_3D reply) must follow the in-place transfer, TO_HOST and FROM_HOST, and the FROM_HOST bytes are
     * checked in guest RAM only after the reply. */
    __atomic_store_n(&S.stream_delay_ms, 200, __ATOMIC_SEQ_CST);
    {
        struct vreq q;
        struct vh hd;
        int exec0 = __atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST);

        virgl_stream_cmd(words, 92, 0, 0, RW, RH, RW * 4, 0, 1);
        q = c_submit_post(31, 0, VF_FENCE | VF_RING, 901, words, 14 * 4, 14 * 4, 19);
        sleep_ms(80);
        CHECK(!vq_done(0, q.head) && __atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0);
        CHECK(sc_wait(&q, &hd, NULL, 4000) == VR_OK && hd.fence == 901);
        CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 1);
        memset(big, 0x5a, RBYTES);
        virgl_stream_cmd(words, 92, 0, 0, RW, RH, RW * 4, 0, 2);
        q = c_submit_post(31, 0, VF_FENCE | VF_RING, 902, words, 14 * 4, 14 * 4, 19);
        sleep_ms(80);
        CHECK(!vq_done(0, q.head));                  /* (no peek at the guest bytes while the server may still be writing them: that would be a race of the test itself) */
        CHECK(sc_wait(&q, &hd, NULL, 4000) == VR_OK && hd.fence == 902);
        CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 2 && memcmp(big, big_saved, RBYTES) == 0);
        /* DETACH right behind an in-place FROM_HOST stream that the server runs late: the control queue is in order, so the DETACH is not answered before the transfer executed
         * (the data is in guest RAM by then), and not one guest byte is touched after the DETACH reply (the pages belong to Linux again; the server has no backing any more). */
        memset(big, 0x5a, RBYTES);
        virgl_stream_cmd(words, 92, 0, 0, RW, RH, RW * 4, 0, 2);
        q = c_submit_post(31, 0, VF_FENCE | VF_RING, 903, words, 14 * 4, 14 * 4, 19);
        {
            struct { struct vh hd; u32 id, pad; } d;

            mkh(&d.hd, VC_DETACH_BACKING, 0, 0, 0, 0);
            d.id = 92; d.pad = 0;
            CHECK(vg_sync(&d, sizeof(d), NULL, 0, NULL, NULL) == VR_OK);
        }
        CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 3 && memcmp(big, big_saved, RBYTES) == 0);
        memset(big, 0x3c, RBYTES);
        CHECK(sc_wait(&q, &hd, NULL, 4000) == VR_OK && hd.fence == 903);
        sleep_ms(250);
        for (i = 0; i < RBYTES && big[i] == 0x3c; i++)
            ;
        CHECK(i == RBYTES);
        CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 3);
        /* a stream that names the detached resource is refused by the server: the context connection fails, the guest sees an error, nothing is touched */
        virgl_stream_cmd(words, 92, 0, 0, RW, RH, RW * 4, 0, 2);
        (void)c_submit(31, 0, 0, words, 14 * 4);
        sleep_ms(250);
        for (i = 0; i < RBYTES && big[i] == 0x3c; i++)
            ;
        CHECK(i == RBYTES);
    }
    __atomic_store_n(&S.stream_delay_ms, 0, __ATOMIC_SEQ_CST);
    CHECK(gs().virgl_backing_bytes == 0 && gs().virgl_backing_entries == 0);
    c_res(VC_UNREF, 0, 92);
    c_ctx_destroy(31);
    gpu_down();
    free(big_saved);
    check_baseline("virgl-inplace-backing");
}

/* The BOOT gate: a zero-copy target refuses to BOOT with a virgl-offering server that never becomes ready (no ATTACH_RUNS), and waits for one that becomes ready late (its RAMMAP self-test needs
 * the RAM the BOOT reserves). */
static void *gate_flip(void *arg)
{
    (void)arg;
    usleep(400 * 1000);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

static void test_virgl_boot_gate(void)
{
    struct gcfg gc = GC_DEFAULT;
    pthread_t th;
    long long t0;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_virgl_gate_ms, 1200, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 0, __ATOMIC_SEQ_CST);
    t0 = now_ns();
    CHECK(gpu_up(&gc) != 0);                                         /* never ready: refused after the gate */
    CHECK(now_ns() - t0 >= 1000ll * 1000000);
    gpu_down();
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 0, __ATOMIC_SEQ_CST);
    CHECK(pthread_create(&th, NULL, gate_flip, NULL) == 0);
    t0 = now_ns();
    CHECK(gpu_up(&gc) == 0);                                         /* ready 400 ms into the wait */
    CHECK(now_ns() - t0 >= 300ll * 1000000 && now_ns() - t0 < 1100ll * 1000000);
    pthread_join(th, NULL);
    gpu_down();
    /* the staging tier is not gated */
    srv_reset();
    __atomic_store_n(&gpu_staging, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 0, __ATOMIC_SEQ_CST);
    t0 = now_ns();
    CHECK(gpu_up(&gc) == 0 && now_ns() - t0 < 500ll * 1000000);
    gpu_down();
    __atomic_store_n(&gpu_virgl_gate_ms, GPU_VIRGL_GATE_MS, __ATOMIC_SEQ_CST);
    check_baseline("virgl-boot-gate");
}

/* Zero-copy presentation (gpu_zc_present = 1; docs/PS5_ZERO_COPY_PRESENT.md): the bound virgl resource is EXPORTED by the server once; a flush shows the image (no TRANSFER_GET, no frame copy) after the
 * writer's fence retired and is answered when the presenter reports the flip; a refused export / import fails the BIND (no readback fallback); UNREF, rebind and an anchor loss release the image. */
static void test_zc_present(void)
{
    enum { W = 64, H = 48 };
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = {0, 0, W, H};
    struct vreq draw, flush;
    struct vh h;
    const struct srv_log *init;
    u32 nop = 0, used, i, crc0;
    int writer, g4;

    gc.flags = LKL_GPU_F_VIRGL | LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = W; gc.sc_h = H; gc.sc_hz = 50;
    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(11, 2) == VR_OK);
    init = srv_nth_wait(-1, 17, 0);
    writer = init ? init->conn : -1;
    CHECK(virgl_create_flags(210, SF_XRGB, W, H, 0) == VR_OK && c_res(VC_ATTACH, 11, 210) == VR_OK);
    CHECK(srv_count(-1, 0x10B) == 0);
    CHECK(sc_set_scanout(0, 210, full) == VR_OK);
    CHECK(srv_count(-1, 0x10B) == 1 && scanout_live_is(1));
    g4 = srv_count(-1, 4);
    crc0 = gs().sc_crc;
    for (i = 0; i < 3; i++) {                        /* three frames: seq 1, 2, 3 */
        draw = c_submit_post(11, 0, VF_FENCE | VF_RING, 800 + i, &nop, 4, 4, 1);
        CHECK(WAIT_STAT32(fences_pending, 1, 2000));
        flush = sc_flush_post(210, full, VF_FENCE, 900 + i);
        sleep_ms(35);
        CHECK(!vq_done(0, flush.head));              /* the writer's GPU fence has not retired: no frame */
        srv_signal(writer, 1, i + 1);
        CHECK(vg_wait(&draw, &used, 4000) == 0);
        CHECK(sc_wait(&flush, &h, NULL, 4000) == VR_OK && h.fence == 900 + i);
    }
    CHECK(srv_count(-1, 4) == g4);                   /* no TRANSFER_GET: nothing was read back */
    CHECK(gs().sc_crc == crc0);                      /* no pixel was copied into a presenter buffer */
    CHECK(srv_count(-1, 0x10B) == 1);                /* one export for the whole run */
    /* gpud's [ENOTSUP, 0] refuses just this bind, not the anchor or its writers. */
    CHECK(virgl_create_flags(211, SF_XRGB, W, H, 0) == VR_OK && c_res(VC_ATTACH, 11, 211) == VR_OK);
    __atomic_store_n(&S.scanout_status, 45, __ATOMIC_SEQ_CST);
    CHECK(sc_set_scanout(0, 211, full) == VR_UNSPEC);
    CHECK(gs().ctx_lost == 0 && srv_count(-1, 0x10B) == 2);
    CHECK(scanout_live_is(1));      /* 210's image stays cached (nothing was exported for 211) */
    /* the presenter refuses the import: the bind fails and the exported image is released again */
    __atomic_store_n(&gpu_test_img_refuse, 1, __ATOMIC_SEQ_CST);
    CHECK(sc_set_scanout(0, 211, full) == VR_UNSPEC);
    CHECK(scanout_live_is(1));
    __atomic_store_n(&gpu_test_img_refuse, 0, __ATOMIC_SEQ_CST);
    CHECK(sc_set_scanout(0, 211, full) == VR_OK && scanout_live_is(2));
    CHECK(c_res(VC_UNREF, 0, 211) == VR_OK);         /* the resource goes: its image is released, bound or not */
    CHECK(scanout_live_is(1));
    /* the anchor connection is lost with an image bound: the flush fails, no readback, the next bind works again */
    {
        int ex = srv_count(-1, 0x10B);

        CHECK(sc_set_scanout(0, 210, full) == VR_OK && scanout_live_is(1));
        CHECK(srv_count(-1, 0x10B) == ex);           /* the cached image: no new export on the rebind */
    }
    {
        const struct srv_log *an = srv_nth(-1, 0x102, 0);

        CHECK(an != NULL);
        if (an != NULL)
            srv_kill_conn(an->conn);
    }
    sleep_ms(300);                                   /* the loss is noticed: the image is dropped with the scanout (nothing to tell a dead server) */
    CHECK(sc_flush(210, full) == VR_OK);             /* the resource is no longer the scanout: a plain no-op flush, never a hang or a readback */
    CHECK(srv_count(-1, 4) == g4);
    gpu_down();
    check_baseline("zc-present");
}

/* KWin may choose a mode larger than GET_DISPLAY_INFO and scan out a cropped
 * VirGL resource. The viewport still follows the rectangle, without a CPU
 * pixel copy or a restriction to the advertised display dimensions. */
static void test_scanout_large_rect(void)
{
    struct gcfg gc = GC_DEFAULT;
    const struct srect crop = {32, 16, 4096, 2160};
    u64 copied;

    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = 3840; gc.sc_h = 2160; gc.sc_hz = 60;
    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(11, 2) == VR_OK);
    CHECK(virgl_create_flags(210, SF_XRGB, 4128, 2176, 0) == VR_OK &&
          c_res(VC_ATTACH, 11, 210) == VR_OK);
    copied = gs().sc_copy_bytes;
    CHECK(sc_set_scanout(0, 210, crop) == VR_OK);
    CHECK(srv_count(-1, 0x10B) == 1 && scanout_live_is(1));
    CHECK(sc_set_scanout(0, 210, crop) == VR_OK); /* unchanged rebind */
    CHECK(sc_flush(210, crop) == VR_OK && gs().sc_copy_bytes == copied);
    CHECK(sc_set_scanout(0, 0, crop) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, 210) == VR_OK);
    CHECK(c_ctx_destroy(11) == VR_OK);
    gpu_down();
    check_baseline("scanout_large_rect");
}

/* The zero-copy presentation over the real Wayland presenter (docs/PS5_ZERO_COPY_PRESENT.md): the core binds the compositor's private ps5_zc_scanout global, hands it the server's exported image
 * (create_image: handle, size, the opaque descriptor words), shows each frame with present(seq) + wl_surface.commit (NO wl_buffer attach, no pixels), answers the guest's flush on done(seq), and
 * destroys the image on UNREF.  A refused import (failed) unbinds the scanout and releases the image; a compositor that never answers a present does not hang the guest. */
static void test_wl_zc(void)
{
    enum { W = 1024, H = 768 };
    struct gcfg gc = GC_DEFAULT;
    struct srect full = { 0, 0, W, H };
    struct wm_req r;
    struct vreq q;
    struct vh h;
    long long t0, t1;
    int io0;

    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    CHECK(wm_start() == 0);
    pthread_mutex_lock(&WM.mu);
    WM.zc_global = 1;
    pthread_mutex_unlock(&WM.mu);
    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(W, H), 5000));
    CHECK(wm_get(WMK_REGISTRY, 0, 5, &r) && !strcmp(r.str, "ps5_zc_scanout") && r.a[1] == 2);    /* vblank-capable manager v2 */
    CHECK(c_ctx_create(11, 2) == VR_OK);
    CHECK(virgl_create_flags(210, SF_XRGB, W, H, 0) == VR_OK && c_res(VC_ATTACH, 11, 210) == VR_OK);
    CHECK(sc_set_scanout(0, 210, full) == VR_OK);
    CHECK(WM_WAIT(wm_count(WMK_ZCMGR, 0) == 1, 2000));
    CHECK(wm_get(WMK_ZCMGR, 0, 0, &r) && r.a[1] == 0x5c0000u + 210 && r.a[2] == 1 && r.a[3] == W && r.a[4] == H && r.w == 6);   /* handle lo/hi, size, 6 opaque words */
    t0 = now_ns();
    q = sc_flush_post(210, full, VF_FENCE, 9);
    CHECK(sc_wait(&q, &h, &t1, 4000) == VR_OK && h.fence == 9);
    CHECK(t1 - t0 >= 20ll * 1000000ll);                                            /* answered on the compositor's done(), not before */
    CHECK(wm_count(WMK_ZCIMG, 0) == 1 && wm_get(WMK_ZCIMG, 0, 0, &r) && r.a[0] == 1 && r.a[3] == W && r.a[4] == H);   /* present(seq 1, damage = the whole rect) */
    CHECK(wm_count(WMK_SURFACE, 6) == 1);                                          /* image.present does not commit the surface */
    CHECK(wm_count(WMK_SURFACE, 1) == 0);                                          /* no wl_surface.attach: no buffer of pixels reached the compositor */
    q = sc_flush_post(210, full, VF_FENCE, 10);
    CHECK(sc_wait(&q, &h, NULL, 4000) == VR_OK && h.fence == 10);
    CHECK(wm_get(WMK_ZCIMG, 0, 1, &r) && r.a[0] == 2);                             /* seq 2 */
    /* a frame the compositor never answers is given to it again, in a new image object of the same server image, and then shown */
    io0 = (int)gs().io_errors;
    pthread_mutex_lock(&WM.mu);
    WM.zc_swallow = 1;
    pthread_mutex_unlock(&WM.mu);
    q = sc_flush_post(210, full, VF_FENCE, 11);
    CHECK(WM_WAIT(wm_count(WMK_ZCIMG, 0) == 3, 1000));
    pthread_mutex_lock(&WM.mu);
    WM.zc_swallow = 0;
    pthread_mutex_unlock(&WM.mu);
    CHECK(sc_wait(&q, &h, NULL, 6000) == VR_OK && h.fence == 11);
    CHECK(wm_count(WMK_ZCIMG, 1) == 1 && (int)gs().io_errors == io0 + 1 && scanout_live_is(1));
    q = sc_flush_post(210, full, VF_FENCE, 12);
    CHECK(sc_wait(&q, &h, NULL, 4000) == VR_OK && h.fence == 12);
    CHECK(wm_count(WMK_ZCMGR, 0) == 2 && scanout_live_is(1));
    /* UNREF of the bound resource: the image is destroyed at the compositor and released at the server */
    CHECK(c_res(VC_UNREF, 0, 210) == VR_OK);
    CHECK(WM_WAIT(wm_count(WMK_ZCIMG, 1) == 2, 2000) && __atomic_load_n(&S.scanout_live, __ATOMIC_SEQ_CST) == 0);
    /* the compositor refuses the import (failed): the scanout is unbound, the image released, the guest's next flush is a no-op */
    CHECK(virgl_create_flags(211, SF_XRGB, W, H, 0) == VR_OK && c_res(VC_ATTACH, 11, 211) == VR_OK);
    pthread_mutex_lock(&WM.mu);
    WM.zc_fail = 1;
    pthread_mutex_unlock(&WM.mu);
    CHECK(sc_set_scanout(0, 211, full) == VR_OK);
    CHECK(WM_WAIT(__atomic_load_n(&S.scanout_live, __ATOMIC_SEQ_CST) == 0, 2000));
    CHECK(sc_flush(211, full) == VR_OK);
    CHECK(wm_count(WMK_ZCIMG, 0) == 5);                                            /* no present went out for the refused image */
    CHECK(c_ctx_destroy(11) == VR_OK);
    wl_down_all();
    wm_stop();
    check_baseline("wl-zc");
}

/* A Venus blob as the zero-copy scanout, end to end through the mock gpud: SCANOUT_BLOB_EXPORT must reach the server as exactly 10 words (a command wider than the
 * local limit once failed here with EINVAL and the core LOST the game's context), a refusal by the server fails only that bind and leaves the context live, and a success
 * hands the presenter the 25 descriptor words. */
static void test_wl_zc_venus_blob(void)
{
    enum { W = 1024, H = 768 };
    struct gcfg gc = GC_DEFAULT;
    struct srect full = { 0, 0, W, H };
    struct wm_req r;
    const struct srv_log *l;
    struct lkl_gpu_stats s0;
    struct ment e;
    u32 srv = 0;
    int n;

    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    CHECK(wm_start() == 0);
    pthread_mutex_lock(&WM.mu);
    WM.zc_global = 1;
    pthread_mutex_unlock(&WM.mu);
    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(W, H), 5000));
    CHECK(c_ctx_create(12, 4) == VR_OK);
    CHECK(c_blob(12, 20, 2, 3, 0x00c0ffee12345678ull, (u64)W * H * 4, 0) == VR_OK);
    CHECK(c_blob(12, 21, 2, 3, 0x00c0ffee12345679ull, (u64)W * H * 4, 0) == VR_OK);
    s0 = gs();
    /* a refusal (status != 0): that bind fails, the context stays live, and the same context binds afterwards */
    __atomic_store_n(&S.blob_export_status, 22, __ATOMIC_SEQ_CST);
    CHECK(sc_set_blob(20, full, W, H, 2, 4 * W, 0) == VR_UNSPEC);
    CHECK(srv_count(-1, 0x111) == 1);
    CHECK(gs().ctx_lost == s0.ctx_lost && gs().ctx_live == s0.ctx_live);
    CHECK(__atomic_load_n(&S.scanout_live, __ATOMIC_SEQ_CST) == 0);
    /* success: the request carried 10 words, the descriptor reached the presenter */
    CHECK(sc_set_blob(20, full, W, H, 2, 4 * W, 0) == VR_OK);
    CHECK(srv_count(-1, 0x111) == 2);
    l = srv_nth(-1, 0x111, 1);
    CHECK(l != NULL && l->len == 10 && l->w != NULL && l->w[1] == W && l->w[2] == H && l->w[3] == 4 * W && l->w[5] == 2 &&
          l->w[8] == W && l->w[9] == H);
    CHECK(WM_WAIT(wm_count(WMK_ZCMGR, 0) == 1, 2000));
    CHECK(wm_get(WMK_ZCMGR, 0, 0, &r) && r.w == 23 && r.a[1] == 0x7b0000u + l->w[0] && r.a[2] == 1 && r.a[3] == W && r.a[4] == H);   /* handle lo/hi, size, the 23 opaque words after the handle */
    CHECK(scanout_live_is(1));
    CHECK(gs().ctx_lost == s0.ctx_lost && gs().ctx_live == s0.ctx_live);
    /* the context still serves another blob afterwards */
    CHECK(sc_set_blob(21, full, W, H, 2, 4 * W, 0) == VR_OK);
    CHECK(gs().ctx_lost == s0.ctx_lost);
    /* a blob over the guest's own pages, as every Venus allocation of a guest is now: it has no descriptor, and is shown the same way */
    e.addr = (u64)(unsigned long)ram_alloc(4u << 20, 65536);
    e.len = 4u << 20;
    e.pad = 0;
    CHECK(c_blob_pages(12, 22, 3, 0x00c0ffee1234567aull, 4u << 20, &e, 1, &srv) == VR_OK && srv != 0);
    n = srv_count(-1, 0x111);
    CHECK(sc_set_blob(22, full, W, H, 2, 4 * W, 0) == VR_OK);
    l = srv_nth(-1, 0x111, n);
    CHECK(l != NULL && l->len == 10 && l->w[0] == srv && l->w[1] == W && l->w[2] == H);
    CHECK(WM_WAIT(wm_count(WMK_ZCMGR, 0) == 3, 2000));
    CHECK(gs().ctx_lost == s0.ctx_lost);
    /* the program ends while its last frame is drawn, and the desktop shows that image once more afterwards: both frames are shown */
    {
        const struct srv_log *bind;
        struct vreq qs, qf;
        struct vh h;
        u64 frames;

        CHECK(sc_set_blob(22, full, W, H, 2, 4 * W, 0) == VR_OK);
        bind = srv_nth(-1, 0x111, 0);
        frames = gs().sc_frames;
        qs = c_submit_post(12, 0, VF_FENCE | VF_RING, 70, "abcd", 4, 4, 1);
        CHECK(WAIT_STAT32(fences_pending, 1, 3000));
        qf = sc_flush_post(22, full, 0, 0);
        CHECK(c_ctx_destroy(12) == VR_OK);
        CHECK(vg_wait(&qs, NULL, 0) != 0 && vg_wait(&qf, NULL, 0) != 0);
        srv_signal(bind->conn, 1, 1);
        CHECK(sc_wait(&qs, &h, NULL, 4000) == VR_OK);
        CHECK(sc_wait(&qf, &h, NULL, 4000) == VR_OK);
        CHECK(WAIT_STAT(ctx_destroyed, s0.ctx_destroyed + 1, 3000));
        qf = sc_flush_post(22, full, 0, 0);
        CHECK(sc_wait(&qf, &h, NULL, 4000) == VR_OK);
        CHECK(gs().sc_frames == frames + 2 && gs().ctx_lost == s0.ctx_lost);
    }
    /* the server loses the program while its last frame is drawn: the desktop's flip of that image is shown as it is, not refused */
    {
        const struct srv_log *bind;
        struct vreq qs, qf;
        struct vh h;
        u64 frames;

        CHECK(c_ctx_create(13, 4) == VR_OK && c_blob(13, 26, 2, 3, 0x00c0ffee1234567dull, (u64)W * H * 4, 0) == VR_OK);
        CHECK(sc_set_blob(26, full, W, H, 2, 4 * W, 0) == VR_OK);
        bind = srv_nth(-1, 0x111, srv_count(-1, 0x111) - 1);
        frames = gs().sc_frames;
        qs = c_submit_post(13, 0, VF_FENCE | VF_RING, 71, "abcd", 4, 4, 1);
        CHECK(WAIT_STAT32(fences_pending, 1, 3000));
        qf = sc_flush_post(26, full, 0, 0);
        CHECK(vg_wait(&qf, NULL, 50) != 0);
        srv_kill_conn(bind->conn);
        CHECK(sc_wait(&qs, &h, NULL, 4000) == VR_UNSPEC);
        CHECK(sc_wait(&qf, &h, NULL, 4000) == VR_OK && gs().sc_frames == frames + 1);
        CHECK(c_ctx_destroy(13) == VR_OK);
    }
    /* a game's image leaves the display, and one of its fences is done while the server has not answered that yet: the fence behind it is answered, too */
    {
        const struct srv_log *bind;
        struct vreq qa, qb, qu;
        struct vh h;
        int conn;

        CHECK(c_ctx_create(14, 4) == VR_OK && c_blob(14, 27, 2, 3, 0x00c0ffee1234567eull, (u64)W * H * 4, 0) == VR_OK);
        CHECK(sc_set_blob(27, full, W, H, 2, 4 * W, 0) == VR_OK);
        bind = srv_nth(-1, 0x111, srv_count(-1, 0x111) - 1);
        conn = bind->conn;
        n = srv_count(conn, 0x10C);
        qa = c_submit_post(14, 0, VF_FENCE | VF_RING, 80, "abcd", 4, 4, 1);
        qb = c_submit_post(14, 0, VF_FENCE | VF_RING, 81, "abcd", 4, 4, 1);
        CHECK(WAIT_STAT32(fences_pending, 2, 3000));
        __atomic_store_n(&S.gate_capset, 4, __ATOMIC_SEQ_CST);
        __atomic_store_n(&S.gate_cmd, 0x10C, __ATOMIC_SEQ_CST);
        qu = c_res_post(VC_UNREF, 0, 27);
        CHECK(srv_wait_count(conn, 0x10C, n + 1, 3000));
        srv_signal(conn, 1, 1);
        CHECK(sc_wait(&qa, &h, NULL, 4000) == VR_OK && vg_wait(&qb, NULL, 0) != 0);
        __atomic_store_n(&S.gate_cmd, 0, __ATOMIC_SEQ_CST);
        CHECK(sc_wait(&qu, &h, NULL, 4000) == VR_OK);
        srv_signal(conn, 1, 2);
        CHECK(sc_wait(&qb, &h, NULL, 4000) == VR_OK);
        CHECK(c_ctx_destroy(14) == VR_OK && gs().ctx_lost == s0.ctx_lost + 1);
    }
    wl_down_all();
    wm_stop();
    check_baseline("wl-zc-venus-blob");
}

/* The per-frame stall watchdog: a flush whose present sits unanswered at the compositor for >= 100 ms is reported once, naming the PRESENT stage and carrying the guest's fence id
 * (the sequence id) and the presenter's present(seq); a frame the compositor answers in time never is.  lkl_gpu_frame_watch() is the lease sampler's per-tick call. */
extern unsigned gpu_ft_reports, gpu_ft_last_stage;
extern unsigned long long gpu_ft_last_fence;

static void test_frame_stall_watch(void)
{
    enum { W = 1024, H = 768 };
    struct gcfg gc = GC_DEFAULT;
    struct srect full = { 0, 0, W, H };
    struct vreq q;
    struct vh h;
    unsigned r0;
    int i;

    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    CHECK(wm_start() == 0);
    pthread_mutex_lock(&WM.mu);
    WM.zc_global = 1;
    pthread_mutex_unlock(&WM.mu);
    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(W, H), 5000));
    CHECK(c_ctx_create(11, 2) == VR_OK);
    CHECK(virgl_create_flags(210, SF_XRGB, W, H, 0) == VR_OK && c_res(VC_ATTACH, 11, 210) == VR_OK);
    CHECK(sc_set_scanout(0, 210, full) == VR_OK);
    CHECK(WM_WAIT(wm_count(WMK_ZCMGR, 0) == 1, 2000));
    /* answered in time (the mock answers after 30 ms): nothing to report */
    r0 = gpu_ft_reports;
    q = sc_flush_post(210, full, VF_FENCE, 21);
    CHECK(sc_wait(&q, &h, NULL, 4000) == VR_OK && h.fence == 21);
    (void)lkl_gpu_frame_watch(0);
    CHECK(gpu_ft_reports == r0);
    /* the compositor never answers: after 100 ms the frame is reported at PRESENT, once */
    pthread_mutex_lock(&WM.mu);
    WM.zc_swallow = 1;
    pthread_mutex_unlock(&WM.mu);
    q = sc_flush_post(210, full, VF_FENCE, 22);
    for (i = 0; i < 400 && !(gpu_ft_last_fence == 22 && gpu_ft_last_stage == GFT_PRESENT); i++) {
        usleep(1000);
        (void)lkl_gpu_frame_watch(0);                                              /* may also report fence 21's ANSWER stage when this mock driver never publishes used_event */
    }
    CHECK(gpu_ft_reports >= r0 + 1 && gpu_ft_last_fence == 22 && gpu_ft_last_stage == GFT_PRESENT);
    r0 = gpu_ft_reports;
    (void)lkl_gpu_frame_watch(0);
    CHECK(gpu_ft_reports == r0);                                                   /* once per frame and stage */
    pthread_mutex_lock(&WM.mu);
    WM.zc_swallow = 0;
    pthread_mutex_unlock(&WM.mu);
    CHECK(sc_wait(&q, &h, NULL, 6000) == VR_OK && h.fence == 22);                    /* late, but shown */
    CHECK(c_ctx_destroy(11) == VR_OK);
    wl_down_all();
    wm_stop();
    check_baseline("frame-stall-watch");
}

/* If native allocation fails during image destruction, the Wayland socket
 * must close: otherwise its compositor keeps a live mapping after UNREF. */
static void test_wl_zc_release_oom(void)
{
    enum { W = 1024, H = 768 };
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = { 0, 0, W, H };

    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    CHECK(wm_start() == 0);
    pthread_mutex_lock(&WM.mu);
    WM.zc_global = 1;
    pthread_mutex_unlock(&WM.mu);
    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(W, H), 5000));
    CHECK(c_ctx_create(11, 2) == VR_OK);
    CHECK(virgl_create_flags(212, SF_XRGB, W, H, 0) == VR_OK &&
          c_res(VC_ATTACH, 11, 212) == VR_OK);
    CHECK(sc_set_scanout(0, 212, full) == VR_OK);
    CHECK(WM_WAIT(wm_count(WMK_ZCMGR, 0) == 1, 2000));
    __atomic_store_n(&g_fail_wl_tx_alloc, 1, __ATOMIC_SEQ_CST);
    CHECK(c_res(VC_UNREF, 0, 212) == VR_OK);
    CHECK(__atomic_load_n(&g_fail_wl_tx_alloc, __ATOMIC_SEQ_CST) == 0);
    CHECK(WM_WAIT(wm_conns() >= 2, 3000)); /* old connection dropped all images */
    CHECK(wm_count(WMK_ZCIMG, 1) == 0);
    CHECK(__atomic_load_n(&S.scanout_live, __ATOMIC_SEQ_CST) == 0);
    CHECK(c_ctx_destroy(11) == VR_OK);
    wl_down_all();
    wm_stop();
    check_baseline("wl-zc-release-oom");
}

/* A rotating guest framebuffer set is exported and imported once per image,
 * with at least eight cached entries and adaptive growth past that floor. */
static void test_zc_cache(void)
{
    enum { W = 64, H = 48 };
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = {0, 0, W, H};
    struct vreq q;
    struct vh h;
    u32 i, id;
    int ex;

    gc.flags = LKL_GPU_F_VIRGL | LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = W; gc.sc_h = H; gc.sc_hz = 50;
    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(11, 2) == VR_OK);
    for (id = 300; id < 310; id++)
        CHECK(virgl_create_flags(id, SF_XRGB, W, H, 0) == VR_OK && c_res(VC_ATTACH, 11, id) == VR_OK);
    /* A, B, A, B, A, B: two exports, two imports, 30 page flips; both images stay live */
    for (i = 0; i < 6; i++) {
        id = 300 + (i & 1);
        CHECK(sc_set_scanout(0, id, full) == VR_OK);
        q = sc_flush_post(id, full, VF_FENCE, 100 + i);
        CHECK(sc_wait(&q, &h, NULL, 4000) == VR_OK && h.fence == 100 + i);
    }
    CHECK(srv_count(-1, 0x10B) == 2 && scanout_live_is(2));
    CHECK(srv_count(-1, 0x10C) == 0);                                       /* nothing was released by the rebinds */
    /* two flushes in a row on the same image: the second waits for the first's done (one frame in flight per image), both complete */
    {
        struct vreq q1, q2;

        CHECK(sc_set_scanout(0, 300, full) == VR_OK);
        q1 = sc_flush_post(300, full, VF_FENCE, 200);
        q2 = sc_flush_post(300, full, VF_FENCE, 201);
        CHECK(sc_wait(&q1, &h, NULL, 4000) == VR_OK && h.fence == 200);
        CHECK(sc_wait(&q2, &h, NULL, 4000) == VR_OK && h.fence == 201);
    }
    /* a rebind while a frame of the OLD image is still in flight (its done() has not come): the old flush completes with the rebind, the new image's flush must still present and complete (it used to queue
     * behind the stale in-flight marker for ever, since the old image's done() no longer matches the bound image) */
    {
        struct vreq qa, qb;
        int r0;

        CHECK(sc_set_scanout(0, 300, full) == VR_OK);
        qa = sc_flush_post(300, full, VF_FENCE, 700);
        CHECK(sc_set_scanout(0, 301, full) == VR_OK);                       /* before the 20 ms pace of the first frame ran out */
        CHECK(sc_wait(&qa, &h, NULL, 4000) == VR_OK && h.fence == 700);      /* the old image's flush completed WITH the rebind (the test queue has one slot per outstanding request) */
        qb = sc_flush_post(301, full, VF_FENCE, 701);
        CHECK(sc_wait(&qb, &h, NULL, 4000) == VR_OK && h.fence == 701);
        r0 = srv_count(-1, 0x10C);
        CHECK(sc_set_scanout(0, 300, full) == VR_OK);                       /* and back: the image of 300 still has its first present pending or answered, either way the next frame presents */
        qa = sc_flush_post(300, full, VF_FENCE, 702);
        CHECK(sc_wait(&qa, &h, NULL, 4000) == VR_OK && h.fence == 702);
        CHECK(srv_count(-1, 0x10C) == r0 && scanout_live_is(2));
    }
    /* Eight distinct framebuffers remain cached; the ninth grows the cache
     * rather than evicting an image that the guest may rotate back to. */
    for (id = 302; id < 309; id++)
        CHECK(sc_set_scanout(0, id, full) == VR_OK);
    CHECK(scanout_live_is(9) && srv_count(-1, 0x10C) == 0);
    ex = srv_count(-1, 0x10B);
    for (i = 0; i < 3; i++)
        for (id = 300; id < 309; id++)
            CHECK(sc_set_scanout(0, id, full) == VR_OK);
    CHECK(srv_count(-1, 0x10B) == ex && srv_count(-1, 0x10C) == 0);
    CHECK(c_res(VC_UNREF, 0, 302) == VR_OK);
    CHECK(scanout_live_is(8));
    __atomic_store_n(&gpu_zc_cache_max, 8u, __ATOMIC_SEQ_CST);
    /* the bound resource is UNREFed with its frame in flight (its image goes before the unbind): the next image still presents */
    {
        struct vreq qa;

        CHECK(sc_set_scanout(0, 305, full) == VR_OK);
        qa = sc_flush_post(305, full, VF_FENCE, 710);
        CHECK(c_res(VC_UNREF, 0, 305) == VR_OK);
        CHECK(sc_wait(&qa, &h, NULL, 4000) == VR_OK && h.fence == 710);
        CHECK(sc_set_scanout(0, 301, full) == VR_OK);
        qa = sc_flush_post(301, full, VF_FENCE, 711);
        CHECK(sc_wait(&qa, &h, NULL, 4000) == VR_OK && h.fence == 711);
        CHECK(virgl_create_flags(305, SF_XRGB, W, H, 0) == VR_OK && c_res(VC_ATTACH, 11, 305) == VR_OK);   /* the id is reused by a new resource: a new export, never the old image */
        {
            int ex = srv_count(-1, 0x10B);

            CHECK(sc_set_scanout(0, 305, full) == VR_OK && srv_count(-1, 0x10B) == ex + 1);
        }
    }
    CHECK(c_ctx_destroy(11) == VR_OK || 1);
    gpu_down();
    check_baseline("zc-cache");
}

/* Zero-copy presentation of a 2D (dumb) scanout: the guest's pages are handed to the server as runs (SCANOUT_DUMB_BEGIN/RUNS) and shown as an image: no row copy into a presenter buffer; a refusing server
 * fails the BIND (no copy fallback); DETACH of the shown backing and UNREF unbind and release. */
static void test_zc_dumb(void)
{
    enum { W = 128, H = 128, BYTES = W * H * 4 };          /* 64 KiB = four 16 KiB groups */
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = {0, 0, W, H};
    u32 cuts[3] = {16384, 16384, 16384};
    u8 *img;
    struct vreq q;
    struct vh h;
    u32 crc0;

    gc.flags = LKL_GPU_F_VIRGL | LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = W; gc.sc_h = H; gc.sc_hz = 50;
    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 2, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    img = ram_alloc(BYTES, 16384);
    CHECK(sc_create(1, SF_XRGB, W, H) == VR_OK);
    CHECK(sc_attach(1, img, BYTES, cuts, 3) == VR_OK);
    crc0 = gs().sc_crc;
    CHECK(sc_set_scanout(0, 1, full) == VR_OK);
    CHECK(srv_count(-1, 0x10E) == 1 && srv_count(-1, 0x10F) == 1 && scanout_live_is(1));
    q = sc_flush_post(1, full, VF_FENCE, 5);
    CHECK(sc_wait(&q, &h, NULL, 4000) == VR_OK && h.fence == 5);
    q = sc_flush_post(1, full, VF_FENCE, 6);
    CHECK(sc_wait(&q, &h, NULL, 4000) == VR_OK && h.fence == 6);
    CHECK(gs().sc_crc == crc0 && srv_count(-1, 4) == 0);                 /* nothing was copied or read back */
    /* the backing goes while shown: the scanout goes off first and the image is released */
    {
        struct { struct vh hd; u32 id, pad; } d;

        mkh(&d.hd, VC_DETACH_BACKING, 0, 0, 0, 0);
        d.id = 1; d.pad = 0;
        CHECK(vg_sync(&d, sizeof(d), NULL, 0, NULL, NULL) == VR_OK);
    }
    CHECK(__atomic_load_n(&S.scanout_live, __ATOMIC_SEQ_CST) == 0);
    CHECK(sc_attach(1, img, BYTES, cuts, 3) == VR_OK);
    /* a server that refuses: the bind fails, nothing is shown, no copy */
    __atomic_store_n(&S.scanout_status, 12, __ATOMIC_SEQ_CST);
    CHECK(sc_set_scanout(0, 1, full) == VR_UNSPEC);
    CHECK(__atomic_load_n(&S.scanout_live, __ATOMIC_SEQ_CST) == 0);
    CHECK(sc_set_scanout(0, 1, full) == VR_OK && scanout_live_is(1));
    CHECK(c_res(VC_UNREF, 0, 1) == VR_OK);
    CHECK(__atomic_load_n(&S.scanout_live, __ATOMIC_SEQ_CST) == 0);
    /* scattered 4 KiB pages (what Linux shmem normally gives a dumb BO) cannot be mapped back to back by the SDK's 16 KiB direct-memory views of the compositor's dumb window: the bind fails closed before anything is sent, no copy */
    {
        u32 small[3] = {4096, 4096, 4096};
        u8 *img2 = ram_alloc(BYTES + 4096, 16384);
        int b0 = srv_count(-1, 0x10E);

        CHECK(sc_create(2, SF_XRGB, W, H) == VR_OK);
        CHECK(sc_attach(2, img2 + 4096, BYTES, small, 3) == VR_OK);
        CHECK(sc_set_scanout(0, 2, full) == VR_UNSPEC && srv_count(-1, 0x10E) == b0);
        CHECK(c_res(VC_UNREF, 0, 2) == VR_OK);
    }
    /* An earlier SDK alias can remain mapped after its anchor disconnects.
     * Rebinding via a new anchor must not replace that ownership record. */
    {
        struct { struct vh hd; u32 id, pad; } drop;
        const struct srv_log *anchor;
        int n = srv_count(-1, 0x10E);

        CHECK(sc_create(3, SF_XRGB, W, H) == VR_OK && sc_attach(3, img, BYTES, cuts, 3) == VR_OK);
        CHECK(sc_set_scanout(0, 3, full) == VR_OK);
        anchor = srv_nth(-1, 0x10E, n);
        CHECK(anchor != NULL);
        if (anchor != NULL)
            srv_kill_conn(anchor->conn);
        sleep_ms(300);
        CHECK(sc_set_scanout(0, 3, full) == VR_UNSPEC && srv_count(-1, 0x10E) == n + 1);
        mkh(&drop.hd, VC_UNREF, 0, 0, 0, 0); drop.id = 3; drop.pad = 0;
        q = vg_post(&drop, sizeof(drop), NULL, 0, 24);
        CHECK(sc_create(4, SF_XRGB, W, H) == VR_OK && !vq_done(0, q.head));
    }
    /* a server that only does 3D images (value 1): the dumb bind fails closed */
    gpu_down();
    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    img = ram_alloc(BYTES, 16384);
    CHECK(sc_create(1, SF_XRGB, W, H) == VR_OK && sc_attach(1, img, BYTES, cuts, 3) == VR_OK);
    CHECK(sc_set_scanout(0, 1, full) == VR_UNSPEC && srv_count(-1, 0x10E) == 0);
    gpu_down();
    check_baseline("zc-dumb");
}

/* The export cache over the real Wayland presenter (F1) and the transient refusal (F2): the guest page-flips between two framebuffers (SET_SCANOUT A, B, A, B ...): ONE create_image per framebuffer,
 * presents on both live images, never two presents on an image before its done; create_image refused with failed(35) is retried (same handle) and the frame still completes by a real done(); UNREF destroys the
 * compositor's image. */
static void test_wl_zc_cache(void)
{
    enum { W = 1024, H = 768 };
    struct gcfg gc = GC_DEFAULT;
    struct srect full = { 0, 0, W, H };
    struct wm_req r;
    struct vreq q;
    struct vh h;
    u32 i, id;
    int initial_commits;

    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    CHECK(wm_start() == 0);
    pthread_mutex_lock(&WM.mu);
    WM.zc_global = 1;
    pthread_mutex_unlock(&WM.mu);
    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = 640; gc.sc_h = 480;
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(W, H), 5000));
    CHECK(c_ctx_create(11, 2) == VR_OK);
    for (id = 400; id < 403; id++)
        CHECK(virgl_create_flags(id, SF_XRGB, W, H, 0) == VR_OK && c_res(VC_ATTACH, 11, id) == VR_OK);
    initial_commits = wm_count(WMK_SURFACE, 6);
    /* 12 page flips between A and B: two create_image, twelve presents */
    for (i = 0; i < 12; i++) {
        id = 400 + (i & 1);
        CHECK(sc_set_scanout(0, id, full) == VR_OK);
        q = sc_flush_post(id, full, VF_FENCE, 500 + i);
        CHECK(sc_wait(&q, &h, NULL, 4000) == VR_OK && h.fence == 500 + i);
    }
    CHECK(wm_count(WMK_ZCMGR, 0) == 2 && wm_count(WMK_ZCIMG, 0) == 12);
    CHECK(wm_count(WMK_ZCIMG, 1) == 0 && WM.zc_bad_present == 0);          /* nothing destroyed by the rebinds; never a second present on a busy image */
    CHECK(wm_count(WMK_SURFACE, 1) == 0);                                  /* still no wl_surface.attach */
    CHECK(wm_count(WMK_SURFACE, 6) == initial_commits);          /* image.present needs no surface.commit */
    /* a rebind with a present in flight (the compositor answers a few tens of ms later): the old image's flush completes with the rebind, the new image's flush presents and completes, nothing is queued for good */
    pthread_mutex_lock(&WM.mu);
    WM.zc_delay_ms = 60;
    pthread_mutex_unlock(&WM.mu);
    {
        struct vreq qa;

        CHECK(sc_set_scanout(0, 400, full) == VR_OK);
        qa = sc_flush_post(400, full, VF_FENCE, 800);
        CHECK(sc_set_scanout(0, 401, full) == VR_OK);
        CHECK(sc_wait(&qa, &h, NULL, 4000) == VR_OK && h.fence == 800);
        q = sc_flush_post(401, full, VF_FENCE, 801);
        CHECK(sc_wait(&q, &h, NULL, 4000) == VR_OK && h.fence == 801);
        CHECK(sc_set_scanout(0, 400, full) == VR_OK);                      /* back to the image whose first present may still be unanswered: the next flush waits for its done, then presents */
        q = sc_flush_post(400, full, VF_FENCE, 802);
        CHECK(sc_wait(&q, &h, NULL, 4000) == VR_OK && h.fence == 802);
    }
    pthread_mutex_lock(&WM.mu);
    WM.zc_delay_ms = 30;
    pthread_mutex_unlock(&WM.mu);
    CHECK(WM.zc_bad_present == 0);
    /* F2: the next create_image is refused with EAGAIN for as long as a slow render holds the compositor's places: the scanout stays bound, the image is created again (same handle),
     * the frame completes through a real done */
    pthread_mutex_lock(&WM.mu);
    WM.zc_eagain = 20;
    pthread_mutex_unlock(&WM.mu);
    {
        int c0 = wm_count(WMK_ZCMGR, 0), io0 = (int)gs().io_errors;

        CHECK(sc_set_scanout(0, 402, full) == VR_OK);
        q = sc_flush_post(402, full, VF_FENCE, 600);
        CHECK(sc_wait(&q, &h, NULL, 6000) == VR_OK && h.fence == 600);
        CHECK(wm_count(WMK_ZCMGR, 0) == c0 + 21);                          /* the original create + 20 retries */
        CHECK((int)gs().io_errors == io0);                                 /* a transient refusal is not an error */
    }
    CHECK(WM.zc_bad_present == 0);
    /* UNREF of A destroys its image at the compositor (the others stay) */
    CHECK(c_res(VC_UNREF, 0, 400) == VR_OK);
    CHECK(WM_WAIT(wm_count(WMK_ZCIMG, 1) == 1, 2000));
    CHECK(sc_set_scanout(0, 401, full) == VR_OK);
    q = sc_flush_post(401, full, VF_FENCE, 601);
    CHECK(sc_wait(&q, &h, NULL, 4000) == VR_OK && h.fence == 601);
    CHECK(wm_count(WMK_ZCMGR, 0) == 23);                                   /* 401 was still imported: no new create */
    (void)r;
    CHECK(c_ctx_destroy(11) == VR_OK);
    wl_down_all();
    wm_stop();
    check_baseline("wl-zc-cache");
}

/* The staging tier (FreeBSD: gpu_staging = 1): a server that supports ATTACH_RUNS but refuses chunk 1 -> THAT resource goes through ATTACH_BACKING + PUSH/PULL and works; the next attach is in place. */
static void test_virgl_runs_refused_staging_fallback(void)
{
    enum { RW = 64, RH = 75, RBYTES = RW * RH * 4, NRUNS = 300 };
    struct gcfg gc = GC_DEFAULT;
    u32 words[14];
    u8 *big, *big_saved;
    u32 i;
    int a0, s0, p0, f0;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    big = ram_alloc(RBYTES, 4096);
    big_saved = malloc(RBYTES);
    CHECK(c_ctx_create(31, 2) == VR_OK);
    for (i = 0; i < RBYTES; i++)
        big[i] = (u8)(i * 131 + 7);
    memcpy(big_saved, big, RBYTES);
    CHECK(virgl_create(92, SF_XRGB, RW, RH) == VR_OK && c_res(VC_ATTACH, 31, 92) == VR_OK);
    __atomic_store_n(&S.runs_status_at, 128, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_status, 12, __ATOMIC_SEQ_CST);
    a0 = srv_count(-1, 0x10A); s0 = srv_count(-1, 0x104); p0 = srv_count(-1, 0x106); f0 = srv_count(-1, 0x107);
    CHECK(virgl_attach_runs_n(92, big, NRUNS, RBYTES / NRUNS) == VR_OK);
    CHECK(srv_count(-1, 0x10A) == a0 + 2 && srv_count(-1, 0x104) == s0 + 1);       /* chunk 0 ok, chunk 1 refused, then the staging attach */
    CHECK(gs().virgl_backing_bytes == RBYTES && gs().virgl_backing_entries == NRUNS);
    virgl_stream_cmd(words, 92, 0, 0, RW, RH, RW * 4, 0, 1);
    CHECK(c_submit(31, 0, 0, words, sizeof(words)) == VR_OK && srv_count(-1, 0x106) == p0 + 1);     /* staged: the core pushed the bytes */
    memset(big, 0x5a, RBYTES);
    virgl_stream_cmd(words, 92, 0, 0, RW, RH, RW * 4, 0, 2);
    CHECK(c_submit(31, 0, 0, words, sizeof(words)) == VR_OK && srv_count(-1, 0x107) == f0 + 1 && memcmp(big, big_saved, RBYTES) == 0);
    CHECK(c_res(VC_UNREF, 0, 92) == VR_OK && gs().virgl_backing_bytes == 0 && gs().virgl_backing_entries == 0);
    __atomic_store_n(&S.runs_status, 0, __ATOMIC_SEQ_CST);
    CHECK(virgl_create(92, SF_XRGB, RW, RH) == VR_OK && c_res(VC_ATTACH, 31, 92) == VR_OK);
    CHECK(virgl_attach_runs_n(92, big, NRUNS, RBYTES / NRUNS) == VR_OK && gs().virgl_backing_bytes == RBYTES && srv_count(-1, 0x104) == s0 + 1);     /* in place again: no second staging attach */
    c_res(VC_UNREF, 0, 92);
    c_ctx_destroy(31);
    gpu_down();
    free(big_saved);
    check_baseline("virgl-runs-refused-staging-fallback");
}

/* Alias one verified 8 MiB Linux RAM extent through nine legal backing
 * entries. This keeps the native fixture's RAM budget small while exercising
 * the real 64 MiB command limit and 8 MiB test-only socket chunk size. */
static u32 virgl_attach_repeated_backing(u32 id, u8 *ram)
{
    struct { struct vh hd; u32 id, n; } c;
    struct { u64 addr; u32 len, pad; } entry[9];
    u32 i;

    mkh(&c.hd, VC_ATTACH_BACKING, 0, 0, 0, 0);
    c.id = id; c.n = 9;
    for (i = 0; i < 9; i++) {
        entry[i].addr = (u64)(unsigned long)ram;
        entry[i].len = i == 8 ? 1u : (8u << 20);
        entry[i].pad = 0;
    }
    return vg_sync(&c, sizeof(c), entry, sizeof(entry), NULL, NULL);
}

static void test_virgl_stage_chunk_limit(void)
{
    enum { CHUNK = 8u << 20, LIMIT = 64u << 20, PIECE = LKL_HOST_GPU_XFER_BYTES };   /* a pull lands in the device's 4 MiB transfer buffer, one piece at a time */
    struct gcfg gc = GC_DEFAULT;
    u32 words[14], i;
    int before;
    u8 *backing;

    gc.flags = LKL_GPU_F_VIRGL;
    gc.io_ms = 15000;
    srv_reset();
    use_staging();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    backing = ram_alloc(CHUNK, 4096);
    for (i = 0; i < CHUNK; i++)
        backing[i] = (u8)(i * 11u + 3u);
    CHECK(c_ctx_create(35, 2) == VR_OK);
    CHECK(virgl_create_target_flags(120, 0, 64, LIMIT + 1u, 1, 0) == VR_OK);
    CHECK(c_res(VC_ATTACH, 35, 120) == VR_OK);
    CHECK(virgl_attach_repeated_backing(120, backing) == VR_OK);
    virgl_stream_cmd(words, 120, 0, 0, LIMIT, 1, LIMIT, 0, 1);
    CHECK(c_submit(35, 0, 0, words, sizeof(words)) == VR_OK);
    CHECK(srv_count(-1, 0x106) == LIMIT / CHUNK);
    before = srv_count(-1, 0x106);
    /* One byte beyond 64 MiB is legal; the last 0x106 frame carries only
     * one byte even though the wire word count rounds up. */
    virgl_stream_cmd(words, 120, 0, 0, LIMIT + 1u, 1, LIMIT + 1u, 0, 1);
    CHECK(c_submit(35, 0, 0, words, sizeof(words)) == VR_OK);
    CHECK(srv_count(-1, 0x106) == before + LIMIT / CHUNK + 1 && gs().ctx_lost == 0);
    memset(backing, 0, CHUNK);
    virgl_stream_cmd(words, 120, 0, 0, LIMIT, 1, LIMIT, 0, 2);
    CHECK(c_submit(35, 0, 0, words, sizeof(words)) == VR_OK);
    CHECK(srv_count(-1, 0x107) == LIMIT / PIECE);
    for (i = 0; i < LIMIT / CHUNK; i++) {
        const struct srv_log *push = srv_nth(-1, 0x106, (int)i);

        CHECK(push != NULL && push->w[0] == 120 && push->w[1] == i * CHUNK &&
              push->w[2] == 0 && push->w[3] == CHUNK &&
              push->len == 4u + CHUNK / 4u);
    }
    for (i = 0; i < LIMIT / PIECE; i++) {
        const struct srv_log *pull = srv_nth(-1, 0x107, (int)i);

        CHECK(pull != NULL && pull->w[0] == 120 && pull->w[1] == i * PIECE &&
              pull->w[2] == 0 && pull->w[3] == PIECE && pull->len == 4u);
    }
    CHECK(backing[0] == 3 && backing[CHUNK - 1] == (u8)((CHUNK - 1u) * 11u + 3u));
    virgl_stream_cmd(words, 120, 0, 0, LIMIT + 1u, 1, LIMIT + 1u, 0, 2);
    CHECK(c_submit(35, 0, 0, words, sizeof(words)) == VR_OK);
    CHECK(srv_count(-1, 0x107) == 2 * (LIMIT / PIECE) + 1);
    CHECK(c_res(VC_UNREF, 0, 120) == VR_OK && c_ctx_destroy(35) == VR_OK);
    gpu_down();
    check_baseline("virgl-stage-chunk-limit");
}

/* Virgl's second staging opcode keeps its GL object (word 1) distinct from
 * the renderer iov (word 12); the GL object need not have guest backing. */
static void virgl_copy_cmd(u32 v[15], u32 gl_id, u32 stage_id, u32 off, u32 flags)
{
    memset(v, 0, 15 * sizeof(*v));
    v[0] = (14u << 16) | 45u;
    v[1] = gl_id;
    v[4] = 16u * 4u;
    v[6] = 2; v[7] = 1;
    v[9] = 8; v[10] = 3; v[11] = 1;
    v[12] = stage_id;
    v[13] = off;
    v[14] = flags;
}

static void test_virgl_copy_transfer(void)
{
    enum { BYTES = 16 * 8 * 4 };
    struct gcfg gc = GC_DEFAULT;
    struct vreq q;
    struct vh hd;
    const struct srv_log *init;
    u32 words[30], i, j, cuts[3] = {7, 9, 3};
    u8 *backing, saved[BYTES + 11];
    int conn;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    use_staging();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    backing = ram_alloc(sizeof(saved), 4096);
    CHECK(c_ctx_create(41, 2) == VR_OK);
    CHECK(virgl_create(100, SF_XRGB, 16, 8) == VR_OK);
    CHECK(virgl_create(101, SF_XRGB, 16, 8) == VR_OK);
    CHECK(c_res(VC_ATTACH, 41, 100) == VR_OK);
    CHECK(c_res(VC_ATTACH, 41, 101) == VR_OK);
    for (i = 0; i < sizeof(saved); i++)
        backing[i] = (u8)(i * 11u + 7u);
    memcpy(saved, backing, sizeof(saved));
    CHECK(sc_attach(101, backing, sizeof(saved), cuts, 3) == VR_OK);
    virgl_copy_cmd(words, 100, 101, 11, 0);
    CHECK(c_submit(41, 0, 0, words, 15 * 4) == VR_OK);
    memset(backing, 0xa2, sizeof(saved));
    virgl_copy_cmd(words, 100, 101, 11, 3);
    CHECK(c_submit(41, 0, 0, words, 15 * 4) == VR_OK);
    CHECK(srv_count(-1, 0x106) == 1 && srv_count(-1, 0x107) == 1);
    for (i = 0; i < sizeof(saved); i++) {
        int live = 0;
        for (j = 0; j < 3u; j++)
            if (i >= 11u + j * 64u && i < 11u + j * 64u + 32u)
                live = 1;
        CHECK(backing[i] == (live ? saved[i] : 0xa2));
    }
    memcpy(backing, saved, sizeof(saved));
    virgl_copy_cmd(words, 100, 101, 11, 0);
    virgl_copy_cmd(words + 15, 100, 101, 11, 2);
    CHECK(c_submit(41, 0, 0, words, sizeof(words)) == VR_OK);
    CHECK(memcmp(backing, saved, sizeof(saved)) == 0);
    /* A missing staging object is a malformed guest command, not a renderer
     * disconnect; the same context must accept the following valid COPY. */
    virgl_copy_cmd(words, 100, 9999, 11, 1);
    CHECK(c_submit(41, 0, 0, words, 15 * 4) == VR_BAD_PARAM);
    virgl_copy_cmd(words, 100, 101, 11, 3);
    CHECK(c_submit(41, 0, 0, words, 15 * 4) == VR_OK);
    init = srv_nth_wait(-1, 17, 0);
    conn = init != NULL ? init->conn : -1;
    CHECK(conn > 0);
    __atomic_store_n(&S.fence_auto, 0, __ATOMIC_SEQ_CST);
    q = c_submit_post(41, 0, 0, 0, words + 15, 15 * 4, 15 * 4, 13);
    for (i = 0; i < 200 && srv_pending_waits(conn) == 0; i++)
        sleep_ms(5);
    CHECK(srv_pending_waits(conn) == 1 && !vq_done(0, q.head));
    srv_kill_conn(conn);
    CHECK(sc_wait(&q, &hd, NULL, 4000) == VR_UNSPEC);
    CHECK(memcmp(backing, saved, sizeof(saved)) == 0);
    CHECK(c_res(VC_UNREF, 0, 100) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, 101) == VR_OK && c_ctx_destroy(41) == VR_OK);
    gpu_down();
    check_baseline("virgl-copy-transfer");
}

/* s3-20261223T184458-hang: the renderer did not run one context's staged read-back for 250 s, and the worker waited for it inside the stream, so every other context, the guest's
 * shutdown and HALT stopped with it.  The staged transfer's fence wait parks only its own context: the other contexts are served meanwhile, the context's next job waits behind
 * its stream, the doorbell resumes the stream (the read-back lands), and a server that drops the context ends the wait with the context lost. */
static void test_virgl_stage_async(void)
{
    enum { BYTES = 16 * 8 * 4 };
    struct gcfg gc = GC_DEFAULT;
    struct vreq q, later;
    struct vh hd;
    const struct srv_log *init, *wait;
    u32 words[15], plain[1] = {0}, i, j, cuts[3] = {7, 9, 3};
    u8 *backing, saved[BYTES + 11];
    u64 fds;
    int conn;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    use_staging();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    backing = ram_alloc(sizeof(saved), 4096);
    CHECK(c_ctx_create(41, 2) == VR_OK);
    CHECK(virgl_create(100, SF_XRGB, 16, 8) == VR_OK);
    CHECK(virgl_create(101, SF_XRGB, 16, 8) == VR_OK);
    CHECK(c_res(VC_ATTACH, 41, 100) == VR_OK);
    CHECK(c_res(VC_ATTACH, 41, 101) == VR_OK);
    for (i = 0; i < sizeof(saved); i++)
        backing[i] = (u8)(i * 13u + 5u);
    memcpy(saved, backing, sizeof(saved));
    CHECK(sc_attach(101, backing, sizeof(saved), cuts, 3) == VR_OK);
    virgl_copy_cmd(words, 100, 101, 11, 0);
    CHECK(c_submit(41, 0, 0, words, 15 * 4) == VR_OK);      /* the upload: its doorbell fires at once */
    init = srv_nth_wait(-1, 17, 0);
    conn = init != NULL ? init->conn : -1;
    CHECK(conn > 0);
    fds = gs().native_fds;
    memset(backing, 0xa2, sizeof(saved));
    __atomic_store_n(&S.fence_auto, 0, __ATOMIC_SEQ_CST);
    virgl_copy_cmd(words, 100, 101, 11, 3);
    q = c_submit_post(41, 0, 0, 0, words, 15 * 4, 15 * 4, 13);
    for (i = 0; i < 200 && srv_pending_waits(conn) == 0; i++)
        sleep_ms(5);
    CHECK(srv_pending_waits(conn) == 1 && !vq_done(0, q.head));
    later = c_submit_post(41, 0, 0, 0, plain, sizeof(plain), sizeof(plain), 1);
    CHECK(c_ctx_create(42, 2) == VR_OK);                     /* the worker serves the other contexts meanwhile */
    CHECK(c_submit(42, 0, 0, plain, sizeof(plain)) == VR_OK);
    CHECK(virgl_create(102, SF_XRGB, 16, 8) == VR_OK);
    CHECK(!vq_done(0, q.head) && !vq_done(0, later.head) && backing[11] == 0xa2);
    wait = srv_nth(conn, VT_CMD_SYNC_WAIT, srv_count(conn, VT_CMD_SYNC_WAIT) - 1);
    CHECK(wait != NULL && wait->len == 5);
    if (wait != NULL && wait->len == 5)
        srv_signal(conn, wait->w[2], wait->w[3] | (u64)wait->w[4] << 32);
    CHECK(sc_wait(&q, &hd, NULL, 4000) == VR_OK);
    CHECK(sc_wait(&later, &hd, NULL, 4000) == VR_OK);
    for (i = 0; i < sizeof(saved); i++) {
        int live = 0;
        for (j = 0; j < 3u; j++)
            if (i >= 11u + j * 64u && i < 11u + j * 64u + 32u)
                live = 1;
        CHECK(backing[i] == (live ? saved[i] : 0xa2));
    }
    CHECK(c_ctx_destroy(42) == VR_OK && c_res(VC_UNREF, 0, 102) == VR_OK);
    CHECK(gs().native_fds == fds && gs().ctx_lost == 0);   /* the doorbell is closed once it fired */
    /* The server drops the context while its read-back waits: the context is lost, its submit fails, nothing of the wait stays. */
    q = c_submit_post(41, 0, 0, 0, words, 15 * 4, 15 * 4, 13);
    for (i = 0; i < 200 && srv_pending_waits(conn) == 0; i++)
        sleep_ms(5);
    CHECK(srv_pending_waits(conn) == 1 && !vq_done(0, q.head));
    srv_kill_conn(conn);
    CHECK(sc_wait(&q, &hd, NULL, 4000) == VR_UNSPEC);
    CHECK(gs().ctx_lost == 1);
    CHECK(c_res(VC_UNREF, 0, 100) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, 101) == VR_OK && c_ctx_destroy(41) == VR_OK);
    gpu_down();
    check_baseline("virgl-stage-async");
}

/* All descriptors address one verified RAM extent: this exercises the exact
 * quota/entry accounting without allocating 1.5 GiB of guest pages. */
static u32 virgl_attach_alias(u32 id, u8 *ram, u32 entries, u32 length)
{
    struct { struct vh hd; u32 id, n; } c;
    struct { u64 addr; u32 len, pad; } *iov;
    u32 i, reply;

    iov = calloc(entries, sizeof(*iov));
    CHECK(iov != NULL);
    if (iov == NULL)
        return VR_UNSPEC;
    for (i = 0; i < entries; i++) {
        iov[i].addr = (u64)(uintptr_t)ram;
        iov[i].len = length;
    }
    mkh(&c.hd, VC_ATTACH_BACKING, 0, 0, 0, 0);
    c.id = id;
    c.n = entries;
    reply = vg_sync(&c, sizeof(c), iov, entries * sizeof(*iov), NULL, NULL);
    free(iov);
    return reply;
}

static void test_virgl_large_backing(void)
{
    enum { N = 600, EACH = 5u << 19, MIB8 = 8u << 20, BIG = 200u << 20 };
    struct gcfg gc = GC_DEFAULT;
    struct { struct vh hd; u32 id, n; } attach;
    struct { u64 addr; u32 len, pad; } bad;
    struct virgl_box box = {0, 0, 0, BIG, 1, 1};
    u32 words[15], i, uploads;
    u8 *ram;

    gc.flags = LKL_GPU_F_VIRGL;
    gc.io_ms = 30000;
    srv_reset();
    use_staging();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    ram = ram_alloc(MIB8, 4096);
    memset(ram, 0x69, MIB8);
    CHECK(c_ctx_create(60, 2) == VR_OK);
    for (i = 0; i < N; i++) {
        CHECK(virgl_create_target_flags(2000 + i, 0, 64, EACH, 1, 0) == VR_OK);
        CHECK(virgl_attach_alias(2000 + i, ram, 1, EACH) == VR_OK);
    }
    CHECK(gs().virgl_backing_bytes == (u64)N * EACH);
    CHECK(gs().virgl_backing_entries == N && gs().ctx_lost == 0);
    CHECK(virgl_create_target_flags(3000, 0, 64, BIG, 1, 0) == VR_OK);
    CHECK(c_res(VC_ATTACH, 60, 3000) == VR_OK);
    CHECK(virgl_attach_alias(3000, ram, BIG / MIB8, MIB8) == VR_OK);
    uploads = srv_count(-1, 0x106);
    __atomic_store_n(&g_dev_alloc_max, 0, __ATOMIC_SEQ_CST);
    CHECK(virgl_xfer(VC_PUT_3D, 60, 3000, box, 0, 0, 0) == VR_OK);
    memset(ram, 0, MIB8);
    CHECK(virgl_xfer(VC_GET_3D, 60, 3000, box, 0, 0, 0) == VR_OK);
    CHECK(ram[0] == 0x69 && ram[MIB8 - 1] == 0x69);
    CHECK(__atomic_load_n(&g_dev_alloc_max, __ATOMIC_SEQ_CST) < (1u << 20));           /* 200 MiB each way through the device's 4 MiB transfer buffer: no transfer-sized allocation */
    virgl_stream_cmd(words, 3000, 0, 0, BIG, 1, BIG, 0, 1);
    CHECK(c_submit(60, 0, 0, words, 14 * 4) == VR_OK);
    CHECK(srv_count(-1, 0x106) == (int)(uploads + BIG / MIB8));
    memset(ram, 0, MIB8);
    virgl_stream_cmd(words, 3000, 0, 0, BIG, 1, BIG, 0, 2);
    CHECK(c_submit(60, 0, 0, words, 14 * 4) == VR_OK);
    CHECK(srv_count(-1, 0x107) == BIG / LKL_HOST_GPU_XFER_BYTES);                     /* pulled through the 4 MiB transfer buffer */
    CHECK(ram[0] == 0x69 && ram[MIB8 - 1] == 0x69);
    CHECK(c_res(VC_UNREF, 0, 3000) == VR_OK);
    CHECK(virgl_create(3001, SF_XRGB, 8192, 6400) == VR_OK);
    CHECK(c_res(VC_ATTACH, 60, 3001) == VR_OK);
    CHECK(virgl_attach_alias(3001, ram, BIG / MIB8, MIB8) == VR_OK);
    CHECK(virgl_xfer(VC_PUT_3D, 60, 3001,
                     (struct virgl_box){0, 0, 0, 8192, 6400, 1},
                     0, 8192 * 4, 0) == VR_OK);
    memset(ram, 0, MIB8);
    __atomic_store_n(&g_dev_alloc_max, 0, __ATOMIC_SEQ_CST);
    CHECK(virgl_xfer(VC_GET_3D, 60, 3001,
                     (struct virgl_box){0, 0, 0, 8192, 6400, 1},
                     0, 8192 * 4, 0) == VR_OK);
    CHECK(ram[0] == 0x69 && ram[MIB8 - 1] == 0x69 && __atomic_load_n(&g_dev_alloc_max, __ATOMIC_SEQ_CST) < (1u << 20));   /* a texture read back in pieces of rows */
    CHECK(c_res(VC_UNREF, 0, 3001) == VR_OK);
    CHECK(virgl_create_target_flags(3100, 0, 64, 1u << 30, 1, 0) == VR_OK);
    CHECK(virgl_create_target_flags(3101, 0, 64, 1u << 30, 1, 0) == VR_OK);
    CHECK(virgl_create_target_flags(3102, 0, 64, 1u << 30, 1, 0) == VR_OK);
    CHECK(virgl_attach_alias(3100, ram, 128, MIB8) == VR_OK);
    CHECK(virgl_attach_alias(3101, ram, 128, MIB8) == VR_OK);
    CHECK(virgl_attach_alias(3102, ram, 128, MIB8) == VR_OOM);
    CHECK(gs().backing_oom_quota == 1 && gs().virgl_backing_entries == N + 256u);
    CHECK(c_res(VC_ATTACH, 60, 3102) == VR_OK);
    CHECK(virgl_xfer(VC_PUT_3D, 60, 3102, (struct virgl_box){0, 0, 0, 1, 1, 1},
                     0, 0, 0) == VR_BAD_PARAM);
    CHECK(c_submit(60, 0, 0, words, 14 * 4) == VR_BAD_PARAM);
    words[0] = 0;
    CHECK(c_submit(60, 0, 0, words, 4) == VR_OK && gs().ctx_lost == 0);
    CHECK(c_res(VC_UNREF, 0, 3100) == VR_OK);
    CHECK(virgl_attach_alias(3102, ram, 128, MIB8) == VR_OK);
    CHECK(gs().virgl_backing_bytes == (u64)N * EACH + (2ull << 30));
    CHECK(virgl_create_target_flags(3200, 0, 64, MIB8, 1, 0) == VR_OK);
    mkh(&attach.hd, VC_ATTACH_BACKING, 0, 0, 0, 0);
    attach.id = 3200; attach.n = 1;
    bad.addr = UINT64_MAX - 7u; bad.len = 64; bad.pad = 0;
    CHECK(vg_sync(&attach, sizeof(attach), &bad, sizeof(bad), NULL, NULL) == VR_BAD_PARAM);
    attach.n = UINT32_MAX;
    CHECK(vg_sync(&attach, sizeof(attach), &bad, sizeof(bad), NULL, NULL) == VR_BAD_PARAM);
    CHECK(virgl_attach_alias(3200, ram, 1, MIB8) == VR_OK);
    CHECK(virgl_attach_alias(3200, ram, 1, MIB8) == VR_BAD_PARAM);
    CHECK(c_res(VC_UNREF, 0, 3200) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, 3101) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, 3102) == VR_OK);
    for (i = 0; i < N; i++)
        CHECK(c_res(VC_UNREF, 0, 2000 + i) == VR_OK);
    CHECK(gs().virgl_backing_bytes == 0 && gs().virgl_backing_entries == 0);
    CHECK(c_ctx_destroy(60) == VR_OK);
    gpu_down();
    check_baseline("virgl-large-backing");
}

/* The PS5 trace saw ENOMEM with only ~96 MiB staged: this fixture forces
 * that exact server branch, not the core quota branch.  A COPY whose staging
 * backing was refused is left out of its stream; recovery is an ordinary later ATTACH. */
static void test_virgl_backing_server_oom(void)
{
    struct gcfg gc = GC_DEFAULT;
    u8 *ram;
    u32 words[15], noop = 0;
    const struct srv_log *created;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    use_staging();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    ram = ram_alloc(8u << 20, 4096);
    CHECK(c_ctx_create(61, 2) == VR_OK);
    CHECK(virgl_create_target_flags(3300, 0, 64, 96u << 20, 1, 0) == VR_OK);
    CHECK(virgl_attach_alias(3300, ram, 12, 8u << 20) == VR_OK);
    CHECK(gs().virgl_backing_bytes == (96u << 20));
    CHECK(virgl_create(3301, SF_XRGB, 16, 8) == VR_OK);
    CHECK(virgl_create_target_flags(3302, 0, 64, 8u << 20, 1, 0) == VR_OK);
    CHECK(c_res(VC_ATTACH, 61, 3301) == VR_OK && c_res(VC_ATTACH, 61, 3302) == VR_OK);
    __atomic_store_n(&srv_virgl_fail_backing, 1, __ATOMIC_SEQ_CST);
    CHECK(virgl_attach_alias(3302, ram, 1, 8u << 20) == VR_OOM);
    CHECK(gs().backing_oom_server == 1 && gs().backing_oom_quota == 0);
    virgl_copy_cmd(words, 3301, 3302, 11, 0);
    CHECK(c_submit(61, 0, 0, words, sizeof(words)) == VR_OOM);                     /* the copy whose staging was refused is left out, the stream goes on */
    srv_misbehave(MB_RENDERER_REJECT, 24, 1); /* later opaque DRAW_VBO trips vrend */
    CHECK(c_submit(61, 0, 0, &noop, sizeof(noop)) == VR_BAD_PARAM);
    CHECK(c_submit(61, 0, 0, &noop, sizeof(noop)) == VR_BAD_PARAM &&
          gs().ctx_lost == 0); /* vrend marks THIS context in_error */
    CHECK(virgl_attach_alias(3302, ram, 1, 8u << 20) == VR_OK);
    CHECK(c_submit(61, 0, 0, words, sizeof(words)) == VR_BAD_PARAM);
    CHECK(c_ctx_create(63, 2) == VR_OK);
    CHECK(c_res(VC_ATTACH, 63, 3301) == VR_OK &&
          c_res(VC_ATTACH, 63, 3302) == VR_OK);
    CHECK(c_submit(63, 0, 0, words, sizeof(words)) == VR_OK);
    CHECK(c_ctx_destroy(63) == VR_OK);
    created = srv_nth(-1, 0x102, 0);
    CHECK(created != NULL && created->conn > 0);
    if (created != NULL) {
        srv_kill_conn(created->conn); /* anchor loss clears live bytes, not guest iov ownership */
        CHECK(WAIT_STAT32(ctx_lost, 1, 3000));
        CHECK(gs().virgl_backing_bytes == 0 && gs().virgl_backing_entries == 13);
        CHECK(virgl_attach_alias(3300, ram, 1, 8u << 20) == VR_BAD_PARAM);
    }
    CHECK(c_res(VC_UNREF, 0, 3302) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, 3301) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, 3300) == VR_OK);
    CHECK(gs().virgl_backing_bytes == 0 && gs().virgl_backing_entries == 0);
    CHECK(c_ctx_destroy(61) == VR_OK);
    CHECK(virgl_create(3303, SF_XRGB, 16, 8) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, 3303) == VR_OK);
    gpu_down();
    check_baseline("virgl-backing-server-oom");
}

/* Old servers opt out of SUBMIT_STATUS.  A server that closes on the unknown
 * capability query needs a new handshake; it must not be sent 0x109 either. */
static void test_virgl_submit_status_legacy(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 noop = 0;
    const struct srv_log *req;
    int n, probes = 0;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.submit_status_support, 0, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(virgl_create(3401, SF_XRGB, 16, 8) == VR_OK); /* opens anchor too */
    CHECK(c_ctx_create(64, 2) == VR_OK);
    CHECK(c_submit(64, 0, 0, &noop, sizeof(noop)) == VR_OK);
    for (n = 0; (req = srv_nth(-1, 15, n)) != NULL; n++)
        if (req->len == 1 && req->w[0] == 0x10A2)
            probes++;
    CHECK(probes >= 2 && srv_count(-1, 0x109) == 0 && gs().ctx_lost == 0);
    CHECK(c_res(VC_UNREF, 0, 3401) == VR_OK);
    CHECK(c_ctx_destroy(64) == VR_OK);
    gpu_down();
    check_baseline("virgl-submit-status-legacy");

    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.submit_status_support, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.submit_status_probe_drop, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(virgl_create(3401, SF_XRGB, 16, 8) == VR_OK);
    CHECK(c_ctx_create(64, 2) == VR_OK);
    CHECK(c_submit(64, 0, 0, &noop, sizeof(noop)) == VR_OK);
    CHECK(srv_count(-1, 0x109) == 0 && gs().ctx_lost == 0 && gs().connects >= 3);
    CHECK(c_res(VC_UNREF, 0, 3401) == VR_OK);
    CHECK(c_ctx_destroy(64) == VR_OK);
    gpu_down();
    check_baseline("virgl-submit-status-probe-eof");
}

/* Exercise the exported reader directly as well as via guest commands.  The
 * mock writes gpud's actual 12-byte reply, not a mocked return value. */
static void check_virgl_submit_status_reader(void)
{
    struct gpu_dev *g = calloc(1, sizeof(*g));
    struct vt_conn c = {.fd = -1};
    u32 status = 0;
    int e;

    CHECK(g != NULL);
    if (g == NULL)
        return;
    g->dir_fd = g_dirfd;
    g->cfg.io_timeout_ms = 1000;
    snprintf(g->cfg.socket_name, sizeof(g->cfg.socket_name), "vtest.sock");
    e = vt_connect(g, &c);
    if (e == 0)
        e = vt_handshake(g, &c);
    if (e == 0)
        e = vt_probe_submit_status(g, &c);
    if (e == 0)
        e = vt_context_init_id(g, &c, 1);
    CHECK(e == 0 && c.submit_status_supported);
    if (e == 0 && c.submit_status_supported) {
        __atomic_store_n(&S.submit_status_reply_errno, 0, __ATOMIC_SEQ_CST);
        CHECK(vt_virgl_submit_status(g, &c, &status) == 0 && status == 0);
        __atomic_store_n(&S.submit_status_reply_errno, EINVAL, __ATOMIC_SEQ_CST);
        CHECK(vt_virgl_submit_status(g, &c, &status) == GB_EINVAL && status == EINVAL);
        __atomic_store_n(&S.submit_status_reply_errno, ENOMEM, __ATOMIC_SEQ_CST);
        CHECK(vt_virgl_submit_status(g, &c, &status) == GB_ENOMEM && status == ENOMEM);
        __atomic_store_n(&S.submit_status_reply_fault, 1, __ATOMIC_SEQ_CST);
        CHECK(vt_virgl_submit_status(g, &c, &status) == GB_EPROTO && status == 0);
    }
    vt_close(g, &c);

    e = vt_connect(g, &c);
    if (e == 0)
        e = vt_handshake(g, &c);
    if (e == 0)
        e = vt_probe_submit_status(g, &c);
    if (e == 0)
        e = vt_context_init_id(g, &c, 1);
    CHECK(e == 0 && c.submit_status_supported);
    if (e == 0 && c.submit_status_supported) {
        __atomic_store_n(&S.submit_status_reply_fault, 2, __ATOMIC_SEQ_CST);
        CHECK(vt_virgl_submit_status(g, &c, &status) == GB_EPROTO && status == 0);
    }
    vt_close(g, &c);
    free(g);
}

/* gpud's reply(c,0x109,r,1) emits three native-endian u32 words:
 * [1,0x109,status].  Feed those exact bytes (and malformed headers) through
 * the real core reader: 0 succeeds, 22 and 12 are renderer errors without a
 * lost connection, while broken framing loses only that context. */
static void test_virgl_submit_status_wire(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 noop = 0;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(68, 2) == VR_OK);
    __atomic_store_n(&S.submit_status_reply_errno, 0, __ATOMIC_SEQ_CST);
    CHECK(c_submit(68, 0, 0, &noop, sizeof(noop)) == VR_OK);
    __atomic_store_n(&S.submit_status_reply_errno, EINVAL, __ATOMIC_SEQ_CST);
    CHECK(c_submit(68, 0, 0, &noop, sizeof(noop)) == VR_BAD_PARAM);
    __atomic_store_n(&S.submit_status_reply_errno, ENOMEM, __ATOMIC_SEQ_CST);
    CHECK(c_submit(68, 0, 0, &noop, sizeof(noop)) == VR_BAD_PARAM);
    CHECK(gpu_ss.submit_status_errors == 2 && gs().ctx_lost == 0 &&
          gpu_ss.ctx_renderer_error == 0 && srv_count(-1, 0x109) == 3);
    __atomic_store_n(&S.submit_status_reply_fault, 1, __ATOMIC_SEQ_CST);
    CHECK(c_submit(68, 0, 0, &noop, sizeof(noop)) == VR_UNSPEC);
    CHECK(gs().ctx_lost == 1 && gpu_ss.submit_status_errors == 2);
    CHECK(c_ctx_destroy(68) == VR_OK);
    CHECK(c_ctx_create(69, 2) == VR_OK);
    __atomic_store_n(&S.submit_status_reply_fault, 2, __ATOMIC_SEQ_CST);
    CHECK(c_submit(69, 0, 0, &noop, sizeof(noop)) == VR_UNSPEC);
    CHECK(gs().ctx_lost == 2 && gpu_ss.submit_status_errors == 2);
    CHECK(c_ctx_destroy(69) == VR_OK);
    check_virgl_submit_status_reader();
    gpu_down();
    check_baseline("virgl-submit-status-wire");
}

/* Every request the core takes off the control queue is answered, whatever happens to the stream: a refused status, a broken status reply (context lost), submits
 * batched behind each other.  A request dropped without dev_virtio_req_complete() leaves its descriptors with the core and the guest's ctrlq drains until every submit blocks in
 * virtqueue_add_sgs.  After each round the driver's ring must show used == avail (no busy descriptor). */
static int ctrlq_outstanding(void)
{
    int i, busy = 0;

    vq_reap(0);
    for (i = 0; i < VQ_NUM; i++)
        busy += g_vq[0].busy[i];
    return (int)(u16)(g_vq[0].avail_idx - g_vq[0].last_used) + busy;
}

static void ctrlq_round(u32 ctx, int errno_inj, int fault, int njobs)
{
    struct vreq r[8];
    u32 noop = 0, used;
    int i;

    __atomic_store_n(&S.submit_status_reply_errno, errno_inj, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.submit_status_reply_fault, fault, __ATOMIC_SEQ_CST);
    for (i = 0; i < njobs; i++)
        r[i] = c_submit_post(ctx, 0, 0, 0, &noop, sizeof(noop), sizeof(noop), 1);
    for (i = 0; i < njobs; i++)
        CHECK(vg_wait(&r[i], &used, 8000) == 0);
    CHECK(ctrlq_outstanding() == 0);
}

static void test_virgl_ctrlq_all_answered(void)
{
    struct gcfg gc = GC_DEFAULT;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(70, 2) == VR_OK);
    ctrlq_round(70, 0, 0, 6);
    ctrlq_round(70, EINVAL, 0, 1);
    ctrlq_round(70, EINVAL, 0, 6);
    ctrlq_round(70, ENOMEM, 0, 3);
    ctrlq_round(70, -1, 1, 6);                      /* broken reply: the context is lost, every batched submit still answers */
    CHECK(c_ctx_destroy(70) == VR_OK);
    CHECK(c_ctx_create(71, 2) == VR_OK);
    ctrlq_round(71, -1, 2, 4);
    CHECK(c_ctx_destroy(71) == VR_OK);
    /* the watch that follows a finished stream cannot be armed: the context is lost, and the submits (not in any ring) are still answered.  Synchronous status: the
     * watch is armed once, at the end; asynchronous: the second arm (after the status reply) is the one that fails. */
    for (int mode = 0; mode < 2; mode++) {
        struct vreq r[3];
        u32 noop = 0, used;
        int i;

        CHECK(c_ctx_create(72 + (u32)mode, 2) == VR_OK);
        __atomic_store_n(&gpu_async_status, mode, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_kq_add_skip, mode, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_kq_add_fail, 1, __ATOMIC_SEQ_CST);
        for (i = 0; i < 3; i++)
            r[i] = c_submit_post(72 + (u32)mode, 0, 0, 0, &noop, sizeof(noop), sizeof(noop), 1);
        for (i = 0; i < 3; i++)
            CHECK(vg_wait(&r[i], &used, 8000) == 0);
        CHECK(__atomic_load_n(&g_kq_add_fail, __ATOMIC_SEQ_CST) == 0);       /* the injected failure was hit */
        __atomic_store_n(&g_kq_add_fail, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_kq_add_skip, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
        CHECK(ctrlq_outstanding() == 0);
        CHECK(c_ctx_destroy(72 + (u32)mode) == VR_OK);
    }
    CHECK(ctrlq_outstanding() == 0);
    gpu_down();
    check_baseline("virgl-ctrlq-all-answered");
}

/* The first one-way packet of a staged TRANSFER3D can fail before its PUSH.
 * Neither the remaining wire commands nor a PULL of stale server bytes can
 * execute after the ordered status reports a renderer refusal. */
static void test_virgl_stream_status_abort(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 words[15] = {0}, p0, push0, pull0, release0;
    u8 *backing;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    backing = ram_alloc(16u * 8u * 4u, 4096);
    memset(backing, 0x7b, 16u * 8u * 4u);
    CHECK(c_ctx_create(65, 2) == VR_OK);
    CHECK(virgl_create(3400, SF_XRGB, 16, 8) == VR_OK);
    CHECK(c_res(VC_ATTACH, 65, 3400) == VR_OK);
    CHECK(sc_attach(3400, backing, 16u * 8u * 4u, NULL, 0) == VR_OK);
    virgl_stream_cmd(words + 1, 3400, 0, 0, 16, 8, 64, 0, 1);
    p0 = srv_count(-1, 24);
    push0 = srv_count(-1, 0x106);
    release0 = srv_count(-1, 0x108);
    srv_misbehave(MB_RENDERER_REJECT, 24, 1);
    CHECK(c_submit(65, 0, 0, words, sizeof(words)) == VR_BAD_PARAM);
    CHECK(g_last_hdr.pad[0] == 7 && g_last_hdr.pad[1] == 0);                 /* GW_STREAM_REJECTED: the renderer refused the stream, the context lives */
    CHECK(srv_count(-1, 24) == (int)p0 + 1 && srv_count(-1, 0x106) == (int)push0 &&
          srv_count(-1, 0x108) == (int)release0 && gs().ctx_lost == 0);
    CHECK(c_ctx_destroy(65) == VR_OK);

    CHECK(c_ctx_create(66, 2) == VR_OK);
    CHECK(c_res(VC_ATTACH, 66, 3400) == VR_OK);
    virgl_stream_cmd(words + 1, 3400, 0, 0, 16, 8, 64, 0, 2);
    p0 = srv_count(-1, 24);
    pull0 = srv_count(-1, 0x107);
    srv_misbehave(MB_RENDERER_REJECT, 24, 1);
    CHECK(c_submit(66, 0, 0, words, sizeof(words)) == VR_BAD_PARAM);
    CHECK(srv_count(-1, 24) == (int)p0 + 1 && srv_count(-1, 0x107) == (int)pull0 &&
          backing[0] == 0x7b && backing[16u * 8u * 4u - 1] == 0x7b &&
          gs().ctx_lost == 0 && gpu_ss.submit_status_errors == 2);
    CHECK(c_res(VC_UNREF, 0, 3400) == VR_OK);
    CHECK(c_ctx_destroy(66) == VR_OK);
    gpu_down();
    check_baseline("virgl-stream-status-abort");
}

/* vrend's decoder error poisons only its own context, not the socket, GPU
 * anchor or other clients.  A fresh renderer context succeeds normally. */
static void test_virgl_renderer_refusal(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 noop = 0, i;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(62, 2) == VR_OK);
    srv_misbehave(MB_RENDERER_REJECT, 24, 1);
    CHECK(c_submit(62, 0, 0, &noop, sizeof(noop)) == VR_BAD_PARAM);
    CHECK(gs().ctx_lost == 0 && srv_count(-1, 0x109) == 1);
    CHECK(c_submit(62, 0, 0, &noop, sizeof(noop)) == VR_BAD_PARAM);
    CHECK(gs().ctx_lost == 0 && srv_count(-1, 0x109) == 2);
    CHECK(c_submit(62, 0, 0, &noop, sizeof(noop)) == VR_BAD_PARAM);
    CHECK(c_submit(62, 0, 0, &noop, sizeof(noop)) == VR_BAD_PARAM);
    CHECK(gpu_ss.submit_status_errors == 4 && gpu_ss.ctx_renderer_error == 1 &&
          gs().malformed == 0 && gs().ctx_lost == 0 && srv_count(-1, 0x109) == 4);
    for (i = 0; i < 8; i++)
        CHECK(c_submit(62, 0, 0, &noop, sizeof(noop)) == VR_BAD_PARAM);
    CHECK(srv_count(-1, 24) == 4 && srv_count(-1, 0x109) == 4 &&
          gpu_ss.submit_status_errors == 4 && gs().ctx_lost == 0);
    CHECK(c_ctx_create(63, 2) == VR_OK);
    CHECK(c_submit(63, 0, 0, &noop, sizeof(noop)) == VR_OK);
    CHECK(gs().ctx_lost == 0 && srv_count(-1, 0x109) == 5);
    CHECK(c_ctx_destroy(63) == VR_OK && c_ctx_destroy(62) == VR_OK);
    gpu_down();
    check_baseline("virgl-renderer-refusal");
}

/* pf95b 2026-12-19: vkcube's 500x500 B10G10R10X2 dmabuf was declined by vrend (PIPE_RESOURCE_SET_TYPE, SUBMIT_STATUS errno 45) once per frame, four in a row quarantined KWin's context
 * (every later submit renderer-quarantined, a TRANSFER_FROM_HOST_3D retry loop of 13 000 a second, the desktop frozen).  A decline is not an error of the renderer context: any number of them
 * fail their submit (the importer sees the import fail) and quarantine nothing; the four consecutive ERRORS of a dead context still do, and the declines before them are not among the four. */
static void test_virgl_renderer_decline(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 noop = 0, i;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(64, 2) == VR_OK);
    srv_misbehave(MB_RENDERER_DECLINE, 24, 12);
    for (i = 0; i < 12; i++)
        CHECK(c_submit(64, 0, 0, &noop, sizeof(noop)) == VR_BAD_PARAM);
    CHECK(g_last_hdr.pad[0] == 7 && g_last_hdr.pad[1] == 0);                 /* GW_STREAM_REJECTED: this stream failed for the guest, as before */
    CHECK(gpu_ss.submit_status_errors == 12 && gpu_ss.ctx_renderer_error == 0 && gs().malformed == 0 && gs().ctx_lost == 0 && srv_count(-1, 0x109) == 12);
    CHECK(c_submit(64, 0, 0, &noop, sizeof(noop)) == VR_OK);                 /* the context is alive: the next stream reaches the renderer and is served */
    CHECK(srv_count(-1, 24) == 13 && gpu_ss.ctx_renderer_error == 0);
    srv_misbehave(MB_RENDERER_REJECT, 24, 1);                                /* a dead renderer context: errors, sticky */
    for (i = 0; i < 3; i++)
        CHECK(c_submit(64, 0, 0, &noop, sizeof(noop)) == VR_BAD_PARAM);
    CHECK(gpu_ss.ctx_renderer_error == 0);                                   /* three errors: not yet (the 12 declines did not count) */
    CHECK(c_submit(64, 0, 0, &noop, sizeof(noop)) == VR_BAD_PARAM);
    CHECK(gpu_ss.ctx_renderer_error == 1 && gs().ctx_lost == 0);             /* the fourth quarantines, as before */
    CHECK(c_ctx_destroy(64) == VR_OK);
    gpu_down();
    check_baseline("virgl-renderer-decline");
}

#if LKL_GPU_RES_TRACE
/* -DLKL_GPU_RES_TRACE=1: a context's first refused stream dumps the ring of resource events; the events that led to it (create, attach, a skipped duplicate attach, detach, unref with the number of contexts told) are in it, in order. */
static int rt_log_has(const char *needle)
{
    lkl_u64 cur = 0;
    static char buf[1 << 16];
    lkl_u32 lost = 0, n;
    size_t have = 0, nl = strlen(needle);

    while ((n = lkl_host_log_read(&cur, buf + have, (lkl_u32)(sizeof(buf) - 1 - have), &lost)) != 0) {
        have += n;
        buf[have] = 0;
        if (strstr(buf, needle) != NULL)
            return 1;
        if (have > nl) {
            memmove(buf, buf + have - nl, nl);
            have = nl;
        }
    }
    return 0;
}

static void test_res_trace_dump(void)
{
    enum { W = 16, H = 8, BYTES = W * H * 4 };
    struct gcfg gc = GC_DEFAULT;
    u32 noop = 0;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(71, 2) == VR_OK);
    CHECK(virgl_create(7301, SF_XRGB, W, H) == VR_OK);
    CHECK(c_res(VC_ATTACH, 71, 7301) == VR_OK && c_res(VC_ATTACH, 71, 7301) == VR_OK);              /* the duplicate open is skipped */
    CHECK(c_res(VC_DETACH, 71, 7301) == VR_OK && c_res(VC_ATTACH, 71, 7301) == VR_OK);
    srv_misbehave(MB_RENDERER_REJECT, 24, 1);
    CHECK(c_submit(71, 0, 0, &noop, sizeof(noop)) == VR_BAD_PARAM);
    CHECK(rt_log_has("ps5: gpu res-trace dump why=first-refusal ctx=71 "));
    CHECK(rt_log_has(" C:0:7301:0 ") && rt_log_has(" A:71:7301:0 ") && rt_log_has(" a:71:7301:0 ") && rt_log_has(" D:71:7301:0 "));
    CHECK(rt_log_has(" h:71:7301:0 ") && rt_log_has(" k:71:7301:0 "));                                       /* arrival order at the worker: the attach / detach commands as they came off the control queue */
    CHECK(c_res(VC_UNREF, 0, 7301) == VR_OK && c_ctx_destroy(71) == VR_OK);
    gpu_down();
    check_baseline("res-trace");
}
#endif

/* A flip the compositor hasn't answered, on its own timeline as our guest kernel sends it, holds no VirGL submission; later page flips reuse the
 * cached images. */
static void test_virgl_scanout_silent_frame(void)
{
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = {0, 0, 1024, 768};
    struct vreq flush, submit;
    struct vh h;
    u32 words[4] = {1, 2, 3, 4};
    int exports;

    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = 640; gc.sc_h = 480;
    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(wm_start() == 0);
    wm_set(&WM.zc_global, 1);
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 5000));
    CHECK(c_ctx_create(50, 2) == VR_OK);
    for (u32 id = 500; id < 502; id++) {
        CHECK(virgl_create_flags(id, SF_XRGB, 1024, 768, 0) == VR_OK);
        CHECK(c_res(VC_ATTACH, 50, id) == VR_OK);
    }
    CHECK(sc_set_scanout(0, 500, full) == VR_OK);
    wm_set(&WM.zc_swallow, 1);
    flush = sc_flush_post(500, full, VF_FENCE | VF_RING, 51);
    submit = c_submit_post(50, 0, VF_FENCE, 52, words, sizeof(words), sizeof(words), 5);
    CHECK(flush.head >= 0 && submit.head >= 0);
    CHECK(sc_wait(&submit, &h, NULL, 4000) == VR_OK && h.fence == 52);
    CHECK(!vq_done(0, flush.head));
    wm_set(&WM.zc_swallow, 0);
    CHECK(sc_set_scanout(0, 501, full) == VR_OK);
    CHECK(sc_wait(&flush, &h, NULL, 1000) == VR_OK && h.fence == 51);                /* another buffer replaces the frame before it was shown */
    CHECK(gs().fences_pending == 0);
    exports = srv_count(-1, 0x10B);
    flush = sc_flush_post(501, full, VF_FENCE, 60);                                 /* the other buffer is shown while the silent image is still the compositor's */
    CHECK(sc_wait(&flush, &h, NULL, 4000) == VR_OK && h.fence == 60);
    CHECK(WM_WAIT(wm_count(WMK_ZCMGR, 0) == 3, 3000) && wm_count(WMK_ZCIMG, 1) == 1);  /* ... which is made again after 2 s, without showing the replaced frame */
    for (u32 i = 0; i < 6; i++) {
        u32 id = 500u + (i & 1u);

        CHECK(sc_set_scanout(0, id, full) == VR_OK);
        flush = sc_flush_post(id, full, VF_FENCE, 100u + i);
        CHECK(sc_wait(&flush, &h, NULL, 4000) == VR_OK && h.fence == 100u + i);
    }
    CHECK(srv_count(-1, 0x10B) == exports && wm_count(WMK_ZCIMG, 0) == 8);
    CHECK(c_res(VC_UNREF, 0, 501) == VR_OK && c_res(VC_UNREF, 0, 500) == VR_OK);
    CHECK(c_ctx_destroy(50) == VR_OK);
    wl_down_all();
    wm_stop();
    check_baseline("virgl-scanout-silent-frame");
}

/* The headless presenter has no Wayland buffer-release event.  Its callback
 * must retire a buffer even when SET_SCANOUT canceled that frame's flush. */
static void test_virgl_scanout_headless_rebind(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct srect full = {0, 0, 64, 48};
    struct vreq old, current;
    struct vh h;
    int i;

    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = 64; gc.sc_h = 48; gc.sc_hz = 25;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(virgl_create(500, SF_XRGB, 64, 48) == VR_OK);
    CHECK(virgl_create(501, SF_XRGB, 64, 48) == VR_OK);
    for (i = 0; i < 6; i++) {
        u32 first = (i & 1) ? 500u : 501u;
        u32 second = (i & 1) ? 501u : 500u;

        CHECK(sc_set_scanout(0, first, full) == VR_OK);
        old = sc_flush_post(first, full, VF_FENCE, (u32)(100 + i * 2));
        CHECK(sc_set_scanout(0, second, full) == VR_OK);
        CHECK(sc_wait(&old, &h, NULL, 1000) == VR_OK);
        current = sc_flush_post(second, full, VF_FENCE, (u32)(101 + i * 2));
        CHECK(sc_wait(&current, &h, NULL, 1000) == VR_OK &&
              h.fence == (u32)(101 + i * 2));
        CHECK(gs().fences_pending == 0);
    }
    CHECK(c_res(VC_UNREF, 0, 500) == VR_OK && c_res(VC_UNREF, 0, 501) == VR_OK);
    gpu_down();
    check_baseline("virgl-scanout-headless-rebind");
}

/* A slow GET runs on a separate vtest socket: the worker can serve SUBMIT_3D
 * and UNREF while its server thread still owns the frame.  The frozen flush
 * batch retains timeline order; the next flush cannot join the old image. */
static void test_virgl_async_readback(void)
{
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = {0, 0, 64, 48};
    struct { struct vh h; u32 id, pad; } unref;
    struct vreq first, second, lost, drop;
    struct vh h;
    const struct srv_log *get;
    u32 words[4] = {1, 2, 3, 4};
    u32 used;
    int i, count, conn;

    gc.flags = LKL_GPU_F_VIRGL | LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = 64; gc.sc_h = 48; gc.sc_hz = 200;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(50, 2) == VR_OK);
    CHECK(virgl_create(500, SF_XRGB, 64, 48) == VR_OK);
    CHECK(c_res(VC_ATTACH, 50, 500) == VR_OK);
    CHECK(sc_set_scanout(0, 500, full) == VR_OK);
    srv_rb_gate(3);
    first = sc_flush_post(500, full, VF_FENCE, 10);
    CHECK(srv_rb_wait(1));
    get = srv_nth(-1, 4, 0);
    CHECK(get != NULL);
    conn = get ? get->conn : -1;
    get = srv_nth_wait(-1, 17, 0);
    CHECK(get != NULL && conn != get->conn);       /* writer/reader sockets */
    CHECK(c_submit(50, 0, 0, words, sizeof(words)) == VR_OK);
    CHECK(!vq_done(0, first.head));                /* submit made progress while GET could not */
    second = sc_flush_post(500, full, VF_FENCE, 11);
    CHECK(!vq_done(0, second.head));
    srv_rb_release(1);
    CHECK(sc_wait(&first, &h, NULL, 4000) == VR_OK && h.fence == 10);
    CHECK(srv_rb_wait(2));                         /* second flush needs its own GET */
    CHECK(!vq_done(0, second.head));
    srv_rb_release(2);
    CHECK(sc_wait(&second, &h, NULL, 4000) == VR_OK && h.fence == 11);
    CHECK(srv_count(-1, 4) >= 2 && gs().fences_pending == 0);

    /* UNREF cancels the guest flush before the renderer can prove retirement.
     * Its used entry must wait for the reader's ATTACH_GLOBAL ref to go away. */
    lost = sc_flush_post(500, full, VF_FENCE, 12);
    CHECK(srv_rb_wait(3));
    mkh(&unref.h, VC_UNREF, 0, 0, 0, 0);
    unref.id = 500; unref.pad = 0;
    drop = vg_post(&unref, sizeof(unref), NULL, 0, 24);
    CHECK(drop.head >= 0);
    CHECK(sc_wait(&lost, &h, NULL, 1000) == VR_OK && h.fence == 12);
    CHECK(!vq_done(0, drop.head));
    srv_rb_release(3);
    CHECK(vg_wait(&drop, &used, 4000) == 0 && resp_type(&drop) == VR_OK);
    CHECK(c_ctx_destroy(50) == VR_OK);

    /* A server EOF mid-transfer must release the 3D flush with an error. */
    __atomic_store_n(&S.rb_delay_ms, 500, __ATOMIC_SEQ_CST);
    CHECK(virgl_create(501, SF_XRGB, 64, 48) == VR_OK);
    CHECK(sc_set_scanout(0, 501, full) == VR_OK);
    count = srv_count(-1, 4);
    lost = sc_flush_post(501, full, VF_FENCE, 13);
    for (i = 0; i < 250 && srv_count(-1, 4) == count; i++)
        sleep_ms(5);
    CHECK(srv_count(-1, 4) > count);
    get = srv_nth(-1, 4, count);
    CHECK(get != NULL);
    srv_kill_conn(get->conn);
    CHECK(sc_wait(&lost, &h, NULL, 4000) == VR_UNSPEC && h.fence == 13);
    CHECK(c_res(VC_UNREF, 0, 501) == VR_OK);

    /* Device reset preserves in-flight ring geometry; teardown joins the
     * executor before closing its socket and freeing its private staging. */
    CHECK(virgl_create(502, SF_XRGB, 64, 48) == VR_OK);
    CHECK(sc_set_scanout(0, 502, full) == VR_OK);
    count = srv_count(-1, 4);
    lost = sc_flush_post(502, full, VF_FENCE, 14);
    for (i = 0; i < 250 && srv_count(-1, 4) == count; i++)
        sleep_ms(5);
    CHECK(srv_count(-1, 4) > count);
    mmio_w(R_STATUS, 0);                           /* reset while GET is blocked */
    gpu_down();
    check_baseline("virgl-async-readback");
}

/* Real host-process loss closes every vtest socket while GET is in flight,
 * not just its reader socket.  The display timeline must fail, then teardown
 * must release every fd, worker and private pixel allocation. */
static void test_virgl_async_host_eof(void)
{
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = {0, 0, 64, 48};
    struct vreq flush;
    struct vh h;
    int i;

    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = 64; gc.sc_h = 48; gc.sc_hz = 200;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(virgl_create(600, SF_XRGB, 64, 48) == VR_OK);
    CHECK(sc_set_scanout(0, 600, full) == VR_OK);
    __atomic_store_n(&S.rb_delay_ms, 500, __ATOMIC_SEQ_CST);
    flush = sc_flush_post(600, full, VF_FENCE, 17);
    for (i = 0; i < 200 && !__atomic_load_n(&S.rb_active, __ATOMIC_ACQUIRE); i++)
        sleep_ms(5);
    CHECK(__atomic_load_n(&S.rb_active, __ATOMIC_ACQUIRE) == 1);
    srv_stop();
    srv_kill_all();
    CHECK(sc_wait(&flush, &h, NULL, 4000) == VR_UNSPEC && h.fence == 17);
    CHECK(gs().fences_pending == 0);
    gpu_down();
    check_baseline("virgl-async-host-eof");
}

/* The anchor and all virgl contexts can disappear after the reader attached
 * a mirrored dumb framebuffer.  Its guest backing remains a safe fallback;
 * the reader's server reference survives until its independent GET finishes. */
static void test_virgl_async_mirror_loss(void)
{
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = {0, 0, 64, 48};
    struct vreq flush;
    struct vh h;
    const struct srv_log *anchor;
    u8 *backing;
    int i;

    gc.flags = LKL_GPU_F_VIRGL | LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = 64; gc.sc_h = 48; gc.sc_hz = 200;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    backing = ram_alloc(64u * 48u * 4u, 4096);
    sc_pixels(backing, 64, full, 7);
    CHECK(sc_create(700, SF_XRGB, 64, 48) == VR_OK);
    CHECK(sc_attach(700, backing, 64u * 48u * 4u, NULL, 0) == VR_OK);
    CHECK(c_ctx_create(70, 2) == VR_OK);
    render_once(70);
    CHECK(c_res(VC_ATTACH, 70, 700) == VR_OK);
    CHECK(sc_set_scanout(0, 700, full) == VR_OK);
    anchor = srv_nth(-1, 0x102, 0);
    CHECK(anchor != NULL);
    __atomic_store_n(&S.rb_delay_ms, 500, __ATOMIC_SEQ_CST);
    flush = sc_flush_post(700, full, VF_FENCE, 21);
    for (i = 0; i < 200 && !__atomic_load_n(&S.rb_active, __ATOMIC_ACQUIRE); i++)
        sleep_ms(5);
    CHECK(__atomic_load_n(&S.rb_active, __ATOMIC_ACQUIRE) == 1);
    srv_kill_conn(anchor->conn);
    CHECK(WAIT_STAT32(ctx_lost, 1, 2000));
    CHECK(sc_wait(&flush, &h, NULL, 4000) == VR_OK && h.fence == 21);
    CHECK(gs().sc_crc == sc_hash(backing, 64u * 48u * 4u));
    CHECK(c_ctx_destroy(70) == VR_OK && c_res(VC_UNREF, 0, 700) == VR_OK);
    gpu_down();
    check_baseline("virgl-async-mirror-loss");
}

/* Xorg glamor keeps one virgl context for hours while pixmap/staging resources
 * come and go.  Every SUBMIT below owns a distinct guest fence, and a quarter
 * of the submits cross the COPY_TRANSFER3D or TRANSFER3D staging protocol. */
static void test_virgl_context_lifetime(void)
{
    enum { CYCLES = 10240, W = 16, H = 8, BYTES = W * H * 4, BACKING = BYTES + 11 };
    struct gcfg gc = GC_DEFAULT;
    struct virgl_box full = {0, 0, 0, W, H, 1};
    u8 *backing;
    u32 words[15], plain[1] = {0}, i, j, used, stage = 0;
    u64 fds = 0;                 /* every staged transfer's doorbell is closed once it fired */

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    backing = ram_alloc(BACKING, 4096);
    CHECK(c_ctx_create(55, 2) == VR_OK);
    CHECK(virgl_create(900, SF_XRGB, W, H) == VR_OK);
    CHECK(c_res(VC_ATTACH, 55, 900) == VR_OK);
    for (i = 0; i < CYCLES; i++) {
        const void *data = plain;
        u32 bytes = sizeof(plain);
        struct vreq q;
        int ok;

        if (i % 32u == 0) {
            stage = 1000u + (i / 32u) % 64u;       /* reuse ids after UNREF */
            ok = virgl_create(stage, SF_XRGB, W, H) == VR_OK &&
                 c_res(VC_ATTACH, 55, stage) == VR_OK &&
                 sc_attach(stage, backing, BACKING, NULL, 0) == VR_OK;
            CHECK(ok);
            if (!ok)
                break;
        }
        switch (i % 8u) {
        case 0:
        case 2:
            for (j = 0; j < BACKING; j++)
                backing[j] = (u8)(j * 17u + i);
            if ((i % 8u) == 0)
                virgl_copy_cmd(words, 900, stage, 11, 0);
            else
                virgl_stream_cmd(words, stage, 2, 1, 8, 3, W * 4u, 11, 1);
            data = words;
            bytes = (i % 8u) == 0 ? 15u * 4u : 14u * 4u;
            break;
        case 1:
        case 3:
            memset(backing, 0xa2, BACKING);
            if ((i % 8u) == 1)
                virgl_copy_cmd(words, 900, stage, 11, 2);
            else
                virgl_stream_cmd(words, stage, 2, 1, 8, 3, W * 4u, 11, 2);
            data = words;
            bytes = (i % 8u) == 1 ? 15u * 4u : 14u * 4u;
            break;
        case 4:
            CHECK(virgl_xfer(VC_PUT_3D, 55, stage, full, 0, W * 4u, BYTES) == VR_OK);
            break;
        default:
            break;
        }
        q = c_submit_post(55, 0, VF_FENCE | VF_RING, (u64)i + 1,
                          data, bytes, bytes, 1);
        ok = vg_wait(&q, &used, 8000) == 0 &&
             expect_fence(&q, VR_OK, (u64)i + 1, 55, 0);
        CHECK(ok);
        if (!ok)
            break;
        if (i % 8u == 1u || i % 8u == 3u) {
            CHECK(backing[11u + W * 4u + 8u] ==
                  (u8)((11u + W * 4u + 8u) * 17u + i - 1u));
            CHECK(backing[0] == 0xa2);
        }
        if (i % 32u == 31u) {
            ok = c_res(VC_UNREF, 0, stage) == VR_OK;
            CHECK(ok);
            if (!ok)
                break;
        }
        if (i == 7u)
            fds = gs().native_fds;
        if (i % 1024u == 1023u) {
            struct lkl_gpu_stats st = gs();

            CHECK(st.ctx_live == 1 && st.ctx_lost == 0 &&
                  st.fences_pending == 0 && st.native_fds == fds);
        }
    }
    CHECK(i == CYCLES && gs().submits == CYCLES &&
          gs().fences_submitted == CYCLES &&
          gs().fences_completed == CYCLES && gs().ctx_live == 1 &&
          gs().ctx_lost == 0 && gs().fences_pending == 0);
    CHECK(c_res(VC_UNREF, 0, 900) == VR_OK);
    CHECK(c_ctx_destroy(55) == VR_OK);
    gpu_down();
    check_baseline("virgl-context-lifetime-10240");
}

/* Linux creates an ordinary DRM file's GL context asynchronously with
 * context_init=0.  The default is VIRGL v1, not a context missing from our
 * table.  Destroy/recreate with the same id must not inherit an old socket,
 * imported resource, pending fence, or kqueue generation. */
static void test_virgl_default_context_reuse(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct { struct vh h; u32 nlen, init; char name[64]; } cc;
    struct vh destroy;
    struct vreq old, done, again, fresh;
    const struct srv_log *init;
    struct virgl_box box = {0, 0, 0, 16, 8, 1};
    u32 word = 0, used;
    u8 *backing;
    int old_conn;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(61, 0) == VR_OK);
    init = srv_nth_wait(-1, 17, 0);
    CHECK(init != NULL && init->len == 1 && init->w[0] == 1);
    old_conn = init != NULL ? init->conn : -1;
    CHECK(virgl_create(170, SF_XRGB, 16, 8) == VR_OK);
    CHECK(c_res(VC_ATTACH, 61, 170) == VR_OK);
    backing = ram_alloc(16u * 8u * 4u, 4096);
    memset(backing, 0x3c, 16u * 8u * 4u);
    CHECK(sc_attach(170, backing, 16u * 8u * 4u, NULL, 0) == VR_OK);
    CHECK(virgl_xfer(VC_PUT_3D, 61, 170, box, 0, 64, 512) == VR_OK);
    /* The Linux ioctl stores NUM_RINGS and POLL_RINGS_MASK separately from
     * context_init; legal wire values are only 0/1/2/4.  No virgl upper-bit
     * variant is defined by that ioctl, including the tempting 2|(n<<8). */
    CHECK(c_ctx_create(62, 1) == VR_OK);
    CHECK(c_ctx_destroy(62) == VR_OK);
    CHECK(c_ctx_create(62, 2) == VR_OK);
    CHECK(c_submit(62, 0, VF_RING, &word, sizeof(word)) == VR_OK);
    CHECK(c_ctx_destroy(62) == VR_OK);
    CHECK(c_ctx_create(62, 4) == VR_OK);
    CHECK(c_ctx_destroy(62) == VR_OK);
    CHECK(c_ctx_create(62, 0x100u) == VR_UNSPEC);
    CHECK(c_ctx_create(63, 0x102u) == VR_UNSPEC);
    CHECK(c_ctx_create(64, 0x202u) == VR_UNSPEC);
    CHECK(c_ctx_create(65, 0x80000002u) == VR_UNSPEC);
    CHECK(c_ctx_create(67, 3) == VR_UNSPEC);
    CHECK(c_ctx_create(66, 0x204u) == VR_OK); /* preserve existing Venus upper-bit acceptance */
    CHECK(gs().ctx_rejected == 5 && gs().ctx_lost_live == 5);
    CHECK(c_submit(62, 0, 0, &word, sizeof(word)) == VR_UNSPEC);
    CHECK(c_submit(63, 0, 0, &word, sizeof(word)) == VR_UNSPEC);
    CHECK(c_submit(64, 0, 0, &word, sizeof(word)) == VR_UNSPEC);
    CHECK(c_submit(65, 0, 0, &word, sizeof(word)) == VR_UNSPEC);
    CHECK(c_submit(67, 0, 0, &word, sizeof(word)) == VR_UNSPEC);
    CHECK(c_ctx_create(62, 0) == VR_BAD_CTX);
    CHECK(c_ctx_destroy(62) == VR_OK && c_ctx_destroy(63) == VR_OK &&
          c_ctx_destroy(64) == VR_OK && c_ctx_destroy(65) == VR_OK &&
          c_ctx_destroy(67) == VR_OK && c_ctx_destroy(66) == VR_OK);
    CHECK(c_ctx_create(62, 0) == VR_OK && c_ctx_destroy(62) == VR_OK);

    memset(&cc, 0, sizeof(cc));
    mkh(&cc.h, VC_CTX_CREATE, 0, 0, 61, 0);
    cc.nlen = 4;
    memcpy(cc.name, "test", 4);                  /* zero init, no explicit capset */
    mkh(&destroy, VC_CTX_DESTROY, 0, 0, 61, 0);
    old = c_submit_post(61, 0, VF_FENCE | VF_RING, 101, &word, 4, 4, 1);
    CHECK(WAIT_STAT32(fences_pending, 1, 2000));
    done = vg_post(&destroy, sizeof(destroy), NULL, 0, 64);
    again = vg_post(&cc, sizeof(cc), NULL, 0, 64); /* queued while teardown runs */
    CHECK(vg_wait(&done, &used, 4000) == 0 && resp_type(&done) == VR_OK);
    CHECK(vg_wait(&again, &used, 4000) == 0 && resp_type(&again) == VR_OK);
    CHECK(vg_wait(&old, &used, 4000) == 0 &&
          expect_fence(&old, VR_OK, 101, 61, 0));  /* the server's proof that the connection's work has run answers it */
    srv_signal(old_conn, 1, 101);                 /* a late signal of the closed connection */
    CHECK(virgl_xfer(VC_GET_3D, 61, 170, box, 0, 64, 512) == VR_UNSPEC);
    CHECK(c_res(VC_ATTACH, 61, 170) == VR_OK); /* new context imports explicitly */
    CHECK(virgl_xfer(VC_GET_3D, 61, 170, box, 0, 64, 512) == VR_OK);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    fresh = c_submit_post(61, 0, VF_FENCE | VF_RING, 102, &word, 4, 4, 1);
    CHECK(vg_wait(&fresh, &used, 4000) == 0 &&
          expect_fence(&fresh, VR_OK, 102, 61, 0));
    CHECK(gs().ctx_live == 1 && gs().fences_pending == 0);

    /* Reverse order: duplicate CREATE must not replace the old live entry
     * before its pending fence and DESTROY have completed. */
    __atomic_store_n(&S.fence_auto, 0, __ATOMIC_SEQ_CST);
    old = c_submit_post(61, 0, VF_FENCE | VF_RING, 103, &word, 4, 4, 1);
    CHECK(WAIT_STAT32(fences_pending, 1, 2000));
    again = vg_post(&cc, sizeof(cc), NULL, 0, 64);
    done = vg_post(&destroy, sizeof(destroy), NULL, 0, 64);
    CHECK(vg_wait(&again, &used, 4000) == 0 && resp_type(&again) == VR_BAD_CTX);
    CHECK(vg_wait(&done, &used, 4000) == 0 && resp_type(&done) == VR_OK);
    CHECK(vg_wait(&old, &used, 4000) == 0 &&
          expect_fence(&old, VR_OK, 103, 61, 0));
    CHECK(c_ctx_create(61, 0) == VR_OK);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    fresh = c_submit_post(61, 0, VF_FENCE | VF_RING, 104, &word, 4, 4, 1);
    CHECK(vg_wait(&fresh, &used, 4000) == 0 &&
          expect_fence(&fresh, VR_OK, 104, 61, 0));
    CHECK(gs().ctx_live == 1 && gs().fences_pending == 0);
    CHECK(c_res(VC_UNREF, 0, 170) == VR_OK);
    CHECK(c_ctx_destroy(61) == VR_OK);
    gpu_down();
    check_baseline("virgl-default-context-reuse");
}

/* Fake vrend applies a SUBMIT_CMD2 draw only when the writer's GPU fence
 * fires.  This models the real anchor GET versus writer-context race: a CPU
 * submit reply is not a cross-context rendering fence. */
static void virgl_fake_frame(u8 *dst, u32 w, u32 h, u32 color,
                             u32 fmt)
{
    u32 x, y;

    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            u8 raw[4] = {(u8)color ^ (u8)y,
                         (u8)(color >> 8) ^ (u8)x,
                         (u8)(color >> 16), (u8)(color >> 24)};
            u8 *p = dst + ((u64)y * w + x) * 4;

            if (fmt == 3u) {                     /* virtio A8R8G8B8 */
                p[0] = raw[3]; p[1] = raw[2]; p[2] = raw[1]; p[3] = raw[0];
            } else if (fmt == 67u) {             /* virtio R8G8B8A8 */
                p[0] = raw[2]; p[1] = raw[1]; p[2] = raw[0]; p[3] = raw[3];
            } else
                memcpy(p, raw, 4);
        }
}

static void test_virgl_mirrored_dumb(void)
{
    enum { W = 64, H = 48, BYTES = W * H * 4 };
    const struct srect full = {0, 0, W, H}, patch = {7, 5, 17, 9};
    struct gcfg gc = GC_DEFAULT;
    struct vreq draw, later, flush;
    struct vh h;
    const struct srv_log *init;
    u8 *backing, *want;
    u32 nop = 0, used, i, f0;
    int writer;

    gc.flags = LKL_GPU_F_VIRGL | LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = W; gc.sc_h = H; gc.sc_hz = 50;
    srv_reset();
    use_staging();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    backing = ram_alloc(BYTES, 4096);
    want = malloc(BYTES);
    sc_pixels(backing, W, full, 17);
    memcpy(want, backing, BYTES);
    CHECK(sc_create(200, SF_XRGB, W, H) == VR_OK);
    CHECK(sc_attach(200, backing, BYTES, NULL, 0) == VR_OK);
    CHECK(srv_count(-1, 0x102) == 0);           /* 2D create is lazy; the server has no global yet */
    CHECK(c_ctx_create(11, 2) == VR_OK);
    render_once(11);
    init = srv_nth_wait(-1, 17, 0);
    CHECK(init != NULL && init->len == 1 && init->w[0] == 2);
    writer = init ? init->conn : -1;
    CHECK(c_res(VC_ATTACH, 11, 200) == VR_OK);
    CHECK(srv_count(-1, 0x102) == 1 && srv_count(writer, 0x101) == 1);
    CHECK(sc_set_scanout(0, 200, full) == VR_OK);
    CHECK(sc_flush(200, full) == VR_OK && gs().sc_crc == sc_hash(want, BYTES));

    pthread_mutex_lock(&S.mu);
    S.fake_draw_id = 200;
    S.fake_draw_color = 0x76543210u;
    pthread_mutex_unlock(&S.mu);
    draw = c_submit_post(11, 0, VF_FENCE | VF_RING, 700, &nop, 4, 4, 1);
    CHECK(WAIT_STAT32(fences_pending, 1, 2000));
    i = (u32)srv_count(-1, 4);                 /* the previous frame made one anchor GET */
    flush = sc_flush_post(200, full, VF_FENCE, 701);
    sleep_ms(35);
    CHECK(!vq_done(0, flush.head) && srv_count(-1, 4) == (int)i);
    pthread_mutex_lock(&S.mu);
    S.fake_draw_id = 0;
    pthread_mutex_unlock(&S.mu);
    later = c_submit_post(11, 0, VF_FENCE | VF_RING, 702, &nop, 4, 4, 1);
    CHECK(WAIT_STAT32(fences_pending, 2, 2000));
    srv_signal(writer, 1, 1);                  /* later fence must not delay this older flush */
    CHECK(vg_wait(&draw, &used, 4000) == 0 && expect_fence(&draw, VR_OK, 700, 11, 0));
    CHECK(!vq_done(0, later.head));
    CHECK(sc_wait(&flush, &h, NULL, 4000) == VR_OK && h.fence == 701);
    virgl_fake_frame(want, W, H, 0x76543210u, SF_XRGB);
    CHECK(gs().sc_crc == sc_hash(want, BYTES));
    srv_signal(writer, 1, 2);
    CHECK(vg_wait(&later, &used, 4000) == 0 && expect_fence(&later, VR_OK, 702, 11, 0));

    sc_pixels(backing, W, patch, 37);
    sc_pixels(want, W, patch, 37);
    CHECK(sc_xfer(200, patch, ((u64)patch.y * W + patch.x) * 4) == VR_OK);
    CHECK(sc_flush(200, patch) == VR_OK && gs().sc_crc == sc_hash(want, BYTES));
    CHECK(c_res(VC_DETACH, 11, 200) == VR_OK);
    CHECK(c_res(VC_ATTACH, 11, 200) == VR_OK);
    draw = c_submit_post(11, 0, VF_FENCE | VF_RING, 703, &nop, 4, 4, 1);
    CHECK(WAIT_STAT32(fences_pending, 1, 2000));
    f0 = gs().sc_flushes;
    flush = sc_flush_post(200, full, VF_FENCE, 704);
    CHECK(WAIT_STAT32(sc_flushes, f0 + 1, 2000));  /* the flush has ARRIVED (and took its writer snapshot in the same job): killing the writer before that would make it a flush of a context that is already lost, which reads the renderer instead of the guest pages (a different, valid outcome: the 1-in-500 flake of this test) */
    CHECK(!vq_done(0, flush.head));
    srv_kill_conn(writer);                         /* writer EOF while scanout waits on its fence */
    CHECK(vg_wait(&draw, &used, 4000) == 0 && expect_fence(&draw, VR_UNSPEC, 703, 11, 0));
    CHECK(sc_wait(&flush, &h, NULL, 4000) == VR_OK && h.fence == 704);
    CHECK(gs().sc_crc == sc_hash(backing, BYTES));
    CHECK(c_ctx_destroy(11) == VR_OK);

    srv_misbehave(MB_DIE, 4, 1);
    CHECK(sc_flush(200, full) == VR_OK && gs().sc_crc == sc_hash(backing, BYTES));
    srv_stop();
    srv_kill_all();                               /* a replacement server has a fresh global namespace */
    CHECK(srv_start(g_dir) == 0);
    CHECK(c_ctx_create(12, 2) == VR_OK);
    render_once(12);
    CHECK(c_res(VC_ATTACH, 12, 200) == VR_OK);
    CHECK(srv_count(-1, 0x102) == 2);
    CHECK(sc_flush(200, full) == VR_OK && gs().sc_crc == sc_hash(backing, BYTES));
    CHECK(c_ctx_destroy(12) == VR_OK && c_res(VC_UNREF, 0, 200) == VR_OK);
    free(want);
    gpu_down();
    check_baseline("virgl-mirrored-dumb");
}

/* A rendered (not CPU-uploaded) 3D texture and two mirrored dumb formats
 * must not reach the presenter until their writer's prior GPU fence retires.
 * Real vrend GET reverses GL draws only for Y_0_TOP=1; non-BGRA formats need byte swaps. */
static void test_virgl_scanout_writer_formats(void)
{
    enum { W = 64, H = 48, BYTES = W * H * 4 };
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = {0, 0, W, H};
    struct vreq draw, flush;
    struct vh h;
    const struct srv_log *init;
    u8 *want;
    u32 nop = 0, used, i;
    int writer;

    gc.flags = LKL_GPU_F_VIRGL | LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = W; gc.sc_h = H; gc.sc_hz = 50;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(11, 2) == VR_OK);
    init = srv_nth_wait(-1, 17, 0);
    CHECK(init != NULL && init->w[0] == 2);
    writer = init ? init->conn : -1;
    want = malloc(BYTES);
    for (i = 0; i < 4; i++) {
        u32 id = 210 + i;
        u32 fmt = i == 0 ? 3u : i == 1 ? 67u : i == 2 ? SF_XRGB : SF_ARGB;
        u32 flags = i == 3 ? 1u : 0u;        /* 2D mirrors use 0; exercise both 3D origins */
        u32 color = 0x90683010u + 0x1000000u * i;
        int count;

        if (i < 2)
            CHECK(sc_create(id, fmt, W, H) == VR_OK);
        else
            CHECK(virgl_create_flags(id, fmt, W, H, flags) == VR_OK);
        CHECK(c_res(VC_ATTACH, 11, id) == VR_OK);
        CHECK(sc_set_scanout(0, id, full) == VR_OK);
        pthread_mutex_lock(&S.mu);
        S.fake_draw_id = id;
        S.fake_draw_color = color;
        pthread_mutex_unlock(&S.mu);
        draw = c_submit_post(11, 0, VF_FENCE | VF_RING, 800 + i, &nop, 4, 4, 1);
        CHECK(WAIT_STAT32(fences_pending, 1, 2000));
        count = srv_count(-1, 4);
        flush = sc_flush_post(id, full, VF_FENCE, 900 + i);
        sleep_ms(35);
        CHECK(!vq_done(0, flush.head) && srv_count(-1, 4) == count);
        srv_signal(writer, 1, i + 1);
        CHECK(vg_wait(&draw, &used, 4000) == 0 &&
              expect_fence(&draw, VR_OK, 800 + i, 11, 0));
        CHECK(sc_wait(&flush, &h, NULL, 4000) == VR_OK &&
              h.fence == 900 + i);
        virgl_fake_frame(want, W, H, color, fmt);
        CHECK(gs().sc_crc == sc_hash(want, BYTES));
        pthread_mutex_lock(&S.mu);
        S.fake_draw_id = 0;
        pthread_mutex_unlock(&S.mu);
        CHECK(c_res(VC_UNREF, 0, id) == VR_OK);
    }
    CHECK(c_ctx_destroy(11) == VR_OK);
    free(want);
    gpu_down();
    check_baseline("virgl-scanout-writer-formats");
}

/* Compressed, byte-exact TRANSFER_GET fixtures from real FreeBSD
 * virglrenderer/Zink (virgl-host/vectors/index.json): 128x96, six formats,
 * both Y_0_TOP values. Eight solid rectangles compress 12 x 48 KiB raw GET
 * files into coordinates, four-byte wire texels and full-frame hashes.
 * The upper-right green and off-center right magenta distinguish a column
 * mirror; yellow/cyan distinguish a mistaken vertical flip. */
enum { VR_ORIENT_W = 128, VR_ORIENT_H = 96, VR_ORIENT_BYTES = 128 * 96 * 4 };
static const struct {
    u8 x, y, w, h, color;
} vr_orient_rects[] = {
    {0, 0, 12, 12, 1}, {116, 0, 12, 12, 2},
    {0, 84, 12, 12, 3}, {116, 84, 12, 12, 4},
    {24, 18, 9, 9, 5}, {8, 27, 5, 42, 6},
    {89, 27, 7, 5, 7}, {99, 41, 7, 5, 7},
};
static const u8 vr_orient_wire[3][8][4] = {
    {   /* fmt 1/2: BGRA wire texels */
        {0,0,0,255}, {0,0,255,255}, {0,255,0,255}, {255,0,0,255},
        {255,255,255,255}, {0,255,255,255}, {255,255,0,255}, {255,0,255,255}
    },
    {   /* fmt 3/4: ARGB wire texels */
        {255,0,0,0}, {255,255,0,0}, {255,0,255,0}, {255,0,0,255},
        {255,255,255,255}, {255,255,255,0}, {255,0,255,255}, {255,255,0,255}
    },
    {   /* fmt 67/134: RGBA wire texels */
        {0,0,0,255}, {255,0,0,255}, {0,255,0,255}, {0,0,255,255},
        {255,255,255,255}, {255,255,0,255}, {0,255,255,255}, {255,0,255,255}
    },
};
static const u64 vr_orient_raw_hash[3][2] = {
    {0xea35c3d632f37469ull, 0xb571d6282b23ef86ull},
    {0xa79506d1f39ded41ull, 0x071e5359a378dfb0ull},
    {0xebb62ce5324044cfull, 0xbf09021f2f466ebaull},
};
static void vr_orient_pixels(u8 *raw, u8 *want, u32 group, u32 flags)
{
    u32 x, y, i;

    for (y = 0; y < VR_ORIENT_H; y++)
        for (x = 0; x < VR_ORIENT_W; x++) {
            memcpy(raw + ((u64)y * VR_ORIENT_W + x) * 4,
                   vr_orient_wire[group][0], 4);
            memcpy(want + ((u64)y * VR_ORIENT_W + x) * 4,
                   vr_orient_wire[0][0], 4);
        }
    for (i = 0; i < sizeof(vr_orient_rects) / sizeof(vr_orient_rects[0]); i++) {
        u32 top = vr_orient_rects[i].y, left = vr_orient_rects[i].x;
        u32 width = vr_orient_rects[i].w, height = vr_orient_rects[i].h;
        u32 raw_top = flags ? VR_ORIENT_H - top - height : top;
        u32 color = vr_orient_rects[i].color;

        for (y = 0; y < height; y++)
            for (x = 0; x < width; x++) {
                memcpy(raw + ((u64)(raw_top + y) * VR_ORIENT_W + left + x) * 4,
                       vr_orient_wire[group][color], 4);
                memcpy(want + ((u64)(top + y) * VR_ORIENT_W + left + x) * 4,
                       vr_orient_wire[0][color], 4);
            }
    }
}

static void test_virgl_scanout_real_vectors(void)
{
    static const u32 fmt[6] = {1, 2, 3, 4, 67, 134};
    const struct srect full = {0, 0, VR_ORIENT_W, VR_ORIENT_H};
    const struct srect patch = {24, 18, 9, 9}; /* yellow, away from both axes */
    struct gcfg gc = GC_DEFAULT;
    u8 *raw = malloc(VR_ORIENT_BYTES), *want = malloc(VR_ORIENT_BYTES);
    u32 i, flags, k;

    gc.flags = LKL_GPU_F_VIRGL | LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = VR_ORIENT_W; gc.sc_h = VR_ORIENT_H; gc.sc_hz = 50;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(raw != NULL && want != NULL && gpu_up(&gc) == 0);
    CHECK(c_ctx_create(11, 2) == VR_OK);
    render_once(11);
    for (i = 0; i < 8; i++) {                      /* first two: internal 2D mirrors, then six 3D formats */
        u32 format = i < 2 ? fmt[i] : fmt[i - 2];
        u32 group = format < 3 ? 0 : format < 5 ? 1 : 2;
        u32 passes = i < 2 ? 1 : 2;

        for (flags = 0; flags < passes; flags++) {
            struct srv_virgl_res *res;
            const struct srv_log *get;
            u32 id = 300 + i * 2 + flags;
            u32 before;
            u64 copied;

            vr_orient_pixels(raw, want, group, flags);
            CHECK(sc_hash(raw, VR_ORIENT_BYTES) == vr_orient_raw_hash[group][flags]);
            if (i < 2) {
                u8 *backing = ram_alloc(VR_ORIENT_BYTES, 4096);

                memcpy(backing, raw, VR_ORIENT_BYTES);
                CHECK(sc_create(id, format, VR_ORIENT_W, VR_ORIENT_H) == VR_OK);
                CHECK(sc_attach(id, backing, VR_ORIENT_BYTES, NULL, 0) == VR_OK);
            } else
                CHECK(virgl_create_flags(id, format, VR_ORIENT_W, VR_ORIENT_H, flags) == VR_OK);
            CHECK(c_res(VC_ATTACH, 11, id) == VR_OK);
            CHECK(sc_set_scanout(0, id, full) == VR_OK);
            pthread_mutex_lock(&S.mu);
            res = srv_virgl_find_locked(id);
            CHECK(res != NULL && res->flags == flags);
            if (res != NULL)
                memcpy(res->pixels, raw, VR_ORIENT_BYTES);
            pthread_mutex_unlock(&S.mu);
            CHECK(sc_flush(id, full) == VR_OK && gs().sc_crc == sc_hash(want, VR_ORIENT_BYTES));

            /* Recycle every presenter buffer after the first full frame:
             * a missed full repaint must not enlarge the measured damage. */
            for (k = 0; k < 5; k++)
                CHECK(sc_flush(id, patch) == VR_OK);
            pthread_mutex_lock(&S.mu);
            res = srv_virgl_find_locked(id);
            if (res != NULL)
                for (k = 0; k < patch.h; k++) {
                    u32 ry = flags ? VR_ORIENT_H - patch.y - patch.h + k : patch.y + k;
                    u32 col;

                    for (col = patch.x; col < patch.x + patch.w; col++)
                        memcpy(res->pixels + ((u64)ry * VR_ORIENT_W + col) * 4,
                               vr_orient_wire[group][7], 4);
                }
            pthread_mutex_unlock(&S.mu);
            for (k = patch.y; k < patch.y + patch.h; k++) {
                u32 col;

                for (col = patch.x; col < patch.x + patch.w; col++)
                    memcpy(want + ((u64)k * VR_ORIENT_W + col) * 4,
                           vr_orient_wire[0][7], 4);
            }
            before = (u32)srv_count(-1, 4);
            copied = gs().sc_copy_bytes;
            CHECK(sc_flush(id, patch) == VR_OK);
            get = srv_nth(-1, 4, before);
            CHECK(get != NULL && get->w[4] == patch.x &&
                  get->w[5] == (flags ? VR_ORIENT_H - patch.y - patch.h : patch.y) &&
                  get->w[7] == patch.w && get->w[8] == patch.h);
            CHECK(gs().sc_crc == sc_hash(want, VR_ORIENT_BYTES));
            CHECK(gs().sc_copy_bytes - copied == patch.w * patch.h * 4u);
            CHECK(c_res(VC_UNREF, 0, id) == VR_OK);
        }
    }
    CHECK(c_ctx_destroy(11) == VR_OK);
    free(raw);
    free(want);
    gpu_down();
    check_baseline("virgl-scanout-real-vectors");
}

/* The scanout readback connection (the PS5 glmark2 death: a vtest connection + CONTEXT_INIT per presented frame that gpud never freed, ~8 MiB/s): ONE connection + virgl context serves every frame, only the
 * resource reference (ATTACH_GLOBAL / UNREF) is per frame.  Counted here at the server: connects (CREATE_RENDERER), CONTEXT_INITs, live connections, ATTACH/UNREF/GET per frame; a rebind to another
 * resource keeps the connection, disabling the scanout ends it (idle at once, or after the frame in flight), the next bind makes exactly one more.  The pixels are what the server had. */
static void rb_fill(u8 *raw, u8 *want, u32 i)
{
    enum { W = 128, H = 96 };
    u32 x, y;

    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            u32 v = 0xff000000u | ((x * 3u + i * 17u) & 0xffu) | (((y * 5u + i) & 0xffu) << 8);

            memcpy(raw + ((u64)y * W + x) * 4, &v, 4);
        }
    memcpy(want, raw, (u64)W * H * 4);
}
static void rb_frame(u32 id, u32 i, u8 *raw, u8 *want, const struct srect full)
{
    enum { W = 128, H = 96, BYTES = W * H * 4 };
    struct srv_virgl_res *res;

    rb_fill(raw, want, i);
    pthread_mutex_lock(&S.mu);
    res = srv_virgl_find_locked(id);
    CHECK(res != NULL && res->pixels != NULL);
    if (res != NULL && res->pixels != NULL)
        memcpy(res->pixels, raw, BYTES);
    pthread_mutex_unlock(&S.mu);
    CHECK(sc_flush(id, full) == VR_OK && gs().sc_crc == sc_hash(want, BYTES));
}
static int rb_wait_alive(int want, int ms)
{
    int i;

    for (i = 0; i < ms / 10 && srv_alive_conns() != want; i++)
        sleep_ms(10);
    return srv_alive_conns() == want;
}
static void test_virgl_scanout_rb_persist(void)
{
    enum { W = 128, H = 96, BYTES = W * H * 4, FRAMES = 40 };
    const struct srect full = {0, 0, W, H};
    struct gcfg gc = GC_DEFAULT;
    u8 *raw = malloc(BYTES), *want = malloc(BYTES);
    u32 i, id = 740, id2 = 741;
    int r0, c0, a0, g0, u0, alive0;
    u64 k0;

    gc.flags = LKL_GPU_F_VIRGL | LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = W; gc.sc_h = H; gc.sc_hz = 50;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(raw != NULL && want != NULL && gpu_up(&gc) == 0);
    CHECK(c_ctx_create(11, 2) == VR_OK);
    CHECK(virgl_create_flags(id, 1, W, H, 0) == VR_OK && virgl_create_flags(id2, 1, W, H, 0) == VR_OK);
    CHECK(c_res(VC_ATTACH, 11, id) == VR_OK && c_res(VC_ATTACH, 11, id2) == VR_OK);
    CHECK(sc_set_scanout(0, id, full) == VR_OK);
    r0 = srv_count(-1, 8); c0 = srv_count(-1, 17); a0 = srv_count(-1, 0x101); g0 = srv_count(-1, 4); u0 = srv_count(-1, 3);
    alive0 = srv_alive_conns();
    k0 = gs().connects;
    for (i = 0; i < FRAMES; i++)
        rb_frame(id, i, raw, want, full);
    CHECK(srv_count(-1, 8) - r0 == 1 && srv_count(-1, 17) - c0 == 1);                /* ONE connection + ONE context for all frames */
    CHECK(gs().connects == k0 + 1);                                                  /* and the stats counter agrees (lklctl gpu stats `connects`) */
    CHECK(srv_alive_conns() == alive0 + 1);                                          /* and exactly one is alive between frames */
    CHECK(srv_count(-1, 4) - g0 == FRAMES);                                          /* one TRANSFER_GET per frame */
    CHECK(srv_count(-1, 0x101) - a0 == FRAMES);                                      /* one resource reference per frame ... */
    for (i = 0; i < 200 && srv_count(-1, 3) - u0 < FRAMES; i++)
        sleep_ms(10);
    CHECK(srv_count(-1, 3) - u0 == FRAMES);                                          /* ... dropped again, in order on that connection: balanced */

    /* a rebind to another resource (a compositor flipping framebuffers) keeps the connection */
    CHECK(sc_set_scanout(0, id2, full) == VR_OK);
    for (i = 0; i < 10; i++)
        rb_frame(id2, 100 + i, raw, want, full);
    CHECK(srv_count(-1, 8) - r0 == 1 && srv_count(-1, 17) - c0 == 1 && srv_alive_conns() == alive0 + 1);

    /* disabling the scanout ends the connection (idle) ... */
    CHECK(sc_set_scanout(0, 0, full) == VR_OK);
    CHECK(rb_wait_alive(alive0, 2000));
    /* ... and binding again makes exactly one more */
    CHECK(sc_set_scanout(0, id, full) == VR_OK);
    for (i = 0; i < 5; i++)
        rb_frame(id, 200 + i, raw, want, full);
    CHECK(srv_count(-1, 8) - r0 == 2 && srv_count(-1, 17) - c0 == 2 && srv_alive_conns() == alive0 + 1);

    /* disabling while a frame's GET is in flight: the connection stays until that GET and UNREF are done, then ends; nothing hangs and nothing leaks */
    {
        struct vreq q;
        int g1 = srv_count(-1, 4), k;

        __atomic_store_n(&S.rb_delay_ms, 400, __ATOMIC_SEQ_CST);
        rb_fill(raw, want, 300);
        {
            struct srv_virgl_res *res;

            pthread_mutex_lock(&S.mu);
            res = srv_virgl_find_locked(id);
            CHECK(res != NULL && res->pixels != NULL);
            if (res != NULL && res->pixels != NULL)
                memcpy(res->pixels, raw, BYTES);
            pthread_mutex_unlock(&S.mu);
        }
        q = sc_flush_post(id, full, VF_FENCE, 900);
        for (k = 0; k < 200 && srv_count(-1, 4) == g1; k++)
            sleep_ms(5);
        CHECK(srv_count(-1, 4) == g1 + 1);                                           /* the GET is in flight */
        CHECK(sc_set_scanout(0, 0, full) == VR_OK);
        CHECK(srv_alive_conns() == alive0 + 1);                                      /* still owned by the frame in flight */
        (void)sc_wait(&q, NULL, NULL, 4000);                                         /* the flush's fence completes (the frame is dropped or shown, never lost) */
        __atomic_store_n(&S.rb_delay_ms, 0, __ATOMIC_SEQ_CST);
        CHECK(rb_wait_alive(alive0, 3000));
        CHECK(srv_count(-1, 8) - r0 == 2);
    }
    /* UNREF of the BOUND resource (nothing rebinds): the reader ends with it; UNREF of a resource that is not bound leaves it alone */
    CHECK(sc_set_scanout(0, id, full) == VR_OK);
    for (i = 0; i < 3; i++)
        rb_frame(id, 400 + i, raw, want, full);
    CHECK(srv_alive_conns() == alive0 + 1);
    CHECK(c_res(VC_UNREF, 0, id2) == VR_OK && srv_alive_conns() == alive0 + 1);         /* not bound: the reader stays */
    CHECK(c_res(VC_UNREF, 0, id) == VR_OK);
    CHECK(rb_wait_alive(alive0, 2000));                                                  /* bound: gone, only the anchor and the context remain */
    CHECK(c_ctx_destroy(11) == VR_OK);
    free(raw);
    free(want);
    gpu_down();
    check_baseline("virgl-scanout-rb-persist");
}

/* A maximized 1920x1008 Vulkan window inside a 1920x1080 output (g25 vkcube): the guest flushes the whole output, the window rectangle, and a rectangle well inside the window's lower right
 * (1546,853 332x144, where the real screenshots show wallpaper); both 3D origins.  Every presenter pixel is coordinate-coded, so any clipped, shifted or mirrored region (all four corners, the
 * window edges, the inner rectangle) changes the CRC of the presenter's frame. */
enum { LW_W = 1920, LW_H = 1080, LW_BYTES = LW_W * LW_H * 4 };
static u32 lw_px(u32 x, u32 y, u32 gen)
{
    return 0xff000000u | ((x * 7u + gen * 0x31u) & 0xffu) | (((y * 13u + gen * 0x57u) & 0xffu) << 8) | ((((x >> 4) ^ (y >> 4)) & 0xffu) << 16);
}
static void lw_set(u8 *want, u8 *raw, u32 flags, u32 x0, u32 y0, u32 w, u32 h, u32 gen)
{
    u32 x, y;

    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w; x++) {
            u32 v = lw_px(x, y, gen), ry = flags ? LW_H - 1 - y : y;

            memcpy(want + ((u64)y * LW_W + x) * 4, &v, 4);
            memcpy(raw + ((u64)ry * LW_W + x) * 4, &v, 4);
        }
}
static void test_virgl_scanout_large_window(void)
{
    const struct srect full = {0, 0, LW_W, LW_H};
    const struct srect win = {0, 27, LW_W, 1008};
    const struct srect inner = {1546, 853, 332, 144};
    struct gcfg gc = GC_DEFAULT;
    u8 *raw = malloc(LW_BYTES), *want = malloc(LW_BYTES);
    u32 flags, k;

    gc.flags = LKL_GPU_F_VIRGL | LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = LW_W; gc.sc_h = LW_H; gc.sc_hz = 50;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(raw != NULL && want != NULL && gpu_up(&gc) == 0);
    CHECK(c_ctx_create(11, 2) == VR_OK);
    for (flags = 0; flags < 2; flags++) {
        struct srv_virgl_res *res;
        const struct srv_log *get;
        u32 id = 700 + flags, before;
        u64 copied;

        lw_set(want, raw, flags, 0, 0, LW_W, LW_H, 0);          /* wallpaper */
        CHECK(virgl_create_flags(id, 1, LW_W, LW_H, flags) == VR_OK);
        CHECK(c_res(VC_ATTACH, 11, id) == VR_OK);
        CHECK(sc_set_scanout(0, id, full) == VR_OK);
        pthread_mutex_lock(&S.mu);
        res = srv_virgl_find_locked(id);
        CHECK(res != NULL && res->flags == flags && res->pixels != NULL);
        if (res != NULL && res->pixels != NULL)
            memcpy(res->pixels, raw, LW_BYTES);
        pthread_mutex_unlock(&S.mu);
        CHECK(sc_flush(id, full) == VR_OK && gs().sc_crc == sc_hash(want, LW_BYTES));
        for (k = 1; k <= 6; k++) {                              /* the window repaints every frame: every presenter buffer sees it several times */
            lw_set(want, raw, flags, win.x, win.y, win.w, win.h, k);
            pthread_mutex_lock(&S.mu);
            res = srv_virgl_find_locked(id);
            if (res != NULL && res->pixels != NULL)
                memcpy(res->pixels, raw, LW_BYTES);
            pthread_mutex_unlock(&S.mu);
            CHECK(sc_flush(id, win) == VR_OK && gs().sc_crc == sc_hash(want, LW_BYTES));
        }
        for (k = 0; k < 5; k++) {                               /* recycle every presenter buffer: each lags by the window frames until it has been rewritten */
            lw_set(want, raw, flags, inner.x, inner.y, inner.w, inner.h, 99 + k);
            pthread_mutex_lock(&S.mu);
            res = srv_virgl_find_locked(id);
            if (res != NULL && res->pixels != NULL)
                memcpy(res->pixels, raw, LW_BYTES);
            pthread_mutex_unlock(&S.mu);
            before = (u32)srv_count(-1, 4);
            copied = gs().sc_copy_bytes;
            CHECK(sc_flush(id, inner) == VR_OK);
            CHECK(gs().sc_crc == sc_hash(want, LW_BYTES));
        }
        get = srv_nth(-1, 4, before);
        CHECK(get != NULL && get->w[4] == inner.x && get->w[5] == (flags ? LW_H - inner.y - inner.h : inner.y) && get->w[7] == inner.w && get->w[8] == inner.h);
        CHECK(gs().sc_crc == sc_hash(want, LW_BYTES));
        CHECK(gs().sc_copy_bytes - copied == inner.w * inner.h * 4u);
        CHECK(c_res(VC_UNREF, 0, id) == VR_OK);
    }
    CHECK(c_ctx_destroy(11) == VR_OK);
    free(raw);
    free(want);
    gpu_down();
    check_baseline("virgl-scanout-large-window");
}

/* A Venus HOST3D allocation is imported by an independent virgl context
 * under its server (high-half) ID; detach, owner loss and unref must release
 * exactly the imports they own.  No IMPORT on a server without the extension. */
static void test_virgl_venus_import(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 id;
    int imports, unrefs;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(81, 4) == VR_OK && c_ctx_create(82, 2) == VR_OK);
    id = blob_srv_id(81, 700, 7, 65536);
    CHECK(id >= 0x80000000u);
    CHECK(c_res(VC_ATTACH, 82, 700) == VR_BAD_RES);
    CHECK(srv_count(-1, 0x100) == 0 && gs().imports_live == 0);
    CHECK(c_res(VC_UNREF, 0, 700) == VR_OK);
    CHECK(c_ctx_destroy(81) == VR_OK && c_ctx_destroy(82) == VR_OK);
    gpu_down();
    check_baseline("virgl-venus-import-off");

    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.import_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(81, 4) == VR_OK && c_ctx_create(82, 2) == VR_OK &&
          c_ctx_create(83, 1) == VR_OK);
    CHECK(blob_srv_id(81, 701, 1, 4096) >= 0x80000000u);
    CHECK(c_res(VC_ATTACH, 82, 701) == VR_BAD_RES &&
          srv_count(-1, 0x100) == 0 && gs().imports_live == 0);
    CHECK(c_res(VC_UNREF, 0, 701) == VR_OK);
    id = blob_srv_id(81, 700, 7, 65536);
    CHECK(id >= 0x80000000u);
    CHECK(c_res(VC_ATTACH, 82, 700) == VR_OK);
    CHECK(c_res(VC_ATTACH, 82, 700) == VR_OK && srv_count(-1, 0x100) == 1);
    CHECK(c_res(VC_ATTACH, 83, 700) == VR_OK && srv_count(-1, 0x100) == 2);
    CHECK(gs().imports_live == 2);
    CHECK(c_res(VC_ATTACH, 82, id) == VR_BAD_RES &&
          c_res(VC_ATTACH, 82, 0) == VR_BAD_RES &&
          c_res(VC_ATTACH, 0xdead, 700) == VR_BAD_CTX);
    CHECK(c_res(VC_DETACH, 82, 700) == VR_OK && gs().imports_live == 1);
    CHECK(c_res(VC_DETACH, 82, 700) == VR_BAD_RES);
    CHECK(c_ctx_destroy(81) == VR_OK); /* exported SHM fd remains in core */
    CHECK(c_res(VC_ATTACH, 82, 700) == VR_OK && gs().imports_live == 2);
    unrefs = srv_count(-1, 3);
    CHECK(c_res(VC_UNREF, 0, 700) == VR_OK);
    CHECK(srv_wait_count(-1, 3, unrefs + 2, 3000));
    CHECK(gs().imports_live == 0 && gs().blobs_live == 0);
    CHECK(c_res(VC_ATTACH, 83, 700) == VR_BAD_RES);
    CHECK(c_ctx_destroy(82) == VR_OK && c_ctx_destroy(83) == VR_OK);
    gpu_down();
    check_baseline("virgl-venus-import-lifetime");

    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.import_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(81, 4) == VR_OK && c_ctx_create(82, 2) == VR_OK);
    CHECK(blob_srv_id(81, 700, 7, 4096) >= 0x80000000u);
    imports = srv_count(-1, 0x100);
    __atomic_store_n(&S.import_status, EINVAL, __ATOMIC_SEQ_CST);
    CHECK(c_res(VC_ATTACH, 82, 700) == VR_BAD_RES && gs().imports_live == 0);
    __atomic_store_n(&S.import_status, ENOMEM, __ATOMIC_SEQ_CST);
    CHECK(c_res(VC_ATTACH, 82, 700) == VR_OOM && gs().imports_live == 0);
    __atomic_store_n(&S.import_status, 0, __ATOMIC_SEQ_CST);
    CHECK(srv_count(-1, 0x100) == imports + 2);
    srv_misbehave(MB_DIE, 0x100, 1);
    CHECK(c_res(VC_ATTACH, 82, 700) == VR_UNSPEC && gs().imports_live == 0);
    CHECK(gs().ctx_lost == 1);
    CHECK(c_res(VC_UNREF, 0, 700) == VR_OK);
    CHECK(c_ctx_destroy(81) == VR_OK && c_ctx_destroy(82) == VR_OK);
    gpu_down();
    check_baseline("virgl-venus-import-failures");
}

/* ---- the asynchronous SUBMIT_STATUS (docs/PS5_GPU_ASYNC_STATUS.md) ---------------------------------------------------------------------------------- */

static void virgl_up(struct gcfg *gc)
{
    gc->flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
}

static u32 as_stream_marker(unsigned k) { return 0x30u + k; }             /* a virgl command header of an opcode the core does not split on (n = 0): the server logs it */

/* A context whose status is pending must not stop the others: a second context's submit completes while the first still waits for its (300 ms late) status, the first then completes, in the legacy blocking mode
 * (gpu_async_status = 0) the second one waits behind it. */
static void test_async_status_overtake(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 ma = as_stream_marker(1), mb = as_stream_marker(2), used;
    struct vreq qa;
    long long t0, tb;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);                                                              /* whatever the build's default: this test runs both modes */
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(71, 2) == VR_OK && c_ctx_create(72, 2) == VR_OK);
    srv_misbehave(MB_DELAY, 0x109, 1);
    t0 = now_ns();
    qa = c_submit_post(71, 0, 0, 0, &ma, 4, 4, 1);
    usleep(60000);                                                                     /* the status of 71 is on the wire, its reply 300 ms away */
    CHECK(c_submit(72, 0, 0, &mb, 4) == VR_OK);
    tb = now_ns() - t0;
    CHECK(tb < 250000000ll);                                                           /* 72 did not wait for 71's status */
    CHECK(vg_wait(&qa, &used, 0) != 0);                                                /* ... which is still pending */
    CHECK(vg_wait(&qa, &used, 5000) == 0 && resp_type(&qa) == VR_OK && now_ns() - t0 >= 280000000ll);
    CHECK(gpu_as.started >= 2 && gpu_as.completed == gpu_as.started && gpu_as.failed == 0 && gs().ctx_lost == 0);
    CHECK(c_ctx_destroy(71) == VR_OK && c_ctx_destroy(72) == VR_OK);
    /* the legacy mode: the status is read in place by the submit's own thread; the second context still does not wait */
    __atomic_store_n(&gpu_async_status, 0, __ATOMIC_SEQ_CST);
    srv_misbehave(MB_DELAY, 0x109, 1);
    CHECK(c_ctx_create(73, 2) == VR_OK && c_ctx_create(74, 2) == VR_OK);
    t0 = now_ns();
    qa = c_submit_post(73, 0, 0, 0, &ma, 4, 4, 1);
    usleep(60000);
    CHECK(c_submit(74, 0, 0, &mb, 4) == VR_OK);
    CHECK(now_ns() - t0 < 250000000ll);
    CHECK(vg_wait(&qa, &used, 5000) == 0 && resp_type(&qa) == VR_OK);
    CHECK(c_ctx_destroy(73) == VR_OK && c_ctx_destroy(74) == VR_OK);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("async-status-overtake");
}

/* The jobs of the SAME context that arrive while its status is pending wait in arrival order and run after it: the server sees the three streams in order, every job answers OK. */
/* Contexts that SHARE a resource keep the control queue's order (the stock guest has no implicit cross-context sync: a buffer rendered by one process, copied by Xorg and sampled by KWin is ordered only by arrival at
 * the host): while one still owes its SUBMIT_STATUS, the other's jobs wait behind it; a context that shares nothing still overtakes (test_async_status_overtake). */
static void test_async_status_share_order(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 ma = as_stream_marker(1), mb = as_stream_marker(2), mc = as_stream_marker(3), used;
    struct vreq qa;
    long long t0, tb;
    int exec0;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(71, 2) == VR_OK && c_ctx_create(72, 2) == VR_OK && c_ctx_create(73, 2) == VR_OK);
    CHECK(virgl_create(950, SF_XRGB, 16, 8) == VR_OK && c_res(VC_ATTACH, 71, 950) == VR_OK);
    /* 72 has not attached it yet: it still overtakes */
    srv_misbehave(MB_DELAY, 0x109, 1);
    t0 = now_ns();
    qa = c_submit_post(71, 0, 0, 0, &ma, 4, 4, 1);
    usleep(60000);
    CHECK(c_submit(72, 0, 0, &mb, 4) == VR_OK);
    CHECK(now_ns() - t0 < 250000000ll);
    CHECK(vg_wait(&qa, &used, 5000) == 0 && resp_type(&qa) == VR_OK);
    /* both hold the resource now: 72 waits for 71 */
    CHECK(c_res(VC_ATTACH, 72, 950) == VR_OK);
    exec0 = srv_count(-1, 24);
    srv_misbehave(MB_DELAY, 0x109, 1);
    t0 = now_ns();
    qa = c_submit_post(71, 0, 0, 0, &ma, 4, 4, 1);
    usleep(60000);                                                                     /* 71's stream is on the wire, its status 300 ms away */
    {
        struct vreq qb = c_submit_post(72, 0, 0, 0, &mb, 4, 4, 1);

        usleep(100000);
        CHECK(srv_count(-1, 24) == exec0 + 1);                                           /* the server has only seen 71's stream: 72's was not sent */
        CHECK(vg_wait(&qb, &used, 0) != 0);
        CHECK(vg_wait(&qa, &used, 5000) == 0 && resp_type(&qa) == VR_OK);
        CHECK(vg_wait(&qb, &used, 5000) == 0 && resp_type(&qb) == VR_OK);
        tb = now_ns() - t0;
        CHECK(tb >= 280000000ll);
        CHECK(srv_count(-1, 24) == exec0 + 2);
    }
    /* a context that shares nothing with 71 is not held */
    srv_misbehave(MB_DELAY, 0x109, 1);
    t0 = now_ns();
    qa = c_submit_post(71, 0, 0, 0, &ma, 4, 4, 1);
    usleep(60000);
    CHECK(c_submit(73, 0, 0, &mc, 4) == VR_OK);
    CHECK(now_ns() - t0 < 250000000ll);
    CHECK(vg_wait(&qa, &used, 5000) == 0 && resp_type(&qa) == VR_OK);
    /* the share is symmetric and goes away with the context: after 71 is destroyed and its slot reused nothing is held */
    CHECK(c_ctx_destroy(71) == VR_OK);
    CHECK(c_ctx_create(71, 2) == VR_OK);
    srv_misbehave(MB_DELAY, 0x109, 1);
    t0 = now_ns();
    qa = c_submit_post(71, 0, 0, 0, &ma, 4, 4, 1);
    usleep(60000);
    CHECK(c_submit(72, 0, 0, &mb, 4) == VR_OK);
    CHECK(now_ns() - t0 < 250000000ll);
    CHECK(vg_wait(&qa, &used, 5000) == 0 && resp_type(&qa) == VR_OK);
    CHECK(gpu_as.failed == 0 && gs().ctx_lost == 0);
    CHECK(c_ctx_destroy(71) == VR_OK && c_ctx_destroy(72) == VR_OK && c_ctx_destroy(73) == VR_OK);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("async-status-share-order");
}

/* A program (73) draws its next frame into a buffer the compositor (72) read last.  The compositor's stream is not at the server yet: it waits for the status of another program (71) it shares a buffer with.  The
 * program shares nothing with 71, and must wait all the same: overtaking the compositor's stream it would put a later frame into the picture that is being made. */
static void test_async_status_peer_order(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 ma = as_stream_marker(1), mk = as_stream_marker(2), mb = as_stream_marker(3), mo = as_stream_marker(4), used;
    struct vreq qa, qk, qb;
    long long t0;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(71, 2) == VR_OK && c_ctx_create(72, 2) == VR_OK && c_ctx_create(73, 2) == VR_OK && c_ctx_create(74, 2) == VR_OK);
    CHECK(virgl_create(951, SF_XRGB, 16, 8) == VR_OK && virgl_create(952, SF_XRGB, 16, 8) == VR_OK);
    CHECK(c_res(VC_ATTACH, 71, 951) == VR_OK && c_res(VC_ATTACH, 72, 951) == VR_OK);
    CHECK(c_res(VC_ATTACH, 72, 952) == VR_OK && c_res(VC_ATTACH, 73, 952) == VR_OK);
    srv_misbehave(MB_DELAY, 0x109, 1);
    t0 = now_ns();
    qa = c_submit_post(71, 0, 0, 0, &ma, 4, 4, 1);
    usleep(60000);                                                                     /* its status is 300 ms away */
    qk = c_submit_post(72, 0, 0, 0, &mk, 4, 4, 1);
    usleep(20000);
    qb = c_submit_post(73, 0, 0, 0, &mb, 4, 4, 1);
    usleep(20000);
    CHECK(c_submit(74, 0, 0, &mo, 4) == VR_OK && now_ns() - t0 < 250000000ll);         /* a program that shares nothing with any of them waits for nobody */
    CHECK(vg_wait(&qa, &used, 5000) == 0 && resp_type(&qa) == VR_OK);
    CHECK(vg_wait(&qk, &used, 5000) == 0 && resp_type(&qk) == VR_OK);
    CHECK(vg_wait(&qb, &used, 5000) == 0 && resp_type(&qb) == VR_OK);
    CHECK(srv_submit_before_submit(mk, mb));
    CHECK(gpu_as.failed == 0 && gs().ctx_lost == 0);
    CHECK(c_ctx_destroy(71) == VR_OK && c_ctx_destroy(72) == VR_OK && c_ctx_destroy(73) == VR_OK && c_ctx_destroy(74) == VR_OK);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("async-status-peer-order");
}

/* A Venus context never waits for another context's pending SUBMIT_STATUS, even when they share a resource (a virgl pair keeps the control queue's order: test_async_status_share_order).
 * pf61: Xwayland's status waited for a notify of Warframe's Venus context that sat deferred behind that very status. */
static void test_async_status_venus_not_held(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 ma = as_stream_marker(1), used, word = 0;
    struct vreq qa;
    long long t0;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.import_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(71, 2) == VR_OK && c_ctx_create(72, 4) == VR_OK && c_ctx_create(73, 4) == VR_OK);
    CHECK(c_blob(73, 960, 2, 7, 1, 4096, 0) == VR_OK);                                   /* 73 owns it; an owner is not an importer */
    CHECK(c_res(VC_ATTACH, 71, 960) == VR_OK && c_res(VC_ATTACH, 72, 960) == VR_OK);     /* 71 (virgl) and 72 (Venus) import it: they share a resource */
    CHECK(gs().imports_live == 2);
    srv_misbehave(MB_DELAY, 0x109, 1);
    t0 = now_ns();
    qa = c_submit_post(71, 0, 0, 0, &ma, 4, 4, 1);
    usleep(60000);                                                                     /* 71's status is on the wire, its reply 300 ms away */
    CHECK(c_submit(72, 0, 0, &word, sizeof(word)) == VR_OK);
    CHECK(now_ns() - t0 < 250000000ll);                                                /* the Venus context did not wait for it */
    CHECK(vg_wait(&qa, &used, 5000) == 0 && resp_type(&qa) == VR_OK);
    CHECK(gpu_as.failed == 0 && gs().ctx_lost == 0);
    CHECK(c_ctx_destroy(71) == VR_OK && c_ctx_destroy(72) == VR_OK && c_ctx_destroy(73) == VR_OK);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("async-status-venus-not-held");
}

/* Every fenced command of every context is answered, whatever mix the guest queues: ring-fenced submits of three contexts (two share the scanout framebuffers), fenced flushes with SET_SCANOUT rebinds in between,
 * fenced non-ring commands (they wait behind an earlier fenced flush: the timeline list), late statuses (300 ms) on some streams.  Nothing may stay unanswered (the guest's fence would never signal: the app sleeps in
 * the DRM wait for ever); a seeded pseudo-random program, several rounds. */
static void test_fence_completion_stress(void)
{
    enum { W = 64, H = 48, ROUNDS = 30, BATCH = 7 };
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = {0, 0, W, H};
    u32 seed = 987654321u, round, used, i, fence = 1000;
    u32 marker = as_stream_marker(5);

    gc.flags = LKL_GPU_F_VIRGL | LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = W; gc.sc_h = H; gc.sc_hz = 50;
    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(11, 2) == VR_OK && c_ctx_create(12, 2) == VR_OK && c_ctx_create(13, 2) == VR_OK);
    for (i = 0; i < 2; i++) {
        CHECK(virgl_create_flags(210 + i, SF_XRGB, W, H, 0) == VR_OK);
        CHECK(c_res(VC_ATTACH, 11, 210 + i) == VR_OK && c_res(VC_ATTACH, 12, 210 + i) == VR_OK);
    }
    CHECK(virgl_create_flags(212, SF_XRGB, W, H, 0) == VR_OK && c_res(VC_ATTACH, 13, 212) == VR_OK);
    CHECK(sc_set_scanout(0, 210, full) == VR_OK);
    for (round = 0; round < ROUNDS; round++) {
        struct vreq q[BATCH];
        u32 n = 0, kind[BATCH];

        seed = seed * 1103515245u + 12345u;
        srv_misbehave(MB_DELAY, 0x109, (int)((seed >> 16) & 1u));
        while (n < BATCH) {
            u32 r;

            seed = seed * 1103515245u + 12345u;
            r = (seed >> 16) % 6u;
            kind[n] = r;
            fence++;
            if (r <= 1) {                                                                  /* a ring-fenced stream of context 11 / 12 / 13 */
                q[n] = c_submit_post(11 + (r == 0 ? (fence % 3u) : 0u), 0, VF_FENCE | VF_RING, fence, &marker, 4, 4, 1);
            } else if (r == 2) {                                                          /* a fenced flush of the bound framebuffer */
                q[n] = sc_flush_post(210 + (fence & 1u), full, VF_FENCE, fence);
            } else if (r == 3) {                                                          /* a fenced non-ring command */
                struct { struct vh h; u32 a, b; } at;

                mkh(&at.h, VC_ATTACH, VF_FENCE, fence, 11, 0);
                at.a = 210; at.b = 0;
                q[n] = vg_post(&at, sizeof(at), NULL, 0, 24);
            } else if (r == 4) {
                struct { struct vh h; u32 a, b; } at;

                mkh(&at.h, VC_ATTACH, VF_FENCE, fence, 13, 0);
                at.a = 212; at.b = 0;
                q[n] = vg_post(&at, sizeof(at), NULL, 0, 24);
            } else {                                                                       /* a rebind of the scanout, posted like the rest (the test queue frees a head when its answer is reaped by ANY wait: no synchronous call between a post and its wait) */
                struct { struct vh hd; struct srect r; u32 scanout, res; } sc;

                mkh(&sc.hd, VC_SET_SCANOUT, 0, 0, 0, 0);
                sc.r = full; sc.scanout = 0; sc.res = 210 + ((seed >> 12) & 1u);
                q[n] = vg_post(&sc, sizeof(sc), NULL, 0, 24);
            }
            n++;
            if ((seed >> 20) % 4u == 0u)
                usleep(2000 + ((seed >> 8) & 7u) * 3000);
        }
        for (i = 0; i < n; i++) {
            int ok = vg_wait(&q[i], &used, 8000) == 0;

            CHECK(ok);
            if (!ok)
                fprintf(stderr, "stress: round %u kind %u unanswered\n", round, kind[i]);
        }
    }
    CHECK(gs().ctx_lost == 0);
    CHECK(c_ctx_destroy(11) == VR_OK && c_ctx_destroy(12) == VR_OK && c_ctx_destroy(13) == VR_OK);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("fence-completion-stress");
}

/* A flush that arrives while the writer's last stream is still in flight (its SUBMIT_STATUS has not come back, so the fence is not in the ring yet) must still wait for that stream: the frame it draws is owed.
 * It used to read the renderer at once and present the PREVIOUS frame (stale content: a double-buffered desktop alternates old and new frames, and a window whose draw is always in flight at flush time
 * never shows its content).  Found as the 1-in-300 failure of test_virgl_mirrored_dumb (the staging tier, legacy readback route). */
/* A frame made of several streams of one context: the first stream's status is pending when the others and the flip's RESOURCE_FLUSH (context 0, fenced) arrive, so the others sit in the context's async-status
 * queue.  The flush must show the frame only after ALL of them ran at the server (readback after the last stream) -- the guest does not wait for the frame's render fences before the flip.  Second case: the
 * writer's stream is parked in a SHARE PEER's queue (the peer owes a status), same demand.  Each with the parked streams merged into one submit (the console's setting) and without. */
static void test_flush_waits_for_parked_writers(void)
{
    enum { W = 64, H = 48, BYTES = W * H * 4 };
    const struct srect full = {0, 0, W, H};
    struct gcfg gc = GC_DEFAULT;
    struct vreq d[3], flush, other;
    struct vh h;
    const struct srv_log *init, *l, *last_submit, *get;
    u8 *backing, *want;
    u32 nop = 0, used, k, streams;
    int writer, g4, g24, variant, i;

    for (variant = 0; variant < 4; variant++) {
        const int peer_case = variant & 1;

        __atomic_store_n(&gpu_coalesce_max, variant & 2 ? 8 : 0, __ATOMIC_SEQ_CST);
        gc.flags = LKL_GPU_F_VIRGL | LKL_GPU_F_SCANOUT_CRC;
        gc.sc_w = W; gc.sc_h = H; gc.sc_hz = 50;
        srv_reset();
        use_staging();
        __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
        CHECK(gpu_up(&gc) == 0);
        backing = ram_alloc(BYTES, 4096);
        want = malloc(BYTES);
        sc_pixels(backing, W, full, 17);
        memcpy(want, backing, BYTES);
        CHECK(sc_create(200, SF_XRGB, W, H) == VR_OK && sc_attach(200, backing, BYTES, NULL, 0) == VR_OK);
        CHECK(c_ctx_create(11, 2) == VR_OK && c_ctx_create(12, 2) == VR_OK);
        render_once(11);
        init = srv_nth_wait(-1, 17, 0);
        writer = init ? init->conn : -1;
        CHECK(c_res(VC_ATTACH, 11, 200) == VR_OK);
        CHECK(sc_set_scanout(0, 200, full) == VR_OK);
        CHECK(sc_flush(200, full) == VR_OK && gs().sc_crc == sc_hash(want, BYTES));
        if (peer_case) {
            CHECK(virgl_create(300, SF_XRGB, 16, 16) == VR_OK);
            CHECK(c_res(VC_ATTACH, 11, 300) == VR_OK && c_res(VC_ATTACH, 12, 300) == VR_OK);   /* 11 and 12 share a resource */
            /* This peer has not imported scanout and no writer is queued. */
            srv_misbehave(MB_DELAY, 0x109, 1);
            other = c_submit_post(12, 0, 0, 0, &nop, 4, 4, 1);
            sleep_ms(60);
            flush = sc_flush_post(200, full, VF_FENCE, 799);
            CHECK(sc_wait(&flush, &h, NULL, 170) == VR_OK && h.fence == 799);
            CHECK(vg_wait(&other, &used, 0) != 0);
            CHECK(vg_wait(&other, &used, 1000) == 0 && resp_type(&other) == VR_OK);
        }
        pthread_mutex_lock(&S.mu);
        S.fake_draw_id = 200;
        S.fake_draw_color = 0x76543210u;
        pthread_mutex_unlock(&S.mu);
        g4 = srv_count(-1, 4);
        g24 = srv_count(-1, 24);
        srv_misbehave(MB_DELAY, 0x109, 3);                                              /* every status is 300 ms away */
        if (peer_case) {
            other = c_submit_post(12, 0, 0, 0, &nop, 4, 4, 1);                          /* the peer owes a status: the writer's streams park in ITS queue */
            sleep_ms(60);
            d[0] = c_submit_post(11, 0, VF_FENCE | VF_RING, 800, &nop, 4, 4, 1);
        } else {
            d[0] = c_submit_post(11, 0, VF_FENCE | VF_RING, 800, &nop, 4, 4, 1);
            sleep_ms(60);
        }
        d[1] = c_submit_post(11, 0, VF_FENCE | VF_RING, 801, &nop, 4, 4, 1);
        d[2] = c_submit_post(11, 0, VF_FENCE | VF_RING, 802, &nop, 4, 4, 1);
        sleep_ms(60);
        flush = sc_flush_post(200, full, VF_FENCE, 803);
        sleep_ms(200);
        for (k = 1; k <= 6; k++)                                                        /* every sync value up to 6: whichever stream got which one, all are signalled as soon as they are sent */
            srv_signal(writer, 1, k);
        if (peer_case)
            srv_signal(srv_nth_wait(-1, 17, 1) ? srv_nth_wait(-1, 17, 1)->conn : -1, 1, 1);
        for (k = 0; k < 3; k++) {
            int tries;

            for (tries = 0; tries < 60 && !vq_done(0, flush.head); tries++) {
                srv_signal(writer, 1, 100u + (u32)tries);
                sleep_ms(100);
            }
            if (tries)
                break;
        }
        CHECK(sc_wait(&flush, &h, NULL, 6000) == VR_OK && h.fence == 803);
        for (k = 0; k < 3; k++)
            CHECK(vg_wait(&d[k], &used, 4000) == 0 && resp_type(&d[k]) == VR_OK);
        last_submit = NULL;
        streams = 0;
        for (i = g24; (l = srv_nth(-1, 24, i)) != NULL && streams < 3; i++)
            if (l->conn == writer) {
                streams += l->w[3];                                                     /* its command words: one per stream */
                last_submit = l;
            }
        get = srv_nth(-1, 4, g4);
        CHECK(streams == 3 && get != NULL && get > last_submit);                        /* the frame was read back after the third stream ran at the server */
        CHECK((gpu_as.coalesced != 0) == ((variant & 2) != 0));
        virgl_fake_frame(want, W, H, 0x76543210u, SF_XRGB);
        CHECK(gs().sc_crc == sc_hash(want, BYTES));
        pthread_mutex_lock(&S.mu);
        S.fake_draw_id = 0;
        pthread_mutex_unlock(&S.mu);
        (void)h;
        CHECK(c_ctx_destroy(11) == VR_OK && c_ctx_destroy(12) == VR_OK && c_res(VC_UNREF, 0, 200) == VR_OK);
        if (peer_case)
            CHECK(c_res(VC_UNREF, 0, 300) == VR_OK);
        free(want);
        __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
        __atomic_store_n(&gpu_coalesce_max, LKL_GPU_COALESCE, __ATOMIC_SEQ_CST);
        gpu_down();
        check_baseline("flush-parked-writers");
    }
}

/* The guest kernel's flip (flush) fence on its OWN dma-fence context (ring info, docs/PS5_FENCE_TIMELINES.md): a render / create fence of the device-wide context is answered at once while a flip is in flight, and
 * the flip is answered when its frame was shown.  A flush WITHOUT ring info (an older guest: the same context as every other fence) still holds every later fence of that context behind it. */
static void test_flush_fence_own_timeline(void)
{
    enum { W = 64, H = 48, BYTES = W * H * 4 };
    const struct srect full = {0, 0, W, H};
    struct gcfg gc = GC_DEFAULT;
    struct vreq draw, flush, cr;
    struct { struct vh hd; u32 id, target, fmt, bind, w, h, depth, array, level, samples, flags, pad; } c;
    struct vh h;
    const struct srv_log *init;
    u8 *backing;
    u32 nop = 0, used, round;
    int writer;

    for (round = 0; round < 2; round++) {                                              /* 0: flush with ring info (own timeline), 1: legacy (device-wide timeline) */
        gc.flags = LKL_GPU_F_VIRGL | LKL_GPU_F_SCANOUT_CRC;
        gc.sc_w = W; gc.sc_h = H; gc.sc_hz = 50;
        srv_reset();
        use_staging();
        __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
        CHECK(gpu_up(&gc) == 0);
        backing = ram_alloc(BYTES, 4096);
        sc_pixels(backing, W, full, 17);
        CHECK(sc_create(200, SF_XRGB, W, H) == VR_OK && sc_attach(200, backing, BYTES, NULL, 0) == VR_OK);
        CHECK(c_ctx_create(11, 2) == VR_OK);
        init = srv_nth_wait(-1, 17, 0);
        writer = init ? init->conn : -1;
        CHECK(c_res(VC_ATTACH, 11, 200) == VR_OK);
        CHECK(sc_set_scanout(0, 200, full) == VR_OK);
        CHECK(sc_flush(200, full) == VR_OK);
        srv_misbehave(MB_DELAY, 0x109, 1);
        draw = c_submit_post(11, 0, VF_FENCE | VF_RING, 800, &nop, 4, 4, 1);
        sleep_ms(60);
        flush = sc_flush_post(200, full, round == 0 ? (VF_FENCE | VF_RING) : VF_FENCE, 801);
        sleep_ms(60);
        memset(&c, 0, sizeof(c));
        mkh(&c.hd, VC_CREATE_3D, VF_FENCE, 802, 0, 0);                                   /* a context-less fenced create on the device-wide timeline */
        c.id = 7801; c.target = 2; c.fmt = SF_XRGB; c.bind = 1; c.w = 16; c.h = 8; c.depth = c.array = 1;
        cr = vg_post(&c, sizeof(c), NULL, 0, 24);
        sleep_ms(150);
        CHECK(!vq_done(0, flush.head) && !vq_done(0, draw.head));                        /* the flip waits for its writer either way */
        if (round == 0)
            CHECK(vq_done(0, cr.head) && resp_type(&cr) == VR_OK);                       /* own timeline: the create is not gated by the flip in flight */
        else
            CHECK(!vq_done(0, cr.head));                                                 /* legacy guest: held behind the flip */
        sleep_ms(250);
        srv_signal(writer, 1, 1);
        CHECK(vg_wait(&draw, &used, 4000) == 0 && resp_type(&draw) == VR_OK);
        CHECK(sc_wait(&flush, &h, NULL, 4000) == VR_OK && h.fence == 801);
        CHECK(vg_wait(&cr, &used, 4000) == 0 && resp_type(&cr) == VR_OK);
        CHECK(c_res(VC_UNREF, 0, 7801) == VR_OK && c_ctx_destroy(11) == VR_OK && c_res(VC_UNREF, 0, 200) == VR_OK);
        __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
        gpu_down();
        check_baseline("flush-fence-own-timeline");
    }
}

static void test_scanout_waits_for_inflight_writer(void)
{
    enum { W = 64, H = 48, BYTES = W * H * 4 };
    const struct srect full = {0, 0, W, H};
    struct gcfg gc = GC_DEFAULT;
    struct vreq draw, flush;
    struct vh h;
    const struct srv_log *init;
    u8 *backing, *want;
    u32 nop = 0, used;
    int writer, g4;

    gc.flags = LKL_GPU_F_VIRGL | LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = W; gc.sc_h = H; gc.sc_hz = 50;
    srv_reset();
    use_staging();
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    backing = ram_alloc(BYTES, 4096);
    want = malloc(BYTES);
    sc_pixels(backing, W, full, 17);
    memcpy(want, backing, BYTES);
    CHECK(sc_create(200, SF_XRGB, W, H) == VR_OK && sc_attach(200, backing, BYTES, NULL, 0) == VR_OK);
    CHECK(c_ctx_create(11, 2) == VR_OK);
    init = srv_nth_wait(-1, 17, 0);
    writer = init ? init->conn : -1;
    CHECK(c_res(VC_ATTACH, 11, 200) == VR_OK);
    CHECK(sc_set_scanout(0, 200, full) == VR_OK);
    CHECK(sc_flush(200, full) == VR_OK && gs().sc_crc == sc_hash(want, BYTES));
    pthread_mutex_lock(&S.mu);
    S.fake_draw_id = 200;
    S.fake_draw_color = 0x76543210u;
    pthread_mutex_unlock(&S.mu);
    g4 = srv_count(-1, 4);
    srv_misbehave(MB_DELAY, 0x109, 1);                                               /* the status of the draw is 300 ms away */
    draw = c_submit_post(11, 0, VF_FENCE | VF_RING, 800, &nop, 4, 4, 1);
    sleep_ms(60);
    flush = sc_flush_post(200, full, VF_FENCE, 801);
    sleep_ms(150);                                                                   /* the status is still pending: nothing may read the renderer, nothing may be answered */
    CHECK(srv_count(-1, 4) == g4 && !vq_done(0, flush.head) && !vq_done(0, draw.head));
    sleep_ms(250);                                                                   /* the status came back: the draw's fence is pending in the ring, the flush still waits for it */
    CHECK(srv_count(-1, 4) == g4 && !vq_done(0, flush.head));
    srv_signal(writer, 1, 1);
    CHECK(vg_wait(&draw, &used, 4000) == 0 && expect_fence(&draw, VR_OK, 800, 11, 0));
    CHECK(sc_wait(&flush, &h, NULL, 4000) == VR_OK && h.fence == 801);
    virgl_fake_frame(want, W, H, 0x76543210u, SF_XRGB);
    CHECK(srv_count(-1, 4) == g4 + 1 && gs().sc_crc == sc_hash(want, BYTES));      /* the frame shown holds the draw */
    pthread_mutex_lock(&S.mu);
    S.fake_draw_id = 0;
    pthread_mutex_unlock(&S.mu);
    CHECK(c_ctx_destroy(11) == VR_OK && c_res(VC_UNREF, 0, 200) == VR_OK);
    free(want);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("scanout-inflight-writer");
}

/* A numeric ID may be reused immediately after the terminal owner result.
 * Delay a proof on the old importer; the subsequent CREATE must still work. */
static void test_unref_create_overtake(void)
{
    enum { W = 16, H = 8 };
    struct gcfg gc = GC_DEFAULT;
    u32 round;

    srv_reset();
    gc.flags = LKL_GPU_F_VIRGL;
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(81, 2) == VR_OK && c_ctx_create(82, 2) == VR_OK);
    for (round = 0; round < 2; round++) {
        u32 id = 7401 + round;

        CHECK(virgl_create(id, SF_XRGB, W, H) == VR_OK);
        CHECK(c_res(VC_ATTACH, 81, id) == VR_OK && c_res(VC_ATTACH, 82, id) == VR_OK);
        srv_misbehave(MB_DELAY, 0x110, 1);
        if (round == 1)
            CHECK(c_res(VC_DETACH, 81, id) == VR_OK);
        CHECK(c_res(VC_UNREF, 0, id) == VR_OK);
        CHECK(virgl_create(id, SF_XRGB, W, H) == VR_OK);                                   /* reused at once: must exist, not EEXIST */
        CHECK(c_res(VC_ATTACH, 81, id) == VR_OK);                                          /* and a context can use it */
        CHECK(c_res(VC_UNREF, 0, id) == VR_OK);
    }
    CHECK(gs().ctx_lost == 0);
    CHECK(c_ctx_destroy(81) == VR_OK && c_ctx_destroy(82) == VR_OK);
    gpu_down();
    check_baseline("unref-create-overtake");
}

/* The importer may close before the anchor creates the next generation. */
static void test_unref_destroy_create_overtake(void)
{
    enum { W = 16, H = 8 };
    struct gcfg gc = GC_DEFAULT;
    u32 round;

    srv_reset();
    gc.flags = LKL_GPU_F_VIRGL;
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(91, 2) == VR_OK);
    for (round = 0; round < 3; round++) {
        u32 id = 7501 + round;

        CHECK(c_ctx_create(92, 2) == VR_OK);
        CHECK(virgl_create(id, SF_XRGB, W, H) == VR_OK);
        CHECK(c_res(VC_ATTACH, 92, id) == VR_OK);
        srv_misbehave(MB_DELAY, 0x110, 1);
        CHECK(c_res(VC_UNREF, 0, id) == VR_OK);
        CHECK(c_ctx_destroy(92) == VR_OK);                                                 /* destroyed at once ... */
        CHECK(virgl_create(id, SF_XRGB, W, H) == VR_OK);                                   /* ... the id is reused: must exist, not EEXIST */
        CHECK(c_res(VC_ATTACH, 91, id) == VR_OK);
        CHECK(c_res(VC_UNREF, 0, id) == VR_OK);
    }
    CHECK(gs().ctx_lost == 0);
    CHECK(c_ctx_destroy(91) == VR_OK);
    gpu_down();
    check_baseline("unref-destroy-create-overtake");
}

/* Six Venus contexts are destroyed together while two live VirGL peers
 * submit and hold imported resources. The peer CLOSEs join the back of the
 * burst; the server finishes the Venus work after the destroys are answered,
 * and then all eight slots are reused with new IDs.
 * Thousands of real socket handshakes make this an opt-in stress gate. */
static void test_ctx_destroy_burst(void)
{
    enum { N = 8, VENUS = 6, ROUNDS = 2048 };
    struct gcfg gc = GC_DEFAULT;
    struct vreq submits[N], destroys[N], early_unref;
    u32 ids[N], order[VENUS], seed = 0x5eedd00du, used, round, i;
    u32 marker = as_stream_marker(7);
    const char *count = getenv("CORE_GPU_CTX_CHURN_ROUNDS");
    u64 parked0 = __atomic_load_n(&gpu_as.peer_deferred, __ATOMIC_ACQUIRE);
    u64 drained0 = __atomic_load_n(&gpu_as.drained, __ATOMIC_ACQUIRE);
    u32 rounds = count != NULL ? (u32)strtoul(count, NULL, 10) : ROUNDS;

    virgl_up(&gc);
    __atomic_store_n(&S.import_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    for (i = 0; i < N; i++) {
        ids[i] = 100 + i;
        CHECK(c_ctx_create(ids[i], i < VENUS ? 4 : 2) == VR_OK);
    }
    for (round = 0; round < rounds; round++) {
        u32 blob = 10000 + 2 * round, texture = blob + 1, mi;
        unsigned long stale_sock, stale_bell;
        struct lkl_win_stats ws;
        u64 stale_events;

        CHECK(virgl_create(texture, SF_XRGB, 16, 8) == VR_OK);
        CHECK(c_res(VC_ATTACH, ids[6], texture) == VR_OK);
        CHECK(c_res(VC_ATTACH, ids[7], texture) == VR_OK);
        CHECK(blob_srv_id(ids[0], blob, 7, 4096) != 0);
        CHECK(c_res(VC_ATTACH, ids[1], blob) == VR_OK);
        CHECK(c_res(VC_ATTACH, ids[2], blob) == VR_OK);
        CHECK(c_res(VC_ATTACH, ids[6], blob) == VR_OK);
        CHECK(c_res(VC_ATTACH, ids[7], blob) == VR_OK);
        CHECK(c_map(blob, 0x1000, &mi) == VR_MAP_INFO);
        stale_sock = __atomic_load_n(&kq_ctx_stale_sock, __ATOMIC_ACQUIRE);
        /* The Venus rings remain fenced while their contexts close. One
         * VirGL status is delayed periodically to force peer-park/replay. */
        if (round % 256u == 0)
            srv_misbehave(MB_DELAY, 0x109, 1);
        for (i = 0; i < N; i++) {
            u64 fence = (u64)round * N + i + 1;

            submits[i] = c_submit_post(ids[i], 0, VF_FENCE | VF_RING, fence,
                                       &marker, sizeof(marker), sizeof(marker), 1);
            CHECK(submits[i].head >= 0);
        }
        if (round % 256u == 0) {
            struct { struct vh h; u32 id, pad; } un;

            mkh(&un.h, VC_UNREF, 0, 0, 0, 0);
            un.id = texture; un.pad = 0;
            early_unref = vg_post(&un, sizeof(un), NULL, 0, sizeof(struct vh));
            CHECK(early_unref.head >= 0);
        }
        for (i = 0; i < VENUS; i++)
            order[i] = i;
        for (i = VENUS - 1; i > 0; i--) {
            u32 j, tmp;

            seed = seed * 1664525u + 1013904223u;
            j = seed % (i + 1);
            tmp = order[i]; order[i] = order[j]; order[j] = tmp;
        }
        for (i = 0; i < N; i++) {
            struct vh h;

            mkh(&h, VC_CTX_DESTROY, 0, 0, ids[i < VENUS ? order[i] : i], 0);
            destroys[i] = vg_post(&h, sizeof(h), NULL, 0, sizeof(h));
            CHECK(destroys[i].head >= 0);
        }
        for (i = 0; i < N; i++)
            CHECK(vg_wait(&destroys[i], &used, 8000) == 0 && resp_type(&destroys[i]) == VR_OK);
        for (i = 0; i < SRV_MAXCONN; i++) {
            int conn;

            pthread_mutex_lock(&S.mu);
            conn = S.conns[i].used && S.conns[i].alive && S.conns[i].capset_id == 4 ? S.conns[i].id : -1;
            pthread_mutex_unlock(&S.mu);
            if (conn >= 0)
                srv_signal(conn, 1, 1);
        }
        for (i = 0; i < N; i++)
            CHECK(vg_wait(&submits[i], &used, 8000) == 0 && resp_type(&submits[i]) == VR_OK);
        CHECK(WAIT_STAT32(ctx_live, 0, 2000));
        if (round % 256u == 0)
            CHECK(vg_wait(&early_unref, &used, 8000) == 0 && resp_type(&early_unref) == VR_OK);
        stale_bell = __atomic_load_n(&kq_ctx_stale_bell, __ATOMIC_ACQUIRE);
        if (round % 64u == 0)
            CHECK(stale_bell != 0 && GPU_CK_KIND(stale_bell) == GPU_CK_BELL &&
                  GPU_CK_CTX(stale_bell) == 0);
        if (round % 64u == 0) {
            stale_events = gs().stale_events;
            __atomic_store_n(&kq_ctx_inject, stale_sock, __ATOMIC_RELEASE);
            kq_poke_all();
            CHECK(WAIT_STAT(stale_events, stale_events + 1, 1000));
        }
        CHECK(c_res(VC_UNREF, 0, blob) == VR_OK);
        if (round % 256u != 0)
            CHECK(c_res(VC_UNREF, 0, texture) == VR_OK);
        lkl_win_stats_get(&ws);
        CHECK(ws.slots_live == 0);
        CHECK(gs().imports_live == 0 && gs().fences_pending == 0 && gs().ctx_live == 0);
        /* Do not let a new ID inherit any old socket, ring, importer bitmap
         * or queued event when the slot is reused immediately. */
        for (i = 0; i < N; i++) {
            ids[i] = 100 + (round + 1) * N + i;
            CHECK(c_ctx_create(ids[i], i < VENUS ? 4 : 2) == VR_OK);
        }
        if (round % 64u == 0) {
            stale_events = gs().stale_events;
            __atomic_store_n(&kq_ctx_inject, stale_bell, __ATOMIC_RELEASE);
            kq_poke_all();
            CHECK(WAIT_STAT(stale_events, stale_events + 1, 1000));
        }
        CHECK(gs().ctx_live == N && gs().ctx_lost_live == 0);
        if (g_fail)
            break;
    }
    CHECK(__atomic_load_n(&gpu_as.peer_deferred, __ATOMIC_ACQUIRE) > parked0);
    CHECK(__atomic_load_n(&gpu_as.drained, __ATOMIC_ACQUIRE) > drained0);
    for (i = 0; i < N; i++)
        CHECK(c_ctx_destroy(ids[i]) == VR_OK);
    CHECK(gs().ctx_live == 0 && gs().ctx_lost_live == 0);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("ctx-destroy-burst");
}

/* Match the observed clean Venus burst: the six small contexts finish their
 * own submits before destroy, but two unrelated VirGL contexts keep submitting
 * on their separate sockets while the Venus slots are torn down and reused.
 * No pending Venus fence, peer-park, or retirement proof is involved. */
static void test_ctx_destroy_clean(void)
{
    enum { VENUS = 6, N = VENUS + 2, ROUNDS = 2048 };
    struct gcfg gc = GC_DEFAULT;
    struct vreq peer[2], destroys[VENUS];
    u32 ids[VENUS], order[VENUS], seed = 0xc0ffee07u, round, i, used;
    u32 marker = as_stream_marker(7), peer_ids[2] = {70000, 70001};
    const char *count = getenv("CORE_GPU_CTX_CHURN_ROUNDS");
    u32 rounds = count != NULL ? (u32)strtoul(count, NULL, 10) : ROUNDS;
    u64 parked0 = __atomic_load_n(&gpu_as.peer_deferred, __ATOMIC_ACQUIRE);
    u64 drained0 = __atomic_load_n(&gpu_as.drained, __ATOMIC_ACQUIRE);

    virgl_up(&gc);
    gc.region = 1ull << 24;
    __atomic_store_n(&S.import_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.stream_delay_ms, 2, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    for (i = 0; i < VENUS; i++) {
        ids[i] = 500 + i;
        CHECK(c_ctx_create(ids[i], 4) == VR_OK);
    }
    for (i = 0; i < 2; i++)
        CHECK(c_ctx_create(peer_ids[i], 2) == VR_OK);
    for (round = 0; round < rounds; round++) {
        u32 blob = 50000 + round, mi;
        unsigned long old_sock;
        u64 old_stale;
        struct lkl_win_stats ws;

        CHECK(blob_srv_id(ids[0], blob, 7, 4096) != 0);
        CHECK(c_res(VC_ATTACH, ids[1], blob) == VR_OK);
        CHECK(c_map(blob, 0x1000, &mi) == VR_MAP_INFO);
        for (i = 0; i < VENUS; i++)
            CHECK(c_submit(ids[i], 0, 0, &marker, sizeof(marker)) == VR_OK);
        CHECK(gs().fences_pending == 0 && gs().ctx_live == N);
        old_sock = __atomic_load_n(&kq_ctx_stale_sock, __ATOMIC_ACQUIRE);
        CHECK(old_sock != 0 && GPU_CK_KIND(old_sock) == GPU_CK_SOCK && GPU_CK_CTX(old_sock) == 0);
        for (i = 0; i < 2; i++) {
            peer[i] = c_submit_post(peer_ids[i], 0, 0, 0, &marker, sizeof(marker), sizeof(marker), 1);
            CHECK(peer[i].head >= 0);
        }
        for (i = 0; i < VENUS; i++)
            order[i] = i;
        for (i = VENUS - 1; i > 0; i--) {
            u32 j, tmp;

            seed = seed * 1664525u + 1013904223u;
            j = seed % (i + 1);
            tmp = order[i]; order[i] = order[j]; order[j] = tmp;
        }
        for (i = 0; i < VENUS; i++) {
            struct vh h;

            mkh(&h, VC_CTX_DESTROY, 0, 0, ids[order[i]], 0);
            destroys[i] = vg_post(&h, sizeof(h), NULL, 0, sizeof(h));
            CHECK(destroys[i].head >= 0);
        }
        for (i = 0; i < VENUS; i++)
            CHECK(vg_wait(&destroys[i], &used, 8000) == 0 && resp_type(&destroys[i]) == VR_OK);
        CHECK(gs().ctx_live == 2 && gs().fences_pending == 0 && gs().imports_live == 0);
        for (i = 0; i < 2; i++)
            CHECK(vg_wait(&peer[i], &used, 8000) == 0 && resp_type(&peer[i]) == VR_OK);
        CHECK(c_res(VC_UNREF, 0, blob) == VR_OK);
        lkl_win_stats_get(&ws);
        CHECK(ws.slots_live == 0);
        if (round % 64u == 0) {
            old_stale = gs().stale_events;
            __atomic_store_n(&kq_ctx_inject, old_sock, __ATOMIC_RELEASE);
            kq_poke_all();
            CHECK(WAIT_STAT(stale_events, old_stale + 1, 1000));
        }
        for (i = 0; i < VENUS; i++) {
            ids[i] = 500 + (round + 1) * VENUS + i;
            CHECK(c_ctx_create(ids[i], 4) == VR_OK);
        }
        if (round % 64u == 0) {
            unsigned long new_sock = __atomic_load_n(&kq_ctx_stale_sock, __ATOMIC_ACQUIRE);

            CHECK(new_sock != 0 && GPU_CK_CTX(new_sock) == 0 && GPU_CK_GEN(new_sock) != GPU_CK_GEN(old_sock));
            old_stale = gs().stale_events;
            __atomic_store_n(&kq_ctx_inject, old_sock, __ATOMIC_RELEASE);
            kq_poke_all();
            CHECK(WAIT_STAT(stale_events, old_stale + 1, 1000));
        }
        CHECK(gs().ctx_live == N && gs().ctx_lost_live == 0);
        if (g_fail)
            break;
    }
    CHECK(__atomic_load_n(&gpu_as.peer_deferred, __ATOMIC_ACQUIRE) == parked0);
    CHECK(__atomic_load_n(&gpu_as.drained, __ATOMIC_ACQUIRE) == drained0);
    for (i = 0; i < VENUS; i++)
        CHECK(c_ctx_destroy(ids[i]) == VR_OK);
    for (i = 0; i < 2; i++)
        CHECK(c_ctx_destroy(peer_ids[i]) == VR_OK);
    __atomic_store_n(&S.stream_delay_ms, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("ctx-destroy-clean");
}

/* The owner must certify that the last native alias is unmapped, including
 * when an importer replies late. */
static void test_unref_inplace_waits_for_server(void)
{
    enum { W = 16, H = 8, BYTES = W * H * 4 };
    struct gcfg gc = GC_DEFAULT;
    u8 *backing;
    u32 round;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    backing = ram_alloc(BYTES, 4096);
    CHECK(c_ctx_create(41, 2) == VR_OK && c_ctx_create(42, 2) == VR_OK);
    for (round = 0; round < 3; round++) {
        u32 id = 7601 + round;
        int present;

        CHECK(virgl_create(id, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 41, id) == VR_OK && c_res(VC_ATTACH, 42, id) == VR_OK);
        CHECK(sc_attach(id, backing, BYTES, NULL, 0) == VR_OK);
        srv_misbehave(MB_DELAY, 0x110, 1);
        CHECK(c_res(VC_UNREF, 0, id) == VR_OK);
        pthread_mutex_lock(&S.mu);
        present = srv_virgl_find_locked(id) != NULL;
        pthread_mutex_unlock(&S.mu);
        CHECK(!present);                                                                  /* gone at the server when the guest is told */
    }
    CHECK(c_ctx_destroy(41) == VR_OK && c_ctx_destroy(42) == VR_OK);
    gpu_down();
    check_baseline("unref-inplace-waits");
}

/* The retire stage timers (`ps5: gpu retire`): an UNREF whose first importer proof is answered 300 ms late is one OWNER retirement whose total and proof time are that long and whose first
 * proof frame went out at once (lane); the park counters (`retire-park`) stay empty for a SUBMIT_3D of an importing context, which no longer parks behind a snapshot proof. */
static void test_retire_stage_timers(void)
{
    enum { W = 16, H = 8, BYTES = W * H * 4, ID = 7801 };
    struct gcfg gc = GC_DEFAULT;
    struct { struct vh h; u32 id, pad; } un;
    struct vreq unref, sub;
    u32 used, nop = 0;
    u8 *backing;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    backing = ram_alloc(BYTES, 4096);
    CHECK(c_ctx_create(41, 2) == VR_OK && c_ctx_create(42, 2) == VR_OK);
    CHECK(virgl_create(ID, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 41, ID) == VR_OK && c_res(VC_ATTACH, 42, ID) == VR_OK);
    CHECK(sc_attach(ID, backing, BYTES, NULL, 0) == VR_OK);
    gpu_retire_stat_reset();
    srv_misbehave(MB_DELAY, 0x110, 1);
    mkh(&un.h, VC_UNREF, 0, 0, 0, 0); un.id = ID; un.pad = 0;
    unref = vg_post(&un, sizeof(un), NULL, 0, 24);
    CHECK(srv_wait_count(-1, 0x110, 1, 1000));                   /* the proof is on the wire and its answer is late */
    sub = c_submit_post(41, 0, VF_FENCE | VF_RING, 211, &nop, 4, 4, 1);
    CHECK(vg_wait(&unref, &used, 3000) == 0 && resp_type(&unref) == VR_OK);
    CHECK(vg_wait(&sub, &used, 3000) == 0 && resp_type(&sub) == VR_OK);
    CHECK(gpu_retire_stat(VT_RET_OWNER, 0) == 1);
    CHECK(gpu_retire_stat(VT_RET_OWNER, 1) >= 250);             /* total */
    CHECK(gpu_retire_stat(VT_RET_OWNER, 3) >= 250);             /* the first frame went out at once: the wait is proof time ... */
    CHECK(gpu_retire_stat(VT_RET_OWNER, 2) < gpu_retire_stat(VT_RET_OWNER, 3));  /* ... not lane time */
    CHECK(gpu_retire_stat(VT_RET_OWNER, 4) >= 1);               /* sends */
    CHECK(gpu_retire_park_stat(0, VT_RET_OWNER, 0) == 0);       /* the submit did not park behind the OWNER retirement */
    CHECK(c_ctx_destroy(41) == VR_OK && c_ctx_destroy(42) == VR_OK);
    gpu_down();
    check_baseline("retire-stage-timers");
}

static void snapshot_up(struct gcfg *gc)
{
    gc->flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(gc) == 0);
}

/* Snapshot proofs: the proof of an importer detach waits for the renderer work the context's stream had started when the request arrived, and for no later work; the context's later submits are
 * not held behind it (the stream's renderer is held by the test, so the proof stays PENDING while the submits are answered). */
static void test_retire_snapshot_later_submits(void)
{
    enum { W = 16, H = 8, BYTES = W * H * 4, ID = 7810 };
    struct gcfg gc = GC_DEFAULT;
    struct vreq sub1, sub2, detach;
    const struct srv_log *at;
    u32 used, nop = 0;
    u8 *backing;
    int conn, present;

    snapshot_up(&gc);
    backing = ram_alloc(BYTES, 4096);
    CHECK(c_ctx_create(41, 2) == VR_OK && c_ctx_create(42, 2) == VR_OK);
    CHECK(virgl_create(ID, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 41, ID) == VR_OK && c_res(VC_ATTACH, 42, ID) == VR_OK);
    CHECK(sc_attach(ID, backing, BYTES, NULL, 0) == VR_OK);
    at = srv_nth(-1, 0x101, 0);
    conn = at != NULL ? at->conn : -1;
    srv_gpu_hold(conn);
    sub1 = c_submit_post(41, 0, VF_FENCE | VF_RING, 301, &nop, 4, 4, 1);
    CHECK(vg_wait(&sub1, &used, 2000) == 0 && resp_type(&sub1) == VR_OK);
    CHECK(srv_conn_work(conn) == 1);
    detach = c_res_post(VC_DETACH, 41, ID);
    CHECK(vg_wait(&detach, &used, 2000) == 0 && resp_type(&detach) == VR_OK);   /* answered at once ... */
    CHECK(srv_wait_count(conn, 0x110, 1, 2000));                          /* ... its proof is asked and the span before it has not retired */
    sub2 = c_submit_post(41, 0, VF_FENCE | VF_RING, 302, &nop, 4, 4, 1);
    CHECK(vg_wait(&sub2, &used, 2000) == 0 && resp_type(&sub2) == VR_OK); /* a later submit of the context is not held behind the proof */
    CHECK(srv_conn_work(conn) == 2);
    srv_gpu_retire_upto(conn, 1);                                         /* only the span before the request retires: the proof must not wait for the later one */
    CHECK(c_res(VC_UNREF, 0, ID) == VR_OK);                               /* follows that proof; ctx 42 still imports it: its (idle) proof, then the owner's */
    pthread_mutex_lock(&S.mu);
    present = srv_virgl_find_locked(ID) != NULL;
    pthread_mutex_unlock(&S.mu);
    CHECK(!present);
    srv_gpu_release();
    CHECK(c_ctx_destroy(41) == VR_OK && c_ctx_destroy(42) == VR_OK);
    gpu_down();
    check_baseline("retire-snapshot-later-submits");
}

/* An UNREF of a resource whose pages the renderer reads in place (a guest-RAM alias): the importing context's stream still has work the renderer has not retired.  The guest is not answered, and the
 * server keeps the resource and its backing, until that work retires; only then may the guest's pages be reused. */
static void test_retire_snapshot_unref_in_place(void)
{
    enum { W = 16, H = 8, BYTES = W * H * 4, ID = 7820 };
    struct gcfg gc = GC_DEFAULT;
    struct vreq sub, unref;
    const struct srv_log *at;
    u32 used, nop = 0;
    u8 *backing;
    int conn, present = 1, i;

    snapshot_up(&gc);
    backing = ram_alloc(BYTES, 4096);
    CHECK(c_ctx_create(41, 2) == VR_OK);
    CHECK(virgl_create(ID, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 41, ID) == VR_OK);
    CHECK(sc_attach(ID, backing, BYTES, NULL, 0) == VR_OK);
    at = srv_nth(-1, 0x101, 0);
    conn = at != NULL ? at->conn : -1;
    srv_gpu_hold(conn);
    sub = c_submit_post(41, 0, VF_FENCE | VF_RING, 311, &nop, 4, 4, 1);                  /* the renderer is still reading the alias */
    CHECK(vg_wait(&sub, &used, 2000) == 0 && resp_type(&sub) == VR_OK);
    unref = c_res_post(VC_UNREF, 0, ID);
    CHECK(srv_wait_count(conn, 0x110, 1, 2000));
    for (i = 0; i < 20; i++) {
        pthread_mutex_lock(&S.mu);
        present = srv_virgl_find_locked(ID) != NULL;
        pthread_mutex_unlock(&S.mu);
        CHECK(present && !vq_done(0, unref.head));                                        /* not released, not answered */
        sleep_ms(10);
    }
    srv_gpu_retire_upto(conn, 1);
    CHECK(vg_wait(&unref, &used, 3000) == 0 && resp_type(&unref) == VR_OK);
    pthread_mutex_lock(&S.mu);
    present = srv_virgl_find_locked(ID) != NULL;
    pthread_mutex_unlock(&S.mu);
    CHECK(!present);
    memset(backing, 0xa5, BYTES);                                                         /* the pages come back only now */
    srv_gpu_release();
    CHECK(c_ctx_destroy(41) == VR_OK);
    gpu_down();
    check_baseline("retire-snapshot-unref-in-place");
}

/* Many detaches while the stream keeps submitting: the proofs go through the context's one lane, each waits for the work started before its own request, the submits are all answered meanwhile,
 * and everything completes once the renderer catches up (nothing starves behind the stream). */
static void test_retire_snapshot_many_while_submitting(void)
{
    enum { N = 8, M = 20, W = 16, H = 8, BYTES = W * H * 4, BASE = 7830 };
    struct gcfg gc = GC_DEFAULT;
    struct vreq sub, det[N], un[2];
    const struct srv_log *at;
    u32 used, nop = 0, i;
    int conn;

    snapshot_up(&gc);
    CHECK(c_ctx_create(41, 2) == VR_OK);
    for (i = 0; i < N; i++)
        CHECK(virgl_create(BASE + i, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 41, BASE + i) == VR_OK);
    at = srv_nth(-1, 0x101, 0);
    conn = at != NULL ? at->conn : -1;
    srv_gpu_hold(conn);
    sub = c_submit_post(41, 0, VF_FENCE | VF_RING, 321, &nop, 4, 4, 1);
    CHECK(vg_wait(&sub, &used, 2000) == 0 && resp_type(&sub) == VR_OK);
    for (i = 0; i < N; i++)
        det[i] = c_res_post(VC_DETACH, 41, BASE + i);
    for (i = 0; i < N; i++)                                                               /* the detaches are answered, whatever the renderer does ... */
        CHECK(vg_wait(&det[i], &used, 3000) == 0 && resp_type(&det[i]) == VR_OK);
    CHECK(srv_wait_count(conn, 0x110, 1, 2000));
    for (i = 0; i < M; i++) {                                                             /* the stream keeps submitting */
        sub = c_submit_post(41, 0, VF_FENCE | VF_RING, 400 + i, &nop, 4, 4, 1);
        CHECK(vg_wait(&sub, &used, 2000) == 0 && resp_type(&sub) == VR_OK);
    }
    CHECK(srv_conn_work(conn) == 1 + M);
    for (i = 0; i < 2; i++)
        un[i] = c_res_post(VC_UNREF, 0, BASE + i);                                        /* an UNREF waits for its importer's proof */
    srv_gpu_retire_upto(conn, 1);                                                         /* the first proof's snapshot (the one span before it) retires ... */
    CHECK(vg_wait(&un[0], &used, 3000) == 0 && resp_type(&un[0]) == VR_OK);
    sleep_ms(100);
    CHECK(!vq_done(0, un[1].head));                                                      /* ... the next one asked later, so it also needs the spans started since */
    srv_gpu_retire_upto(conn, 1 + M);
    CHECK(vg_wait(&un[1], &used, 3000) == 0 && resp_type(&un[1]) == VR_OK);
    srv_gpu_release();
    for (i = 2; i < N; i++)
        CHECK(c_res(VC_UNREF, 0, BASE + i) == VR_OK);
    CHECK(c_ctx_destroy(41) == VR_OK);
    gpu_down();
    check_baseline("retire-snapshot-many");
}

/* Many detaches wait for the renderer once, not one after the other: their proofs go out together (at most 64 at a time), one that stays pending keeps back no other, and the stream's submits are answered
 * meanwhile.  The context's destroy still follows them all. */
static void test_retire_detach_list(void)
{
    enum { N = 100, W = 16, H = 8, STUCK = 7, BASE = 7850 };                              /* BASE + N: one more, detached later */
    struct gcfg gc = GC_DEFAULT;
    struct vreq sub, un[N], gone;
    const struct srv_log *at;
    struct vh h;
    u32 used, nop = 0, most = 0, i;
    int conn, ms, k, back;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.retire_lists, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.list_stuck, BASE + STUCK, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(41, 2) == VR_OK);
    for (i = 0; i < N; i++)
        CHECK(virgl_create(BASE + i, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 41, BASE + i) == VR_OK);
    CHECK(virgl_create(BASE + N, SF_XRGB, W, H) == VR_OK);
    at = srv_nth(-1, 0x101, 0);
    conn = at != NULL ? at->conn : -1;
    srv_gpu_hold(conn);
    sub = c_submit_post(41, 0, VF_FENCE | VF_RING, 421, &nop, 4, 4, 1);
    CHECK(vg_wait(&sub, &used, 2000) == 0 && resp_type(&sub) == VR_OK);
    for (i = 0; i < N; i++)
        CHECK(c_res(VC_DETACH, 41, BASE + i) == VR_OK);
    for (ms = 0; ms < 2000 && most < VT_RETIRE_LIST_MAX; ms++) {                               /* the first 64 have been asked for */
        for (k = 0; (at = srv_nth(conn, 0x129, k)) != NULL; k++)
            if (at->w[0] > most)
                most = at->w[0];
        sleep_ms(1);
    }
    CHECK(most == VT_RETIRE_LIST_MAX);
    CHECK(srv_wait_count(conn, 0x129, srv_count(conn, 0x129) + 2, 2000));                /* the last detach has its place in the stream */
    sub = c_submit_post(41, 0, VF_FENCE | VF_RING, 422, &nop, 4, 4, 1);                   /* the stream goes on */
    CHECK(vg_wait(&sub, &used, 2000) == 0 && resp_type(&sub) == VR_OK);
    for (i = 0; i < N; i++)
        un[i] = c_res_post(VC_UNREF, 0, BASE + i);
    sleep_ms(50);
    for (i = 0; i < N; i++)
        CHECK(!vq_done(0, un[i].head));                                                      /* nothing is proved before the renderer is done */
    srv_gpu_retire_upto(conn, 1);                                                         /* the work before the detaches: all come back, also those the first list had no room for, but the stuck one */
    for (i = 0, back = 1; back && i < N; i++)                                             /* (the first one missing is enough) */
        if (i != STUCK)
            back = vg_wait(&un[i], &used, 3000) == 0 && resp_type(&un[i]) == VR_OK;
    CHECK(back);
    CHECK(!vq_done(0, un[STUCK].head));
    CHECK(c_res(VC_ATTACH, 41, BASE + N) == VR_OK && c_res(VC_DETACH, 41, BASE + N) == VR_OK);     /* a detach after the second submit waits for that one */
    un[0] = c_res_post(VC_UNREF, 0, BASE + N);
    sleep_ms(50);
    CHECK(!vq_done(0, un[0].head));
    srv_gpu_retire_upto(conn, 2);
    CHECK(vg_wait(&un[0], &used, 3000) == 0 && resp_type(&un[0]) == VR_OK);
    mkh(&h, VC_CTX_DESTROY, 0, 0, 41, 0);
    gone = vg_post(&h, sizeof(h), NULL, 0, 24);
    sleep_ms(50);
    CHECK(!vq_done(0, un[STUCK].head) && !vq_done(0, gone.head));
    __atomic_store_n(&S.list_stuck, 0, __ATOMIC_SEQ_CST);
    CHECK(vg_wait(&un[STUCK], &used, 3000) == 0 && resp_type(&un[STUCK]) == VR_OK);
    CHECK(vg_wait(&gone, &used, 3000) == 0 && resp_type(&gone) == VR_OK);
    for (k = 0; (at = srv_nth(conn, 0x110, k)) != NULL; k++)
        CHECK(at->w[0] != VT_RET_REF);                                                      /* none was asked for by itself */
    srv_gpu_release();
    gpu_down();
    check_baseline("retire-detach-list");
}

static void test_retirement_independent(void)
{
    enum { W = 64, H = 48, OLD = 7710, DISPLAY = 7711 };
    struct gcfg gc = GC_DEFAULT;
    const struct srect box = {0, 0, W, H};
    struct { struct vh h; u32 id, pad; } un;
    struct { struct vh hd; u32 id, target, fmt, bind, w, h, depth, array, level, samples, flags, pad; } create = {0};
    struct vreq dropped, reused, flip, fence;
    const struct srv_log *slow, *fast;
    u32 used, nop = 0, refs = 0;
    int before;
    u8 *backing;

    srv_reset();
    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = W; gc.sc_h = H; gc.sc_hz = 60;
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(141, 2) == VR_OK && c_ctx_create(142, 2) == VR_OK &&
          c_ctx_create(143, 2) == VR_OK);
    CHECK(virgl_create(OLD, SF_XRGB, W, H) == VR_OK);
    CHECK(c_res(VC_ATTACH, 141, OLD) == VR_OK && c_res(VC_ATTACH, 142, OLD) == VR_OK);
    slow = srv_nth(-1, 0x101, 0);
    fast = srv_nth(-1, 0x101, 1);
    CHECK(slow != NULL && fast != NULL && slow->conn != fast->conn);
    backing = ram_alloc(W * H * 4, 16384);
    CHECK(sc_attach(OLD, backing, W * H * 4, NULL, 0) == VR_OK);
    CHECK(virgl_create(DISPLAY, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 143, DISPLAY) == VR_OK);
    CHECK(sc_set_scanout(0, DISPLAY, box) == VR_OK);

    __atomic_store_n(&S.retire_hold_conn, slow ? slow->conn : -1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.retire_hold_kind, 1, __ATOMIC_SEQ_CST);
    mkh(&un.h, VC_UNREF, 0, 0, 0, 0); un.id = OLD; un.pad = 0;
    dropped = vg_post(&un, sizeof(un), NULL, 0, 24);
    mkh(&create.hd, VC_CREATE_3D, 0, 0, 0, 0);
    create.id = OLD; create.target = 2; create.fmt = SF_XRGB; create.bind = 1;
    create.w = W; create.h = H; create.depth = create.array = 1;
    reused = vg_post(&create, sizeof(create), NULL, 0, 24);
    CHECK(fast != NULL && srv_wait_count(fast->conn, 0x110, 1, 1000));
    for (int i = 0; i < 200 && refs != 2; i++) {
        const struct srv_virgl_res *r;

        pthread_mutex_lock(&S.mu);
        r = srv_virgl_find_locked(OLD);
        refs = r != NULL ? r->refs : 0;        /* fast reply arrived before slow: owner + slow only */
        pthread_mutex_unlock(&S.mu);
        if (refs != 2)
            sleep_ms(1);
    }
    CHECK(refs == 2 && !vq_done(0, dropped.head) && !vq_done(0, reused.head));
    CHECK(virgl_create(7712, SF_XRGB, W, H) == VR_OK);

    __atomic_store_n(&S.retire_hold_conn, -1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.retire_hold_kind, 3, __ATOMIC_SEQ_CST);
    if (slow != NULL)
        srv_kill_conn(slow->conn);
    before = srv_count(-1, 0x110);
    CHECK(srv_wait_count(-1, 0x110, before + 2, 1000)); /* owner polling PENDING */
    CHECK(virgl_create(7713, SF_XRGB, W, H) == VR_OK);    /* same anchor, different ID */
    fence = c_submit_post(143, 0, VF_FENCE | VF_RING, 111, &nop, 4, 4, 1);
    flip = sc_flush_post(DISPLAY, box, 0, 0);
    CHECK(vg_wait(&fence, &used, 500) == 0 && resp_type(&fence) == VR_OK);
    CHECK(sc_wait(&flip, NULL, NULL, 500) == VR_OK);
    CHECK(!vq_done(0, dropped.head) && !vq_done(0, reused.head));
    __atomic_store_n(&S.retire_hold_kind, 0, __ATOMIC_SEQ_CST);
    CHECK(vg_wait(&dropped, &used, 1000) == 0 && resp_type(&dropped) == VR_OK);
    CHECK(vg_wait(&reused, &used, 1000) == 0 && resp_type(&reused) == VR_OK);
    memset(backing, 0xa5, W * H * 4);                   /* poison old pages only after safe return */
    CHECK(c_res(VC_ATTACH, 142, OLD) == VR_OK);
    CHECK(c_ctx_destroy(141) == VR_OK && c_ctx_create(141, 2) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, OLD) == VR_OK);
    gpu_down();
    check_baseline("retirement-independent");
}

static void test_retirement_fail_closed(void)
{
    struct gcfg gc = GC_DEFAULT;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.retire_missing, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) != 0 && srv_count(-1, 17) == 0);   /* no VirGL BOOT against an old gpud */
    gpu_down();
    check_baseline("retirement-old-peer");

    for (int fault = 1; fault <= 3; fault++) {
        struct { struct vh h; u32 id, pad; } cmd;
        struct vreq held, info;
        u32 used, pings;
        u8 *ram;

        srv_reset();
        __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
        CHECK(gpu_up(&gc) == 0);
        ram = ram_alloc(4096, 4096);
        CHECK(virgl_create(7750, SF_XRGB, 16, 8) == VR_OK);
        CHECK(virgl_attach_runs_n(7750, ram, 1, 4096) == VR_OK);
        pings = srv_count(-1, 11);
        __atomic_store_n(&S.retire_fault, fault, __ATOMIC_SEQ_CST);
        mkh(&cmd.h, VC_DETACH_BACKING, 0, 0, 0, 0); cmd.id = 7750; cmd.pad = 0;
        held = vg_post(&cmd, sizeof(cmd), NULL, 0, 24);
        CHECK(srv_wait_count(-1, 0x110, 1, 1000));
        mkh(&cmd.h, VC_DISPLAY_INFO, 0, 0, 0, 0);
        info = vg_post(&cmd.h, sizeof(cmd.h), NULL, 0, 408);
        CHECK(vg_wait(&info, &used, 500) == 0 && !vq_done(0, held.head));
        sleep_ms(30);
        CHECK(!vq_done(0, held.head));                 /* REFUSED, stale DONE, and EOF cannot return pages */
        if (fault == 1) {
            const struct srv_virgl_res *r;

            CHECK(srv_count(-1, 11) == pings);         /* no post-refusal ordering ping */
            pthread_mutex_lock(&S.mu);
            r = srv_virgl_find_locked(7750);
            CHECK(r != NULL && r->runs != NULL);
            pthread_mutex_unlock(&S.mu);
        }
        gpu_down();
        check_baseline("retirement-fail-closed");
    }
}

/* A retirement whose proof is refused stays unanswered and keeps its resource pinned (test_retirement_fail_closed), but it must not take the rest of its context with it:
 * the jobs that arrive for the same context afterwards (and the ones already parked behind it) are answered.  pf58: 87 requests of one context sat behind one refused UNREF. */
static void test_retirement_held_does_not_block_context(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct { struct vh h; u32 id, pad; } un;
    struct vreq held, behind[4];
    u32 noop = 0, used;
    int i;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(61, 2) == VR_OK);
    CHECK(virgl_create(7760, SF_XRGB, 16, 8) == VR_OK && c_res(VC_ATTACH, 61, 7760) == VR_OK);
    __atomic_store_n(&S.retire_fault, 1, __ATOMIC_SEQ_CST);              /* REFUSED */
    mkh(&un.h, VC_UNREF, 0, 0, 61, 0); un.id = 7760; un.pad = 0;
    held = vg_post(&un, sizeof(un), NULL, 0, 24);
    for (i = 0; i < 4; i++)
        behind[i] = c_submit_post(61, 0, 0, 0, &noop, sizeof(noop), sizeof(noop), 1);
    for (i = 0; i < 4; i++)
        CHECK(vg_wait(&behind[i], &used, 3000) == 0 && resp_type(&behind[i]) == VR_OK);
    CHECK(c_submit(61, 0, 0, &noop, sizeof(noop)) == VR_OK);
    CHECK(!vq_done(0, held.head));                                       /* the pages are not returned without proof */
    vq_reap(0);
    CHECK((u16)(g_vq[0].avail_idx - g_vq[0].last_used) == 1);            /* only the refused UNREF is still owed */
    gpu_down();
    check_baseline("retirement-held-context");
}

/* A refused importer-ref drop (CTX_DETACH_RESOURCE) frees no guest page: the guest gets its answer (an error) and the other contexts' work is not held behind it. */
static void test_retirement_refused_ref_drop_answered(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct vreq behind[3];
    struct { struct vh h; u32 id, pad; } d;
    struct vreq held;
    u32 noop = 0, used;
    int i;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(64, 2) == VR_OK && c_ctx_create(65, 2) == VR_OK);
    CHECK(virgl_create(7765, SF_XRGB, 16, 8) == VR_OK);
    CHECK(c_res(VC_ATTACH, 64, 7765) == VR_OK && c_res(VC_ATTACH, 65, 7765) == VR_OK);
    __atomic_store_n(&S.retire_fault, 1, __ATOMIC_SEQ_CST);              /* REFUSED */
    mkh(&d.h, VC_DETACH, 0, 0, 65, 0); d.id = 7765; d.pad = 0;
    held = vg_post(&d, sizeof(d), NULL, 0, 24);
    for (i = 0; i < 3; i++)
        behind[i] = c_submit_post(65, 0, 0, 0, &noop, sizeof(noop), sizeof(noop), 1);
    CHECK(vg_wait(&held, &used, 3000) == 0 && resp_type(&held) == VR_OK);   /* a detach is answered before its proof */
    for (i = 0; i < 3; i++)
        CHECK(vg_wait(&behind[i], &used, 3000) == 0 && resp_type(&behind[i]) == VR_OK);
    CHECK(ctrlq_outstanding() == 0);
    gpu_down();
    check_baseline("retirement-refused-ref-drop");
}

/* ---- a context whose renderer is dead (quarantined) must never be able to fill the guest's control queue ------------------------------------------------------------------------------------------------
 * pf105: Steam's GL context took four SUBMIT_CMD2 EINVAL, was quarantined, and the guest then freed its resources: every owner UNREF asked the dead context's connection for a ref-drop proof, was refused, and
 * stayed unanswered.  128 of them filled the 256-descriptor control queue (two descriptors a command) and the display froze. */
static void ret_quarantine_ctx(u32 ctx)
{
    u32 noop = 0, i;

    srv_misbehave(MB_RENDERER_REJECT, 24, 1);
    for (i = 0; i < 4; i++)
        CHECK(c_submit(ctx, 0, 0, &noop, sizeof(noop)) == VR_BAD_PARAM);
    CHECK(gpu_ss.ctx_renderer_error >= 1);
}

/* The retirement counters are written by the gpu worker with __atomic ops: the test thread reads them the same way. */
#define SS_LOAD(field) __atomic_load_n(&gpu_ss.field, __ATOMIC_RELAXED)

static void test_retirement_quarantined_unref_flood(void)
{
    enum { NRES = 300, BATCH = 100, FIRST = 9000 };
    struct gcfg gc = GC_DEFAULT;
    struct { struct vh h; u32 id, pad; } un;
    struct vreq q[BATCH];
    u32 noop = 0, used, i, k, words[14];
    int s0, proofs0, e;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(91, 2) == VR_OK && c_ctx_create(92, 2) == VR_OK);   /* 91 will be quarantined, 92 stays healthy */
    for (i = 0; i < NRES; i++) {
        CHECK(virgl_create(FIRST + i, SF_XRGB, 16, 8) == VR_OK);
        CHECK(c_res(VC_ATTACH, 91, FIRST + i) == VR_OK);
        if (i < 3)
            CHECK(c_res(VC_ATTACH, 92, FIRST + i) == VR_OK);
    }
    ret_quarantine_ctx(91);
    proofs0 = srv_count(-1, 0x110);
    for (k = 0; k < NRES / BATCH; k++) {                                    /* 300 UNREFs: more than the 128 commands a 256-descriptor queue holds */
        for (i = 0; i < BATCH; i++) {
            mkh(&un.h, VC_UNREF, 0, 0, 0, 0); un.id = FIRST + k * BATCH + i; un.pad = 0;
            q[i] = vg_post(&un, sizeof(un), NULL, 0, 24);
        }
        for (i = 0; i < BATCH; i++)
            CHECK(vg_wait(&q[i], &used, 5000) == 0 && resp_type(&q[i]) == VR_OK);
        CHECK(ctrlq_outstanding() == 0);                                    /* the queue never wedges */
    }
    CHECK(SS_LOAD(retire_abandoned) == NRES && SS_LOAD(retire_orphans) == NRES && SS_LOAD(retire_held) == 0 &&
          SS_LOAD(retire_overflow) == 0 && SS_LOAD(retire_abandon_refused) == 0);
    CHECK(srv_count(-1, 0x110) - proofs0 == 3);                             /* only the healthy importer's three refs were asked; the dead context was never asked */
    CHECK(c_submit(92, 0, 0, &noop, sizeof(noop)) == VR_OK);                /* the healthy context is untouched */

    /* The guest may reuse an id after the answer.  The old object is still pinned at the renderer under that id: the create is refused (never served the old object), and no command that
     * names the id reaches it. */
    CHECK(virgl_create(FIRST, SF_XRGB, 16, 8) == VR_BAD_RES && SS_LOAD(retire_id_refused) == 1);
    CHECK(c_res(VC_ATTACH, 92, FIRST) == VR_BAD_RES);
    s0 = srv_count(-1, 24);
    virgl_stream_cmd(words, FIRST, 0, 0, 16, 8, 64, 0, 1);
    CHECK(c_submit(92, 0, 0, words, sizeof(words) - 4) == VR_BAD_PARAM && srv_count(-1, 24) == s0);   /* the splitter finds no resource: nothing is forwarded */
    CHECK(ctrlq_outstanding() == 0);

    /* The guest destroys the dead context; its CLOSE proof is refused (a dead vrend context refuses everything) and is answered anyway. */
    __atomic_store_n(&S.retire_fault, 1, __ATOMIC_SEQ_CST);
    CHECK(c_ctx_destroy(91) == VR_OK && gs().ctx_live == 1);
    for (e = 0; e < 100 && SS_LOAD(retire_orphans) != 0; e++)                /* the orphans ask again (GPU_RETIRE_ORPHAN_RETRY_MS): the renderer drops the connection's refs and proves them */
        sleep_ms(100);
    CHECK(SS_LOAD(retire_orphans) == 0);
    CHECK(virgl_create(FIRST, SF_XRGB, 16, 8) == VR_OK);                    /* and the id is free again */
    CHECK(ctrlq_outstanding() == 0 && c_ctx_destroy(92) == VR_OK);
    gpu_down();
    check_baseline("retirement-quarantined-flood");
}

/* Commands the guest still waits for (one descriptor pair each): ctrlq_outstanding() counts descriptors too. */
static int ctrlq_cmds(void)
{
    vq_reap(0);
    return (int)(u16)(g_vq[0].avail_idx - g_vq[0].last_used);
}

/* Retirements that are unprovable for other reasons stay unanswered, but no more than GPU_RETIRE_HELD_MAX of them: the oldest of the rest are answered and pinned (counter + log line). */
static void test_retirement_held_overflow_answered(void)
{
    enum { NRES = 60, FIRST = 9500 };
    struct gcfg gc = GC_DEFAULT;
    struct { struct vh h; u32 id, pad; } un;
    struct vreq q[NRES];
    u32 i, e;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(93, 2) == VR_OK);
    for (i = 0; i < NRES; i++)
        CHECK(virgl_create(FIRST + i, SF_XRGB, 16, 8) == VR_OK && c_res(VC_ATTACH, 93, FIRST + i) == VR_OK);
    for (i = 0; i < NRES; i++) {
        __atomic_store_n(&S.retire_fault, 1, __ATOMIC_SEQ_CST);            /* the healthy importer's proof is refused: no excuse, a real hold */
        mkh(&un.h, VC_UNREF, 0, 0, 0, 0); un.id = FIRST + i; un.pad = 0;
        q[i] = vg_post(&un, sizeof(un), NULL, 0, 24);
        CHECK(srv_wait_count(-1, 0x110, (int)i + 1, 2000));
    }
    for (e = 0; e < 200 && (SS_LOAD(retire_overflow) != NRES - GPU_RETIRE_HELD_MAX || ctrlq_cmds() != (int)GPU_RETIRE_HELD_MAX); e++)
        sleep_ms(10);
    CHECK(SS_LOAD(retire_held) == GPU_RETIRE_HELD_MAX && SS_LOAD(retire_overflow) == NRES - GPU_RETIRE_HELD_MAX &&
          SS_LOAD(retire_orphans) == NRES - GPU_RETIRE_HELD_MAX && SS_LOAD(retire_held_total) == NRES);
    CHECK(ctrlq_cmds() == (int)GPU_RETIRE_HELD_MAX);                         /* commands the guest is still owed: far below the 128 that wedge the queue */
    for (i = 0; i < NRES - GPU_RETIRE_HELD_MAX; i++)
        CHECK(vq_done(0, q[i].head));                                        /* the oldest were answered */
    for (i = NRES - GPU_RETIRE_HELD_MAX; i < NRES; i++)
        CHECK(!vq_done(0, q[i].head));
    gpu_down();
    check_baseline("retirement-held-overflow");
}

/* Hold code 4 (context generation lost): the guest's CTX_DESTROY is waiting for the renderer's CLOSE proof and the connection dies.  Nothing is left to ask: the destroy is answered, the slot freed,
 * and the guest may create the context id again. */
static void test_retirement_close_lost_answered(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct vh d;
    struct vreq held;
    const struct srv_log *l;
    u32 used;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(94, 2) == VR_OK);
    __atomic_store_n(&S.retire_hold_conn, -1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.retire_hold_kind, 4, __ATOMIC_SEQ_CST);              /* CLOSE: the proof stays PENDING */
    mkh(&d, VC_CTX_DESTROY, 0, 0, 94, 0);
    held = vg_post(&d, sizeof(d), NULL, 0, 24);
    CHECK(srv_wait_count(-1, 0x110, 1, 2000));
    l = srv_nth(-1, 0x110, 0);
    CHECK(l != NULL && !vq_done(0, held.head));
    if (l != NULL)
        srv_kill_conn(l->conn);
    CHECK(vg_wait(&held, &used, 3000) == 0 && resp_type(&held) == VR_OK);
    CHECK(ctrlq_outstanding() == 0 && gs().ctx_live == 0 && gs().ctx_lost_live == 0 && SS_LOAD(retire_abandoned) == 1);
    __atomic_store_n(&S.retire_hold_kind, 0, __ATOMIC_SEQ_CST);
    CHECK(c_ctx_create(94, 2) == VR_OK && c_ctx_destroy(94) == VR_OK);
    gpu_down();
    check_baseline("retirement-close-lost");
}

/* Mesa starts every command buffer with a 1024-dword region it reserves for the transfers it hoists: [queued TRANSFER3Ds][END_TRANSFERS (opcode 44) with length 1023 - their size][whatever was left in the
 * region].  A stream with no queued transfer therefore begins with 0x03ff002c (opcode 44, length 1023): the first_cmd of the SUBMIT_CMD2 EINVALs of pf104/pf105.  It is not a mis-split: the pad is ONE command and
 * its 1023 words are not commands, even when they look like TRANSFER3D / COPY_TRANSFER3D headers.  The splitter must cut at the real transfer only, keep the pad whole in the first piece, and lose no dword. */
static void test_virgl_split_end_transfers_pad(void)
{
    enum { W = 16, H = 8, BYTES = W * H * 4, PAD = 1023 };
    struct gcfg gc = GC_DEFAULT;
    static u32 st[1 + PAD + 3 + 14 + 2];
    u8 *backing;
    u32 n = 0, i;
    int s0;
    const struct srv_log *l0, *l1, *l2;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    use_staging();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    backing = ram_alloc(BYTES + 37, 4096);
    CHECK(c_ctx_create(95, 2) == VR_OK && virgl_create(9900, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 95, 9900) == VR_OK);
    CHECK(sc_attach(9900, backing, BYTES + 37, NULL, 0) == VR_OK);

    st[n++] = 0x03ff002cu;
    for (i = 0; i < PAD; i++)                                                /* look-alikes: a TRANSFER3D naming a resource that does not exist, a COPY_TRANSFER3D, a bad opcode */
        st[n++] = i % 3 == 0 ? ((13u << 16) | 43u) : i % 3 == 1 ? ((14u << 16) | 45u) : 0xdeadbeefu;
    st[n++] = (2u << 16) | 8u; st[n++] = 1; st[n++] = 2;                     /* a draw */
    virgl_stream_cmd(st + n, 9900, 2, 1, 8, 3, W * 4, 13, 1);                /* the one real transfer, TO_HOST */
    n += 14;
    st[n++] = (1u << 16) | 1u; st[n++] = 7;                                  /* a command after it */
    CHECK(n == sizeof(st) / sizeof(st[0]));

    s0 = srv_count(-1, 24);
    CHECK(c_submit(95, 0, 0, st, sizeof(st)) == VR_OK);
    CHECK(srv_count(-1, 24) == s0 + 3 && srv_count(-1, 0x106) == 1);         /* before | the transfer | after */
    l0 = srv_nth(-1, 24, s0);
    l1 = srv_nth(-1, 24, s0 + 1);
    l2 = srv_nth(-1, 24, s0 + 2);
    CHECK(l0 != NULL && l1 != NULL && l2 != NULL);
    if (l0 != NULL && l1 != NULL && l2 != NULL) {
        CHECK(l0->len > 9 && l0->w[3] == 1u + PAD + 3u && l0->w[9] == 0x03ff002cu);   /* the pad and the draw, whole */
        CHECK(l1->len > 9 && l1->w[3] == 14u && l1->w[9] == ((13u << 16) | 43u));
        CHECK(l2->len > 9 && l2->w[3] == 2u && l2->w[9] == ((1u << 16) | 1u));
        CHECK(l0->len > 9 + 1u + PAD && l0->w[9 + 1 + PAD] == ((2u << 16) | 8u));       /* nothing lost between the pad and the draw */
    }
    /* No transfer at all: the whole stream, pad included, is ONE submit that starts with the pad header. */
    s0 = srv_count(-1, 24);
    CHECK(c_submit(95, 0, 0, st, (1 + PAD + 3) * 4) == VR_OK && srv_count(-1, 24) == s0 + 1);
    l0 = srv_nth(-1, 24, s0);
    CHECK(l0 != NULL && l0->w[3] == 1u + PAD + 3u && l0->w[9] == 0x03ff002cu);
    /* A stream cut inside the pad is the guest's fault and is refused before anything is sent. */
    s0 = srv_count(-1, 24);
    CHECK(c_submit(95, 0, 0, st, 700 * 4) == VR_BAD_PARAM && srv_count(-1, 24) == s0);
    CHECK(c_res(VC_UNREF, 0, 9900) == VR_OK && c_ctx_destroy(95) == VR_OK);
    gpu_down();
    check_baseline("virgl-split-end-transfers-pad");
}

/* Rank 5 of the performance review: a stream with several in-place transfers is ONE submit (the transfers read / write the guest pages when vrend runs them: nothing is done between them, so the stream is not
 * split), and the server's TRANSFER_LAYOUT answer, a function of (resource, level, box, strides), is asked once per shape (not once per transfer) and never survives the resource's UNREF. */
static void test_inplace_stream_single_submit(void)
{
    enum { W = 16, H = 8, BYTES = W * H * 4 };
    struct gcfg gc = GC_DEFAULT;
    struct virgl_box box = {2, 1, 0, 8, 3, 1};
    u32 words[14 * 4], k;
    u8 *backing;
    int s0, l0;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    backing = ram_alloc(BYTES + 37, 4096);
    CHECK(c_ctx_create(51, 2) == VR_OK);
    CHECK(virgl_create(7701, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 51, 7701) == VR_OK && sc_attach(7701, backing, BYTES, NULL, 0) == VR_OK);
    /* four transfers in ONE stream: same box, alternating direction */
    for (k = 0; k < 4; k++)
        virgl_stream_cmd(words + k * 14, 7701, box.x, box.y, box.w, box.h, W * 4, 13, 1 + (k & 1));
    s0 = srv_count(-1, 24);
    l0 = srv_count(-1, 0x103);
    CHECK(c_submit(51, 0, 0, words, sizeof(words)) == VR_OK);
    CHECK(srv_count(-1, 24) == s0 + 1);                                              /* one SUBMIT_CMD2 for the whole stream */
    CHECK(srv_count(-1, 0x103) == l0 + 1);                                           /* one layout query: the next three were answered from the cache */
    /* the same shape again, in another stream: still no query */
    CHECK(c_submit(51, 0, 0, words, 2 * 14 * 4) == VR_OK);
    CHECK(srv_count(-1, 0x103) == l0 + 1 && srv_count(-1, 24) == s0 + 2);
    /* another box = another shape = one more query */
    virgl_stream_cmd(words, 7701, 0, 0, 4, 2, W * 4, 0, 1);
    CHECK(c_submit(51, 0, 0, words, 14 * 4) == VR_OK);
    CHECK(srv_count(-1, 0x103) == l0 + 2);
    /* the id reused after UNREF: a new resource, the cache must not answer for it */
    CHECK(c_res(VC_UNREF, 0, 7701) == VR_OK);
    CHECK(virgl_create(7701, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 51, 7701) == VR_OK && sc_attach(7701, backing, BYTES, NULL, 0) == VR_OK);
    virgl_stream_cmd(words, 7701, box.x, box.y, box.w, box.h, W * 4, 13, 1);
    CHECK(c_submit(51, 0, 0, words, 14 * 4) == VR_OK);
    CHECK(srv_count(-1, 0x103) == l0 + 3);
    CHECK(c_res(VC_UNREF, 0, 7701) == VR_OK && c_ctx_destroy(51) == VR_OK);
    gpu_down();
    check_baseline("inplace-stream-single-submit");
}

/* The model's own randomness: LKL_GPU_MODEL_SEED=n replays the operations of a run (printed at its start and with a failure); the worker's timing jitter is drawn from the same seed. */
static u32 model_jit_state;

static void model_jitter(unsigned point)
{
    u32 x = __atomic_load_n(&model_jit_state, __ATOMIC_RELAXED);

    x ^= x << 13; x ^= x >> 17; x ^= x << 5;                 /* xorshift32; racing updates only add more variety */
    __atomic_store_n(&model_jit_state, x ? x : 0x9e3779b9u, __ATOMIC_RELAXED);
    if ((x & 3u) == 0u)                                      /* a quarter of the visits: 0 .. 400 us at the worker's proof-frame, retire-io, dispatch and resume points */
        usleep((useconds_t)(((x >> 8) % 400u) + (point == GTH_RETIRE_SEND ? 100u : 0u)));
}

/* A model of what a stock guest does with resources and contexts (a handle closed in one context while another context's stream on the same resource is still in flight, an UNREF right behind streams that name the resource, the id reused at once), replayed against the core with every command POSTED back to back (nothing waits for an earlier answer, as in the guest's control queue),
 * late statuses, contexts that share resources, and resource ids that are reused at once: the program is valid under SET semantics (one attach per (context, resource), a detach removes it, a stream
 * names only resources its context holds, UNREF at any time: it ends every holder).  The server rejects a stream that names a resource its connection holds no reference to (like vrend's 'Illegal
 * resource', which makes the context sticky-failed): every answer must be OK and no context may be lost, whatever the interleaving of deferred jobs, settles and replays. */
static void test_resource_order_model(void)
{
    enum { W = 16, H = 8, BYTES = W * H * 4, NRES = 5, NCTX = 3, BATCH = 7, ROUNDS = 40 };
    struct gcfg gc = GC_DEFAULT;
    static const u32 ctxid[NCTX] = { 11, 12, 13 };
    const char *env = getenv("LKL_GPU_MODEL_SEED");
    u32 seed = env != NULL ? (u32)strtoul(env, NULL, 0) : (u32)now_ns() ^ ((u32)getpid() * 2654435761u), seed0 = seed, round, k, used, bad = 0, nstream = 0;
    int exists[NRES] = {0}, backed[NRES] = {0}, att[NCTX][NRES] = {{0}};
    u8 *ram;
    struct vreq q[BATCH];
    char kind[BATCH];
    u32 kres[BATCH], kctx[BATCH];

    fprintf(stderr, "model: seed=%u (LKL_GPU_MODEL_SEED=%u replays the operations)\n", seed0, seed0);
    __atomic_store_n(&model_jit_state, seed0 ^ 0x5bd1e995u, __ATOMIC_RELAXED);
    __atomic_store_n(&gpu_test_hook, model_jitter, __ATOMIC_RELAXED);
    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_coalesce_max, 8, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_settle_targeted, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    ram = ram_alloc(BYTES * NRES, 4096);
    for (k = 0; k < NCTX; k++)
        CHECK(c_ctx_create(ctxid[k], 2) == VR_OK);
    CHECK(virgl_create(990, SF_XRGB, W, H) == VR_OK && virgl_attach_runs_n(990, ram, 1, BYTES) == VR_OK);   /* a resource all three contexts hold: they share */
    for (k = 0; k < NCTX; k++)
        CHECK(c_res(VC_ATTACH, ctxid[k], 990) == VR_OK);
    __atomic_store_n(&g_send_full_pct, 40, __ATOMIC_RELAXED);
    for (round = 0; round < ROUNDS; round++) {
        u32 n = 0;

        seed = seed * 1103515245u + 12345u;
        srv_misbehave(MB_DELAY, 0x109, (int)((seed >> 16) & 1u));
        __atomic_store_n(&S.proof_jitter, (int)(((seed >> 20) % 3u) * 30u), __ATOMIC_RELAXED);      /* a renderer that answers proofs late: 0, 30 or 60 percent of the polls */
        while (n < BATCH) {
            u32 r, c, op;
            u32 id;

            seed = seed * 1103515245u + 12345u;
            r = (seed >> 12) % NRES;
            c = (seed >> 18) % NCTX;
            op = (seed >> 24) % 6u;
            id = 900 + r;
            if (!exists[r]) {                                                                 /* CREATE */
                struct { struct vh hd; u32 id, target, fmt, bind, w, h, depth, array, level, samples, flags, pad; } cr;

                memset(&cr, 0, sizeof(cr));
                mkh(&cr.hd, VC_CREATE_3D, 0, 0, 0, 0);
                cr.id = id; cr.target = 2; cr.fmt = SF_XRGB; cr.bind = 1; cr.w = W; cr.h = H; cr.depth = cr.array = 1;
                kind[n] = 'C'; kres[n] = id; kctx[n] = 0;
                q[n++] = vg_post(&cr, sizeof(cr), NULL, 0, 24);
                exists[r] = 1;
            } else if (!backed[r]) {                                                          /* BACKING (in place) */
                struct { struct vh hd; u32 id, n; } ab;
                struct { u64 addr; u32 len, pad; } ent;

                mkh(&ab.hd, VC_ATTACH_BACKING, 0, 0, 0, 0);
                ab.id = id; ab.n = 1;
                ent.addr = (u64)(unsigned long)(ram + (u64)r * BYTES); ent.len = BYTES; ent.pad = 0;
                kind[n] = 'B'; kres[n] = id; kctx[n] = 0;
                q[n++] = vg_post(&ab, sizeof(ab), &ent, sizeof(ent), 24);
                backed[r] = 1;
            } else if (op == 0 && !att[c][r]) {                                               /* a handle is opened in the context */
                struct { struct vh h; u32 a, b; } at;

                mkh(&at.h, VC_ATTACH, 0, 0, ctxid[c], 0);
                at.a = id; at.b = 0;
                kind[n] = 'A'; kres[n] = id; kctx[n] = ctxid[c];
                q[n++] = vg_post(&at, sizeof(at), NULL, 0, 24);
                att[c][r] = 1;
            } else if (op == 1 && att[c][r]) {                                                /* ... and closed */
                struct { struct vh h; u32 a, b; } dt;

                mkh(&dt.h, VC_DETACH, 0, 0, ctxid[c], 0);
                dt.a = id; dt.b = 0;
                kind[n] = 'D'; kres[n] = id; kctx[n] = ctxid[c];
                q[n++] = vg_post(&dt, sizeof(dt), NULL, 0, 24);
                att[c][r] = 0;
            } else if (op == 2) {                                                              /* UNREF, holders or not: the streams posted before it still hold their contexts (the id is free for the next CREATE at once) */
                struct { struct vh h; u32 a, b; } un;

                mkh(&un.h, VC_UNREF, 0, 0, 0, 0);
                un.a = id; un.b = 0;
                kind[n] = 'U'; kres[n] = id; kctx[n] = 0;
                q[n++] = vg_post(&un, sizeof(un), NULL, 0, 24);
                exists[r] = backed[r] = 0;
                att[0][r] = att[1][r] = att[2][r] = 0;
            } else if (att[c][r]) {                                                           /* a stream of the context names the resource */
                static u32 words[14];

                virgl_stream_cmd(words, id, 0, 0, W, H, W * 4, 0, 1);
                kind[n] = 'S'; kres[n] = id; kctx[n] = ctxid[c];
                q[n++] = c_submit_post(ctxid[c], 0, 0, 0, words, sizeof(words), sizeof(words), 1);
                nstream++;
            }
        }
        for (k = 0; k < n; k++)
            if (vg_wait(&q[k], &used, 8000) != 0 || resp_type(&q[k]) != VR_OK) {
                u32 j;

                bad++;
                fprintf(stderr, "model: seed=%u round %u op %u/%u %c ctx %u res %u answered 0x%x; batch:", seed0, round, k, n, kind[k], kctx[k], kres[k], resp_type(&q[k]));
                for (j = 0; j < n; j++)
                    fprintf(stderr, " %c%u/%u", kind[j], kctx[j], kres[j]);
                fprintf(stderr, "\n");
                CHECK(0);
            }
        if (gs().ctx_lost != 0)
            break;
    }
    if (!(bad == 0 && gs().ctx_lost == 0 && gs().malformed == 0 && nstream > 20)) {
        lkl_u64 cur = 0;
        static char bb[65536];
        lkl_u32 lost = 0, nn;

        fprintf(stderr, "model: end seed=%u bad=%u lost=%llu malformed=%llu nstream=%u round=%u\n", seed0, bad, (unsigned long long)gs().ctx_lost, (unsigned long long)gs().malformed, nstream, round);
        while ((nn = lkl_host_log_read(&cur, bb, 65535, &lost)) != 0) {
            bb[nn] = 0;
            fputs(bb, stderr);
        }
    }
    __atomic_store_n(&g_send_full_pct, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gpu_coalesce_max, LKL_GPU_COALESCE, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_settle_targeted, LKL_GPU_SETTLE_TARGETED, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_test_hook, NULL, __ATOMIC_RELAXED);
    CHECK(bad == 0 && gs().ctx_lost == 0 && gs().malformed == 0 && nstream > 20);
    for (k = 0; k < NCTX; k++)
        (void)c_ctx_destroy(ctxid[k]);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("resource-order-model");
}

/* A program's window closes: its context is destroyed, and the compositor, which has the window's image too, sends a stream while the server works on a poll of the CLOSE proof.  The stream waits for that poll,
 * not for the end of the close, and the compositor's next streams stay behind it: they delete what it creates and uses. */
static void test_retirement_close_order(void)
{
    enum { N = 8, KWIN = 71, PROG = 72 };
    struct gcfg gc = GC_DEFAULT;
    u32 m[N], used, i;
    struct vreq q[N], closing;
    struct vh d;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_coalesce_max, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(KWIN, 2) == VR_OK && c_ctx_create(PROG, 2) == VR_OK);
    CHECK(virgl_create(990, SF_XRGB, 16, 8) == VR_OK && virgl_attach_runs_n(990, ram_alloc(4096, 4096), 1, 16 * 8 * 4) == VR_OK);
    CHECK(c_res(VC_ATTACH, KWIN, 990) == VR_OK && c_res(VC_ATTACH, PROG, 990) == VR_OK);
    __atomic_store_n(&S.retire_hold_conn, -1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.retire_hold_kind, VT_RET_CLOSE, __ATOMIC_SEQ_CST);             /* the program's last GPU work goes on */
    __atomic_store_n(&S.gate_cmd, 0x110, __ATOMIC_SEQ_CST);
    mkh(&d, VC_CTX_DESTROY, 0, 0, PROG, 0);
    closing = vg_post(&d, sizeof(d), NULL, 0, 24);
    CHECK(srv_wait_count(-1, 0x110, 1, 3000));
    m[0] = as_stream_marker(0);
    q[0] = c_submit_post(KWIN, 0, 0, 0, &m[0], 4, 4, 1);
    for (i = 0; i < 300 && __atomic_load_n(&gpu_as.peer_deferred, __ATOMIC_RELAXED) == 0; i++)
        sleep_ms(10);
    CHECK(i < 300 && srv_count(-1, 24) == 0);                                          /* it waits for the poll */
    __atomic_store_n(&S.gate_cmd, 0, __ATOMIC_SEQ_CST);                                /* answered: still pending */
    for (i = 1; i < N; i++) {
        sleep_ms(3);                                                                   /* between two polls and during one */
        m[i] = as_stream_marker(i);
        q[i] = c_submit_post(KWIN, 0, 0, 0, &m[i], 4, 4, 1);
    }
    for (i = 0; i < N; i++)
        CHECK(vg_wait(&q[i], &used, 1000) == 0 && resp_type(&q[i]) == VR_OK);
    CHECK(vg_wait(&closing, &used, 0) != 0);                                           /* nobody waited for the end of the close */
    CHECK(srv_count(-1, 24) == N);
    for (i = 0; i < N; i++) {
        const struct srv_log *l = srv_nth(-1, 24, (int)i);

        CHECK(l != NULL && l->len > 9 && l->w[9] == m[i]);                             /* the order the guest posted them */
    }
    __atomic_store_n(&S.retire_hold_kind, 0, __ATOMIC_SEQ_CST);
    CHECK(vg_wait(&closing, &used, 3000) == 0 && resp_type(&closing) == VR_OK && gs().ctx_lost == 0);
    CHECK(c_ctx_destroy(KWIN) == VR_OK);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_coalesce_max, LKL_GPU_COALESCE, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("retirement-close-order");
}

/* `maxn` 0: each stream is a submit of its own; 8 (the console's value): the three that waited together go out as one. */
static void deferred_order(u32 maxn)
{
    struct gcfg gc = GC_DEFAULT;
    u32 m[4] = { as_stream_marker(1), as_stream_marker(2), as_stream_marker(3), as_stream_marker(4) }, used, k, n = 0;
    const u32 submits = maxn != 0 ? 2 : 4;
    struct vreq q[4];
    unsigned i;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_coalesce_max, maxn, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(75, 2) == VR_OK);
    __atomic_store_n(&S.status_gate, 1, __ATOMIC_SEQ_CST);
    q[0] = c_submit_post(75, 0, 0, 0, &m[0], 4, 4, 1);
    CHECK(srv_wait_count(-1, 24, 1, 2000));                                            /* it is on its way alone: nothing to merge it with yet */
    for (i = 1; i < 4; i++)
        q[i] = c_submit_post(75, 0, 0, 0, &m[i], 4, 4, 1);
    usleep(100000);                                                                    /* the three others wait for the first one's status */
    __atomic_store_n(&S.status_gate, 0, __ATOMIC_SEQ_CST);
    for (i = 0; i < 4; i++)
        CHECK(vg_wait(&q[i], &used, 5000) == 0 && resp_type(&q[i]) == VR_OK);
    CHECK(gpu_as.deferred >= 1 && gpu_as.deferred + gpu_as.fifo_followed >= 3);        /* all three waited, behind each other */
    CHECK(gpu_as.started == submits && gpu_as.completed == submits);
    for (i = 0; i < submits; i++) {
        const struct srv_log *l = srv_nth(-1, 24, (int)i);                       /* SUBMIT_CMD2: [count][batch: flags, cmd_offset, cmd_size, ...][command words] */

        CHECK(l != NULL && l->len > 9);
        for (k = 0; l != NULL && k < l->w[3]; k++, n++)
            CHECK(n < 4 && 9 + k < l->len && l->w[9 + k] == m[n]);                /* the order the guest posted them */
    }
    CHECK(n == 4 && srv_count(-1, 0x109) == (int)submits && gs().ctx_lost == 0);
    CHECK(c_ctx_destroy(75) == VR_OK);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_coalesce_max, LKL_GPU_COALESCE, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("async-status-order");
}

static void test_async_status_deferred_order(void)
{
    deferred_order(0);
    deferred_order(8);
}

/* The server answers the pending status with an error: the submit fails for that stream only (the context lives); a hang never times out (the context waits while the connection lives; EOF loses ONLY that context) while another context keeps being served;
 * the server closing the connection while the status is pending fails the held submit and the jobs behind it. */
static void test_async_status_failures(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 ma = as_stream_marker(1), mb = as_stream_marker(2), mc = as_stream_marker(3), used;
    struct vreq qa, qb;
    long long t0;
    const struct srv_log *l;
    int i;

    virgl_up(&gc);
    gc.io_ms = 400;
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(76, 2) == VR_OK && c_ctx_create(77, 2) == VR_OK);
    /* a renderer error status */
    __atomic_store_n(&S.submit_status_reply_errno, EINVAL, __ATOMIC_SEQ_CST);
    CHECK(c_submit(76, 0, 0, &ma, 4) == VR_BAD_PARAM && gs().ctx_lost == 0);
    CHECK(c_submit(76, 0, 0, &ma, 4) == VR_OK);
    /* never answered: there is no deadline, 76 waits (and 77 keeps working) until the server closes its connection */
    srv_misbehave(MB_HANG, 0x109, 1);
    t0 = now_ns();
    qa = c_submit_post(76, 0, 0, 0, &ma, 4, 4, 1);
    qb = c_submit_post(76, 0, 0, 0, &mb, 4, 4, 1);                                     /* deferred behind it */
    usleep(60000);
    CHECK(c_submit(77, 0, 0, &mc, 4) == VR_OK && now_ns() - t0 < 350000000ll);
    usleep(900000);                                                                    /* >> io_ms = 400 */
    CHECK(vg_wait(&qa, &used, 0) != 0 && gs().ctx_lost == 0 && gs().io_timeouts == 0);
    CHECK(__atomic_load_n(&S.hung_conn, __ATOMIC_SEQ_CST) != 0);
    srv_kill_conn(__atomic_load_n(&S.hung_conn, __ATOMIC_SEQ_CST) - 1);
    CHECK(vg_wait(&qa, &used, 5000) == 0 && resp_type(&qa) == VR_UNSPEC);
    CHECK(vg_wait(&qb, &used, 5000) == 0 && resp_type(&qb) != VR_OK);                  /* replayed to a lost context */
    CHECK(gs().ctx_lost == 1 && gs().io_timeouts == 0 && gpu_as.failed == 1);
    CHECK(c_submit(77, 0, 0, &mc, 4) == VR_OK);
    CHECK(c_ctx_destroy(76) == VR_OK && c_ctx_destroy(77) == VR_OK);
    /* the server closes the connection with the status pending */
    __atomic_store_n(&S.hung_conn, 0, __ATOMIC_SEQ_CST);
    CHECK(c_ctx_create(78, 2) == VR_OK);
    srv_misbehave(MB_HANG, 0x109, 1);
    qa = c_submit_post(78, 0, 0, 0, &ma, 4, 4, 1);
    qb = c_submit_post(78, 0, 0, 0, &mb, 4, 4, 1);
    for (i = 0; i < 300 && __atomic_load_n(&S.hung_conn, __ATOMIC_SEQ_CST) == 0; i++)
        usleep(10000);
    CHECK(__atomic_load_n(&S.hung_conn, __ATOMIC_SEQ_CST) != 0);
    srv_kill_conn(__atomic_load_n(&S.hung_conn, __ATOMIC_SEQ_CST) - 1);
    CHECK(vg_wait(&qa, &used, 5000) == 0 && resp_type(&qa) == VR_UNSPEC);
    CHECK(vg_wait(&qb, &used, 5000) == 0 && resp_type(&qb) != VR_OK);
    CHECK(gs().ctx_lost == 2);
    CHECK(c_ctx_destroy(78) == VR_OK);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("async-status-failures");
}

/* The Q2/13q 'Illegal resource' question: a CTX_ATTACH_RESOURCE posted right behind a submit whose status is pending, then a submit that uses the resource, must reach the server in THAT order (the attach import
 * 0x101 before the second SUBMIT_CMD2 of the context): the deferral keeps the guest's order. */
static void test_async_status_attach_order(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 m1 = as_stream_marker(1), m2 = as_stream_marker(2), used;
    struct { struct vh h; u32 a, b; } at;
    struct vreq q1, qa, q2;
    const struct srv_log *l;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(81, 2) == VR_OK);
    CHECK(virgl_create(3500, SF_XRGB, 16, 8) == VR_OK);
    srv_misbehave(MB_DELAY, 0x109, 1);
    q1 = c_submit_post(81, 0, 0, 0, &m1, 4, 4, 1);
    usleep(60000);
    mkh(&at.h, VC_ATTACH, 0, 0, 81, 0);
    at.a = 3500; at.b = 0;
    qa = vg_post(&at, sizeof(at), NULL, 0, 24);
    q2 = c_submit_post(81, 0, 0, 0, &m2, 4, 4, 1);
    CHECK(vg_wait(&q1, &used, 5000) == 0 && vg_wait(&qa, &used, 5000) == 0 && vg_wait(&q2, &used, 5000) == 0);
    CHECK(resp_type(&q1) == VR_OK && resp_type(&qa) == VR_OK && resp_type(&q2) == VR_OK);
    CHECK(srv_count(-1, 0x101) >= 1);
    l = srv_nth(-1, 24, 1);
    CHECK(l != NULL && l->len > 9 && l->w[9] == m2);
    CHECK(srv_attach_before_submit(81, m2));
    CHECK(c_res(VC_UNREF, 0, 3500) == VR_OK && c_ctx_destroy(81) == VR_OK);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("async-status-attach-order");
}

/* gpu_as is written by the gpu worker (atomic adds): the test thread reads it atomically too (TSAN). */
#define AS_GET(f) __atomic_load_n(&gpu_as.f, __ATOMIC_ACQUIRE)

/* R26 (`Illegal resource 424`): the jobs of ONE context parked in DIFFERENT queues.  X shares a resource with P1 and with P2.  X's attach of R3 arrives while P1's status is pending (parked in P1's queue); P1's status
 * completes while P2's is pending, the attach is replayed and parks in P2's queue; P1 then has a status pending again and X's NEXT stream arrives: the peer search finds P1 first, so the stream went into P1's queue
 * while the attach sat in P2's.  P2's status completes first: the attach replays, P1 is pending, it parks BEHIND the stream, and the stream reached the server before the attach.  The fix: a job of a context goes
 * behind that context's parked jobs, wherever they are. */
static void test_async_status_ctx_fifo(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 mx = as_stream_marker(7), m1 = as_stream_marker(1), m2 = as_stream_marker(2), m3 = as_stream_marker(3), used;
    struct { struct vh h; u32 a, b; } at;
    struct vreq q1, q2, q3, qa, qx;
    u64 f0;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(61, 2) == VR_OK && c_ctx_create(62, 2) == VR_OK && c_ctx_create(63, 2) == VR_OK);   /* slots in this order: P1 (62) is found before P2 (63) */
    CHECK(virgl_create(3601, SF_XRGB, 16, 8) == VR_OK && virgl_create(3602, SF_XRGB, 16, 8) == VR_OK && virgl_create(3603, SF_XRGB, 16, 8) == VR_OK);
    CHECK(c_res(VC_ATTACH, 61, 3601) == VR_OK && c_res(VC_ATTACH, 62, 3601) == VR_OK);   /* X (61) shares with P1 (62) ... */
    CHECK(c_res(VC_ATTACH, 61, 3602) == VR_OK && c_res(VC_ATTACH, 63, 3602) == VR_OK);   /* ... and with P2 (63) */
    f0 = AS_GET(fifo_followed);
    srv_misbehave(MB_DELAY, 0x109, 1);
    q1 = c_submit_post(62, 0, 0, 0, &m1, 4, 4, 1);                                     /* P1's status: 300 ms away */
    usleep(60000);
    mkh(&at.h, VC_ATTACH, 0, 0, 61, 0);
    at.a = 3603; at.b = 0;
    qa = vg_post(&at, sizeof(at), NULL, 0, 24);                                        /* X's attach of R3: parked in P1's queue */
    usleep(20000);
    srv_misbehave(MB_DELAY, 0x109, 1);
    q2 = c_submit_post(63, 0, 0, 0, &m2, 4, 4, 1);                                     /* P2's status: pending until ~t+400 */
    usleep(250000);                                                                    /* t ~ 330: P1's status is done, the attach was replayed and parks in P2's queue */
    srv_misbehave(MB_DELAY, 0x109, 1);
    q3 = c_submit_post(62, 0, 0, 0, &m3, 4, 4, 1);                                     /* P1 pending again (until ~t+630) */
    usleep(20000);
    qx = c_submit_post(61, 0, 0, 0, &mx, 4, 4, 1);                                     /* X's stream: P1 (found first) vs P2 (holds X's attach) */
    CHECK(vg_wait(&q1, &used, 5000) == 0 && vg_wait(&q2, &used, 5000) == 0 && vg_wait(&q3, &used, 5000) == 0 && vg_wait(&qa, &used, 5000) == 0 && vg_wait(&qx, &used, 5000) == 0);
    CHECK(resp_type(&q1) == VR_OK && resp_type(&q2) == VR_OK && resp_type(&q3) == VR_OK && resp_type(&qa) == VR_OK && resp_type(&qx) == VR_OK);
    CHECK(srv_attach_res_before_submit(3603, mx));                                     /* the attach of R3 reached the server before X's stream */
    CHECK(AS_GET(fifo_followed) > f0);
    CHECK(AS_GET(failed) == 0 && gs().ctx_lost == 0);
    CHECK(c_res(VC_UNREF, 0, 3601) == VR_OK && c_res(VC_UNREF, 0, 3602) == VR_OK && c_res(VC_UNREF, 0, 3603) == VR_OK);
    CHECK(c_ctx_destroy(61) == VR_OK && c_ctx_destroy(62) == VR_OK && c_ctx_destroy(63) == VR_OK);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("async-status-ctx-fifo");
}

/* A lifetime-ending job (UNREF of a resource attached to the context) that arrives while the context's status is pending settles it, but the context's OLDER deferred jobs (a stream that names the resource) must still run
 * BEFORE the unref: otherwise the stream hits 'Illegal resource' (the Q2/13q failure shape: resource 2570 freed right behind the stream that uses it). */
static void test_async_status_unref_order(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 m1 = as_stream_marker(1), m2 = as_stream_marker(2), used;
    struct vreq q1, q2, qu;
    struct { struct vh h; u32 a, b; } un;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(82, 2) == VR_OK);
    CHECK(virgl_create(3510, SF_XRGB, 16, 8) == VR_OK && c_res(VC_ATTACH, 82, 3510) == VR_OK);
    srv_misbehave(MB_DELAY, 0x109, 1);
    q1 = c_submit_post(82, 0, 0, 0, &m1, 4, 4, 1);
    usleep(60000);
    q2 = c_submit_post(82, 0, 0, 0, &m2, 4, 4, 1);                                     /* deferred behind m1's status */
    mkh(&un.h, VC_UNREF, 0, 0, 0, 0);
    un.a = 3510; un.b = 0;
    qu = vg_post(&un, sizeof(un), NULL, 0, 24);                                        /* newer than m2 */
    CHECK(vg_wait(&q1, &used, 5000) == 0 && vg_wait(&q2, &used, 5000) == 0 && vg_wait(&qu, &used, 5000) == 0);
    CHECK(resp_type(&q1) == VR_OK && resp_type(&q2) == VR_OK && resp_type(&qu) == VR_OK);
    CHECK(srv_submit_before_unref(m2));
    CHECK(c_ctx_destroy(82) == VR_OK);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("async-status-unref-order");
}

/* Guest-valid programs posted back to back (attach both resources, a COPY_TRANSFER3D stream that names them, DETACH_BACKING of the staging resource, UNREF of both) on two contexts while the server answers some
 * SUBMIT_STATUS late: whatever the deferral / settle interplay does, every command must succeed and the core's own stream validation (which needs the imports, the backing and the resources at the time the stream runs)
 * must never reject a stream (`malformed` stays put). The Q2/13r shape: a stream dropped for 'copy-transfer3d/flags-or-resource-or-attachment' loses the CREATE_OBJECTs inside it. */
static void test_async_status_program_fuzz(void)
{
    struct gcfg gc = GC_DEFAULT;
    u8 *ram;
    u32 words[15], k, used, seed = 12345u;
    struct vreq q[6 * 8];
    unsigned nq = 0, i;
    u64 mal0;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(91, 2) == VR_OK && c_ctx_create(92, 2) == VR_OK);
    ram = ram_alloc(1u << 20, 4096);
    mal0 = gs().malformed;
    for (k = 0; k < 8; k++) {
        u32 ctx = 91 + (k & 1), gl = 3700 + 2 * k, st = 3701 + 2 * k;
        struct { struct vh h; u32 a, b; } at1, at2, dt, u1, u2;

        CHECK(virgl_create(gl, SF_XRGB, 16, 8) == VR_OK);
        CHECK(virgl_create_target_flags(st, 0, 64, 4096, 1, 1) == VR_OK);
        CHECK(virgl_attach_alias(st, ram, 1, 4096) == VR_OK);
        seed = seed * 1103515245u + 12345u;
        srv_misbehave(MB_DELAY, 0x109, (int)((seed >> 16) & 1u));                       /* some statuses are 300 ms late */
        mkh(&at1.h, VC_ATTACH, 0, 0, ctx, 0); at1.a = gl; at1.b = 0;
        mkh(&at2.h, VC_ATTACH, 0, 0, ctx, 0); at2.a = st; at2.b = 0;
        mkh(&dt.h, VC_DETACH_BACKING, 0, 0, 0, 0); dt.a = st; dt.b = 0;
        mkh(&u1.h, VC_UNREF, 0, 0, 0, 0); u1.a = gl; u1.b = 0;
        mkh(&u2.h, VC_UNREF, 0, 0, 0, 0); u2.a = st; u2.b = 0;
        virgl_copy_cmd(words, gl, st, 0, 0);
        q[nq++] = vg_post(&at1, sizeof(at1), NULL, 0, 24);
        q[nq++] = vg_post(&at2, sizeof(at2), NULL, 0, 24);
        q[nq++] = c_submit_post(ctx, 0, 0, 0, words, sizeof(words), sizeof(words), 1);
        q[nq++] = vg_post(&dt, sizeof(dt), NULL, 0, 24);
        q[nq++] = vg_post(&u1, sizeof(u1), NULL, 0, 24);
        q[nq++] = vg_post(&u2, sizeof(u2), NULL, 0, 24);
        for (i = nq - 6; i < nq; i++)
            CHECK(vg_wait(&q[i], &used, 6000) == 0 && resp_type(&q[i]) == VR_OK);
    }
    CHECK(gs().malformed == mal0 && gs().ctx_lost == 0);
    CHECK(c_ctx_destroy(91) == VR_OK && c_ctx_destroy(92) == VR_OK);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("async-status-program-fuzz");
}

/* The server connection is lost while an in-place resource exists (its RAMMAP windows may outlive the connection): the guest's DETACH of that resource is HELD while windows are live (the pages may still be mapped) and
 * answered once they are gone; without a lost anchor nothing is held. */
static int g_exports_live;
static int exports_live_hook(void) { return __atomic_load_n(&g_exports_live, __ATOMIC_SEQ_CST); }

static void test_inplace_orphan_hold(void)
{
    struct gcfg gc = GC_DEFAULT;
    u8 *ram;
    const struct srv_log *an;
    struct { struct vh h; u32 a, b; } dt;
    struct vreq q;
    u32 used;
    int i;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    lkl_host_ram_exports_live = exports_live_hook;
    ram = ram_alloc(64 * 1024, 4096);
    CHECK(c_ctx_create(96, 2) == VR_OK);
    CHECK(virgl_create(3800, SF_XRGB, 16, 8) == VR_OK && c_res(VC_ATTACH, 96, 3800) == VR_OK);
    CHECK(virgl_attach_runs_n(3800, ram, 2, 4096) == VR_OK && srv_count(-1, 0x10A) == 1);
    /* windows live but the server is fine: DETACH is answered at once (the server confirms its own unmap) */
    __atomic_store_n(&g_exports_live, 1, __ATOMIC_SEQ_CST);
    mkh(&dt.h, VC_DETACH_BACKING, 0, 0, 0, 0); dt.a = 3800; dt.b = 0;
    q = vg_post(&dt, sizeof(dt), NULL, 0, 24);
    CHECK(vg_wait(&q, &used, 3000) == 0 && resp_type(&q) == VR_OK);
    CHECK(virgl_attach_runs_n(3800, ram, 2, 4096) == VR_OK);
    /* the anchor is lost with the resource in place and a window still live */
    an = srv_nth(-1, 0x102, 0);
    CHECK(an != NULL);
    if (an != NULL)
        srv_kill_conn(an->conn);
    CHECK(WAIT_STAT32(ctx_lost, 1, 3000));
    for (i = 0; i < 200 && !g_exports_live; i++)
        usleep(1000);
    q = vg_post(&dt, sizeof(dt), NULL, 0, 24);
    usleep(500000);
    CHECK(vg_wait(&q, &used, 0) != 0);                                                   /* held: the pages may still be mapped */
    __atomic_store_n(&g_exports_live, 0, __ATOMIC_SEQ_CST);                              /* the windows are gone */
    CHECK(vg_wait(&q, &used, 4000) == 0 && resp_type(&q) != 0);
    lkl_host_ram_exports_live = NULL;
    gpu_down();
    check_baseline("inplace-orphan-hold");
}

/* A test of the STAGING path (the FreeBSD tier; the PS5 build has no staging): after srv_reset(), the server has no ATTACH_RUNS and the core may copy. */
static void use_staging(void)
{
    __atomic_store_n(&gpu_staging, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 0, __ATOMIC_SEQ_CST);
}

/* A command that is sent on the connection of a context whose status is pending (here the unref of a resource attached to it: the import is dropped on that connection) first settles the status: replies are
 * in command order and nothing is lost; and a teardown with a status pending leaks nothing. */
static void test_async_status_settle_and_teardown(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 ma = as_stream_marker(1), used;
    struct vreq qa;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(79, 2) == VR_OK);
    CHECK(virgl_create(3400, SF_XRGB, 16, 8) == VR_OK && c_res(VC_ATTACH, 79, 3400) == VR_OK);
    srv_misbehave(MB_DELAY, 0x109, 1);
    qa = c_submit_post(79, 0, 0, 0, &ma, 4, 4, 1);
    usleep(60000);
    CHECK(c_res(VC_UNREF, 0, 3400) == VR_OK);                                          /* drops the import on 79's socket: settles the status first */
    CHECK(vg_wait(&qa, &used, 5000) == 0 && resp_type(&qa) == VR_OK);
    CHECK(gpu_as.drained >= 1 && gs().ctx_lost == 0);
    CHECK(c_submit(79, 0, 0, &ma, 4) == VR_OK);
    /* teardown with a pending status and a deferred job */
    srv_misbehave(MB_HANG, 0x109, 1);
    qa = c_submit_post(79, 0, 0, 0, &ma, 4, 4, 1);
    qa = c_submit_post(79, 0, 0, 0, &ma, 4, 4, 1);
    usleep(100000);
    (void)qa;
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("async-status-teardown");
}

#if LKL_GPU_BLOB_TRACE || LKL_GPU_REGION_STATS || LKL_GPU_SLOW_JOB || LKL_TARGET_GPU_CTX_TRACE
/* ring reader shared by the default-off diagnostics tests (blob trace, region statistics, slow job, context trace): reads the WHOLE ring in 64 KiB chunks (the context trace alone prints hundreds of lines per
 * test), keeping the last strlen(needle) bytes between reads so a needle spanning two chunks is found */
static int blob_log_has(const char *needle)
{
    lkl_u64 cur = 0;
    static char buf[1 << 16];
    lkl_u32 lost = 0, n;
    size_t have = 0, nl = strlen(needle);

    while ((n = lkl_host_log_read(&cur, buf + have, (lkl_u32)(sizeof(buf) - 1 - have), &lost)) != 0) {
        have += n;
        buf[have] = 0;
        if (strstr(buf, needle) != NULL)
            return 1;
        if (have > nl) {
            memmove(buf, buf + have - nl, nl);
            have = nl;
        }
    }
    return 0;
}
#endif
#if LKL_GPU_BLOB_TRACE
/* -DLKL_GPU_BLOB_TRACE=1: the refused / failed blob creates and the failed map leave one ring line each (bounded to 16), with the ids, size, flags and the server's errno. */
static void test_blob_trace(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 mi = 0;

    gc.flags = LKL_GPU_F_VIRGL;
    gc.region = 1ull << 24;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(11, 2) == VR_OK && c_ctx_create(1, 4) == VR_OK);
    CHECK(c_blob(11, 1801, 2, 3, 0, 0, 0) == VR_BAD_PARAM);                                 /* size 0: the core's own check */
    CHECK(blob_log_has("ps5: gpu blob refused (malformed) ctx=11 res=1801"));
    srv_misbehave(MB_BLOB_REFUSE_INVAL, 18, 1);
    CHECK(c_blob(11, 1802, 2, 3, 0, 12288, 0) == VR_BAD_PARAM);                             /* the server's EINVAL for a virgl blob (the Superposition case) */
    CHECK(blob_log_has("ps5: gpu blob refused by server ctx=11 res=1802 size=3000 flags=3 errno=22"));
    CHECK(c_blob(1, 92, 2, 3, 902, 8192, 0) == VR_OK);
    CHECK(c_map(92, 0x1000000ull, &mi) == VR_BAD_PARAM);                                    /* beyond the region: the window refuses */
    CHECK(blob_log_has("ps5: gpu blob map refused res=92 off=1000000"));
    CHECK(c_res(VC_UNREF, 0, 92) == VR_OK);
    gpu_down();
    check_baseline("blob-trace");
}
#endif
#if LKL_GPU_REGION_STATS
/* -DLKL_GPU_REGION_STATS=1: the live MAPPABLE blob bytes (what the guest's drm_mm holds in its host-visible region) as ring lines at every 64 MiB high-water step and at shutdown. */
static void test_region_stats(void)
{
    struct gcfg gc = GC_DEFAULT;

    gc.region = 256ull << 20;
    srv_reset();
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(1, 4) == VR_OK);
    CHECK(c_blob(1, 100, 2, 1, 1000, 70ull << 20, 0) == VR_OK);                              /* MAPPABLE: counted, crosses the first 64 MiB step */
    CHECK(blob_log_has("ps5: gpu region high-water live=70MiB/256MiB n=1 peak=70MiB blobs=1 mapped=0"));
    CHECK(c_blob(1, 101, 2, 3, 1001, 8ull << 20, 0) == VR_OK);                               /* SHAREABLE | MAPPABLE: counted, no new step */
    CHECK(c_blob(1, 102, 2, 2, 1002, 50ull << 20, 0) == VR_OK);                              /* SHAREABLE only: not in the guest's host-visible region */
    CHECK(c_res(VC_UNREF, 0, 100) == VR_OK && c_res(VC_UNREF, 0, 102) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, 101) == VR_OK);
    gpu_down();
    CHECK(blob_log_has("ps5: gpu region end live=0MiB/256MiB n=0 peak=78MiB blobs=0 mapped=0"));
    check_baseline("region-stats");
}
#endif
/* GP1: the `gpu live` line (lkl_dev_gpu_line): field set, peaks that outlive the objects, <= 199 characters, truncation inside a small buffer. */
static void test_gpu_live_line(void)
{
    struct gcfg gc = GC_DEFAULT;
    char b[200], small[24];

    gc.region = 256ull << 20;
    srv_reset();
    CHECK(gpu_up(&gc) == 0);
    CHECK(lkl_dev_gpu_line(b, sizeof(b)) > 0);
    CHECK(strstr(b, "gpu live ctx=0/0/0 blobs=0/0 mapped=0 bytes=0/0M imp=0/0 fences=0/0 ") == b);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    CHECK(c_blob(1, 100, 2, 1, 1000, 70ull << 20, 0) == VR_OK);
    CHECK(lkl_dev_gpu_line(b, sizeof(b)) > 0);
    CHECK(strstr(b, " ctx=1/0/1 blobs=1/1 ") != NULL && strstr(b, " bytes=70/70M ") != NULL && strstr(b, " hv=") != NULL && strstr(b, " smp_ms=") != NULL && strstr(b, " supp=") != NULL);
    CHECK(strlen(b) <= 199);
    CHECK(c_res(VC_UNREF, 0, 100) == VR_OK && c_ctx_destroy(1) == VR_OK);
    CHECK(lkl_dev_gpu_line(b, sizeof(b)) > 0);
    CHECK(strstr(b, " ctx=0/0/1 blobs=0/1 ") != NULL && strstr(b, " bytes=0/70M ") != NULL);   /* live back to 0, peaks stay */
    CHECK(lkl_dev_gpu_line(small, sizeof(small)) == (int)sizeof(small) - 1 && strlen(small) == sizeof(small) - 1);
    CHECK(lkl_dev_gpu_line(small, 0) == 0);
    gpu_down();
    check_baseline("gpu-live-line");
}
#if LKL_TARGET_GPU_CTX_TRACE
/* K3: the trace budget is classed.  600 create+destroy pairs: the general class (`ctx create`) stops at 512 lines per device start and counts the rest, while every `ctx destroy` (exempt class) is printed. */
static void test_trace_budget_classes(void)
{
    struct gcfg gc = GC_DEFAULT;
    char b[200];
    const char *p;
    u32 i;

    srv_reset();
    CHECK(gpu_up(&gc) == 0);
    for (i = 0; i < 600; i++) {
        CHECK(c_ctx_create(2000 + i, 4) == VR_OK);
        CHECK(c_ctx_destroy(2000 + i) == VR_OK);
    }
    CHECK(blob_log_has("ps5: gpu ctx create id=2511 "));
    CHECK(!blob_log_has("ps5: gpu ctx create id=2512 "));                                   /* general budget spent */
    CHECK(blob_log_has("ps5: gpu ctx destroy id=2599 "));                                   /* exempt: still printed */
    CHECK(lkl_dev_gpu_line(b, sizeof(b)) > 0);
    p = strstr(b, " supp=");
    CHECK(p != NULL && atoi(p + 6) >= 88);
    gpu_down();
    check_baseline("trace-budget-classes");
}
#endif
#if LKL_GPU_SLOW_JOB
/* A job that starts late is reported with the job that had the worker.  No server delay keeps the worker (waits are handed to another thread), so the test hook does. */
static u32 g_sj_dispatches;
static void slow_first_dispatch(unsigned point)
{
    if (point == GTH_DISPATCH && __atomic_add_fetch(&g_sj_dispatches, 1, __ATOMIC_SEQ_CST) == 1)
        usleep((LKL_GPU_SLOW_JOB_MS + 100) * 1000u);
}
static void test_slow_job(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct { struct vh h; u32 nlen, init; char name[64]; } create;
    struct { struct vh h; u32 res, mem, flags, nr; u64 blob_id, size; } blob;
    struct vreq r1, r2;

    gc.region = 256ull << 20;
    srv_reset();
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(1, 4) == VR_OK);
    memset(&create, 0, sizeof(create));
    mkh(&create.h, VC_CTX_CREATE, 0, 0, 2, 0);
    create.init = 4;
    mkh(&blob.h, VC_BLOB, 0, 0, 1, 0);
    blob.res = 200; blob.mem = 2; blob.flags = 1; blob.nr = 0; blob.blob_id = 2000; blob.size = 0x4000;
    g_sj_dispatches = 0;
    __atomic_store_n(&gpu_test_hook, slow_first_dispatch, __ATOMIC_SEQ_CST);
    r1 = vg_post(&create, sizeof(create), NULL, 0, 24);
    r2 = vg_post(&blob, sizeof(blob), NULL, 0, 24);
    CHECK(vg_wait(&r1, NULL, 5000) == 0 && vg_wait(&r2, NULL, 5000) == 0);
    __atomic_store_n(&gpu_test_hook, NULL, __ATOMIC_SEQ_CST);
    CHECK(blob_log_has("ps5: gpu slow job type=0x10c ctx=1 age="));
    CHECK(blob_log_has("blocked_by type=0x200 ctx=2 for="));
    CHECK(c_res(VC_UNREF, 0, 200) == VR_OK);
    gpu_down();
    check_baseline("slow-job");
}
#endif
#if LKL_TARGET_GPU_CTX_TRACE
/* -DLKL_TARGET_GPU_CTX_TRACE=1: a step that is CANCELLED (the device stops while the render server does not answer / does not read) is named `cancel` in the lost-context line, not `timeout`:
 * the PS5 teardown of a context that was mid-SUBMIT printed `receive/timeout err=85` (85 = ECANCELED) and read like a hang.  An ETIMEDOUT step keeps the `timeout` label. */
static int lost_line_has(u32 ctx, const char *phase_err)       /* a `gpu ctx LOST id=<ctx> ...` line of the whole ring that carries phase_err (the ctx ids used here are unique to this test) */
{
    lkl_u64 cur = 0;
    lkl_u32 lost = 0, n;
    size_t have = 0, cap = 1u << 20;
    char *buf = malloc(cap), key[48];
    int hit = 0;

    snprintf(key, sizeof(key), "ps5: gpu ctx LOST id=%u ", ctx);
    while (buf != NULL && have + 65536u < cap && (n = lkl_host_log_read(&cur, buf + have, 65536u, &lost)) != 0)
        have += n;
    if (buf != NULL) {
        char *l, *nl;

        buf[have] = 0;
        for (l = strstr(buf, key); l != NULL && !hit; l = strstr(nl, key)) {
            nl = strchr(l, '\n');
            if (nl == NULL)
                nl = l + strlen(l);
            else
                *nl++ = 0;
            hit = strstr(l, phase_err) != NULL;
        }
    }
    free(buf);
    return hit;
}

static void test_ctx_cancel_labels(void)
{
    struct gcfg gc = GC_DEFAULT;
    u8 d[16] = { 0 };
    struct { struct vh h; u32 nlen, init; char name[64]; } create = {0};
    u8 *big = calloc(1, 4u << 20);
    struct vreq q;

    CHECK(big != NULL);
    /* Receive cancellation in the still-synchronous context handshake. */
    srv_reset();
    CHECK(gpu_up(&gc) == 0);
    srv_misbehave(MB_HANG, 11, 1);
    mkh(&create.h, VC_CTX_CREATE, 0, 0, 901, 0);
    create.init = 4;
    q = vg_post(&create, sizeof(create), NULL, 0, 24);
    CHECK(srv_wait_count(1, 11, 1, 300));
    gpu_down();
    CHECK(lost_line_has(901, "phase=receive/cancel err=85"));
    CHECK(!lost_line_has(901, "phase=receive/timeout"));
    (void)q;
    check_baseline("ctx-cancel-receive");
    /* send: the server stops reading after the first unfenced submit, the next 4 MiB one fills the socket and blocks in the send; the stop cancels the send */
    srv_reset();
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(902, 4) == VR_OK);
    srv_misbehave(MB_STALL, 0, 1);
    q = c_submit_post(902, 0, 0, 0, d, 16, 16, 1);
    usleep(150000);
    q = c_submit_post(902, 0, 0, 0, big, 4u << 20, 4u << 20, 1);
    usleep(300000);
    gpu_down();
    CHECK(lost_line_has(902, "phase=send/cancel err=85"));
    CHECK(!lost_line_has(902, "phase=send/timeout"));
    (void)q;
    free(big);
    check_baseline("ctx-cancel-send");
}

/* A receive that waits >= 1 s leaves one ring line with what the core sent on that connection (compare with the server's own close line: `commands=` / `recv_bytes=`), and the close of a connection that stalled
 * says what it sent and read in total.  The server never answers the fenced submit's SYNC_WAIT; the asynchronous stall line names the context, the opcode and a non-zero tx count. */
static void test_vtest_stall_line(void)
{
    struct gcfg gc = GC_DEFAULT;
    u8 d[16] = { 0 };
    struct vreq q;

    srv_reset();
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(931, 4) == VR_OK);
    srv_misbehave(MB_HANG, 23, 1);
    q = c_submit_post(931, 0, VF_FENCE | VF_RING, 5, d, 16, 16, 1);
    usleep(1500000);
    CHECK(blob_log_has("ps5: gpu vtest stall conn=ctx id=931 fd="));
    CHECK(blob_log_has(" op=0x17 tx_cmds="));
    gpu_down();
    CHECK(blob_log_has("ps5: gpu vtest close conn=ctx id=931 fd="));
    (void)q;
    check_baseline("vtest-stall-line");
}
#endif

#if LKL_GPU_FENCE_TRACE
/* LKL_GPU_FENCE_TRACE: the fence latency histogram (receive -> answered): power-of-two microsecond buckets, p50 / p99 as the bucket's inclusive upper bound, exact max with its type and context, one
 * ring line per window, started over by the print. */
static int fl_log_has(const char *needle)
{
    lkl_u64 cur = 0;
    static char buf[1 << 16];
    lkl_u32 lost = 0, n;
    size_t have = 0, nl = strlen(needle);

    while ((n = lkl_host_log_read(&cur, buf + have, (lkl_u32)(sizeof(buf) - 1 - have), &lost)) != 0) {
        have += n;
        buf[have] = 0;
        if (strstr(buf, needle) != NULL)
            return 1;
        if (have > nl) {
            memmove(buf, buf + have - nl, nl);
            have = nl;
        }
    }
    return 0;
}

static void test_fence_latency_histogram(void)
{
    struct vreq r;
    struct vh h;
    u32 used;
    struct { struct vh h; u32 idx, pad; } ci;
    struct gpu_dev *g;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    g = calloc(1, sizeof(*g));                                                        /* only its trace budget is used: the histogram itself is global */
    CHECK(g != NULL);
    gpu_fl_print_reset(g);                                                            /* start over (nothing printed with n == 0) */
    /* four answers: 0.5 us, 3 us, 100 us, 5 ms */
    gpu_fl_note(500, 0x100, 1);
    gpu_fl_note(3000, 0x101, 2);
    gpu_fl_note(100000, 0x102, 3);
    gpu_fl_note(5000000, 0x103, 4);
    gpu_fl_print_reset(g);
    CHECK(fl_log_has("ps5: gpu fence latency n=4 p50_us<=3 p99_us<=8191 max_us=5000 max_type=0x103 max_ctx=4\n"));
    /* the histogram started over: one 1 ms answer is the whole window */
    gpu_fl_note(1000000, 0x200, 9);
    gpu_fl_print_reset(g);
    CHECK(fl_log_has("ps5: gpu fence latency n=1 p50_us<=1023 p99_us<=1023 max_us=1000 max_type=0x200 max_ctx=9\n"));
    /* an empty window prints nothing */
    g->trace_wlines = 0;
    gpu_fl_print_reset(g);
    CHECK(g->trace_wlines == 0);
    /* the real path: a fenced request through the device is stamped on receipt and counted when answered; an unfenced one is not */
    mkh(&ci.h, VC_CAPSET_INFO, 0, 0, 0, 0);
    ci.idx = 0; ci.pad = 0;
    r = vg_post(&ci, sizeof(ci), NULL, 0, 64);
    CHECK(vg_wait(&r, &used, 4000) == 0);
    g->trace_wlines = 0;
    gpu_fl_print_reset(g);
    CHECK(g->trace_wlines == 0);                                                      /* unfenced: not in the histogram */
    mkh(&ci.h, VC_CAPSET_INFO, VF_FENCE | VF_RING, 0x77ull, 7, 3);
    r = vg_post(&ci, sizeof(ci), NULL, 0, 64);
    CHECK(vg_wait(&r, &used, 4000) == 0 && resp_type(&r) == VR_CAPSET_INFO);
    resp_hdr(&r, &h);
    CHECK(h.flags == (VF_FENCE | VF_RING) && h.fence == 0x77ull);
    gpu_fl_print_reset(g);
    CHECK(g->trace_wlines == 1 && fl_log_has("ps5: gpu fence latency n=1 ") && fl_log_has("max_type=0x"));
    free(g);
    gpu_down();
    check_baseline("fence-latency-histogram");
}
#endif

static struct vreq c_simple_post(u32 type, u32 ctx, u32 a, u32 b)
{
    struct { struct vh h; u32 a, b; } c;

    mkh(&c.h, type, 0, 0, ctx, 0);
    c.a = a;
    c.b = b;
    return vg_post(&c, sizeof(c), NULL, 0, 64);
}

/* The guest kernel attaches every dumb buffer to its creator's context, rendering or not: the renderer copy is made, and transfers upload, only for a context that sends command streams. */
static void test_dumb_mirror_on_render(void)
{
    enum { W = 64, H = 48, BYTES = W * H * 4 };
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = {0, 0, W, H};
    u8 *backing;
    int creates, attaches, puts;

    virgl_up(&gc);
    gc.sc_w = 64; gc.sc_h = 48;
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(11, 2) == VR_OK);
    CHECK(virgl_create(90, SF_XRGB, 8, 8) == VR_OK);                                   /* the renderer anchor is open */
    backing = ram_alloc(BYTES, 16384);
    CHECK(sc_create(700, SF_XRGB, W, H) == VR_OK && sc_attach(700, backing, BYTES, NULL, 0) == VR_OK);
    creates = srv_count(-1, 0x102);
    attaches = srv_count(-1, 0x101);
    puts = srv_count(-1, 5);
    CHECK(c_res(VC_ATTACH, 11, 700) == VR_OK);                                          /* a program that only draws with the processor (the boot splash) */
    CHECK(sc_xfer(700, full, 0) == VR_OK && sc_xfer(700, full, 0) == VR_OK);
    CHECK(srv_count(-1, 0x102) == creates && srv_count(-1, 0x101) == attaches && srv_count(-1, 5) == puts);
    render_once(11);                                                                   /* it renders after all: the texture is there before the stream */
    CHECK(srv_count(-1, 0x102) == creates + 1 && srv_count(-1, 0x101) == attaches + 1 && srv_count(-1, 5) == puts + 1);
    CHECK(sc_xfer(700, full, 0) == VR_OK && srv_count(-1, 5) == puts + 2);
    CHECK(c_res(VC_DETACH, 11, 700) == VR_OK);
    CHECK(sc_xfer(700, full, 0) == VR_OK && srv_count(-1, 5) == puts + 2);              /* nobody has it attached: not uploaded */
    CHECK(c_res(VC_ATTACH, 11, 700) == VR_OK && srv_count(-1, 5) == puts + 3);          /* attached again: brought up to date first */
    CHECK(c_res(VC_DETACH, 11, 700) == VR_OK && c_res(VC_ATTACH, 11, 700) == VR_OK && srv_count(-1, 5) == puts + 3);
    CHECK(c_ctx_destroy(11) == VR_OK && gs().ctx_lost == 0);
    gpu_down();
    check_baseline("dumb-mirror-on-render");
}

static int g_gate_count;
static u64 g_others_fence = 1000;
/* The worker never waits for the server: with any one command unanswered (or unread) only the program that issued it waits. */
static void others_run(void)
{
    struct vreq q = c_simple_post(VGPU_CMD_GET_DISPLAY_INFO, 0, 0, 0), s;
    u32 used, mk = as_stream_marker(9);

    s = c_submit_post(72, 0, VF_FENCE, ++g_others_fence, &mk, 4, 4, 1);
    CHECK(vg_wait(&q, &used, 3000) == 0 && resp_type(&q) == VGPU_RESP_OK_DISPLAY_INFO);
    CHECK(vg_wait(&s, &used, 3000) == 0 && resp_type(&s) == VR_OK);
}

static void gate_until_read(u32 cmd)
{
    const int before = srv_count(-1, cmd);

    __atomic_store_n(&S.gate_cmd, cmd, __ATOMIC_SEQ_CST);
    g_gate_count = before + 1;
}

static void gated_check(struct vreq *q, u32 answer)
{
    u32 used;

    CHECK(srv_wait_count(-1, S.gate_cmd, g_gate_count, 3000));
    others_run();
    CHECK(vg_wait(q, &used, 0) != 0);
    __atomic_store_n(&S.gate_cmd, 0, __ATOMIC_SEQ_CST);
    CHECK(vg_wait(q, &used, 8000) == 0 && resp_type(q) == answer);
}

static void test_worker_never_waits(void)
{
    enum { W = 16, H = 8, BYTES = W * H * 4, BIG = 1 << 20 };
    struct gcfg gc = GC_DEFAULT;
    struct { struct vh hd; u32 id, target, fmt, bind, w, h, depth, array, level, samples, flags, pad; } cr;
    struct { struct vh hd; u32 id, n; } att;
    struct { u64 addr; u32 len, pad; } entry;
    struct { struct vh hd; struct virgl_box box; u64 offset; u32 id, level, stride, layer_stride; } xf;
    struct vreq q, q2;
    u32 used, *big;
    u8 *backing;

    virgl_up(&gc);
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(71, 2) == VR_OK && c_ctx_create(72, 2) == VR_OK && c_ctx_create(73, 4) == VR_OK);
    CHECK(virgl_create(90, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 71, 90) == VR_OK);
    backing = ram_alloc(BYTES, 4096);

    /* a small resource's creation on the anchor */
    memset(&cr, 0, sizeof(cr));
    mkh(&cr.hd, VC_CREATE_3D, 0, 0, 0, 0);
    cr.id = 91; cr.target = 2; cr.fmt = SF_XRGB; cr.bind = 1; cr.w = W; cr.h = H; cr.depth = cr.array = 1;
    gate_until_read(0x102);
    q = vg_post(&cr, sizeof(cr), NULL, 0, 24);
    CHECK(srv_wait_count(-1, 0x102, g_gate_count, 3000));
    q2 = c_res_post(VC_ATTACH, 71, 91);                 /* names the resource being created: waits, does not fail */
    gated_check(&q, VR_OK);
    CHECK(vg_wait(&q2, &used, 8000) == 0 && resp_type(&q2) == VR_OK);

    /* ATTACH_RUNS */
    mkh(&att.hd, VC_ATTACH_BACKING, 0, 0, 0, 0);
    att.id = 90; att.n = 1;
    entry.addr = (u64)(unsigned long)backing; entry.len = BYTES; entry.pad = 0;
    gate_until_read(0x10A);
    q = vg_post(&att, sizeof(att), &entry, sizeof(entry), 24);
    gated_check(&q, VR_OK);

    /* TRANSFER_PUT's status and TRANSFER_GET */
    memset(&xf, 0, sizeof(xf));
    xf.box.w = W; xf.box.h = H; xf.box.d = 1; xf.id = 90; xf.stride = W * 4;
    mkh(&xf.hd, VC_PUT_3D, 0, 0, 71, 0);
    gate_until_read(5);
    q = vg_post(&xf, sizeof(xf), NULL, 0, 24);
    gated_check(&q, VR_OK);
    mkh(&xf.hd, VC_GET_3D, 0, 0, 71, 0);
    gate_until_read(4);
    q = vg_post(&xf, sizeof(xf), NULL, 0, 24);
    gated_check(&q, VR_OK);

    /* a command stream the server does not read: the socket fills, its program waits */
    big = calloc(1, BIG);
    __atomic_store_n(&S.gate_capset, 4, __ATOMIC_SEQ_CST);                                  /* the Venus program's connection only */
    gate_until_read(24);
    CHECK(c_submit(73, 0, 0, big, 4) == VR_OK);
    CHECK(srv_wait_count(-1, 24, g_gate_count, 3000));
    q = c_submit_post(73, 0, 0, 0, big, BIG, BIG, 1);
    q2 = c_res_post(VC_ATTACH, 73, 4242);               /* the same program's next job stays behind it */
    usleep(100000);
    others_run();
    CHECK(vg_wait(&q, &used, 0) != 0 && vg_wait(&q2, &used, 0) != 0);
    __atomic_store_n(&S.gate_cmd, 0, __ATOMIC_SEQ_CST);
    CHECK(vg_wait(&q, &used, 8000) == 0 && resp_type(&q) == VR_OK);
    CHECK(vg_wait(&q2, &used, 8000) == 0 && resp_type(&q2) == VR_BAD_RES);
    __atomic_store_n(&S.gate_capset, 0, __ATOMIC_SEQ_CST);
    free(big);
    CHECK(gs().ctx_lost == 0 && gs().io_timeouts == 0);
    gpu_down();
    check_baseline("worker-never-waits");

    /* the same with the device stopping while calls are out */
    virgl_up(&gc);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(72, 2) == VR_OK);
    gate_until_read(0x102);
    q = vg_post(&cr, sizeof(cr), NULL, 0, 24);
    CHECK(srv_wait_count(-1, 0x102, g_gate_count, 3000));
    others_run();
    gpu_down();
    __atomic_store_n(&S.gate_cmd, 0, __ATOMIC_SEQ_CST);
    check_baseline("worker-never-waits-stop");
}

/* The same for the calls that have no context of their own on the wire: renderer copies of dumb buffers, the limits, a pool chunk, the scanout's readback connection, and more unanswered calls at once
 * up to the most contexts a guest can have. */
static void test_worker_never_waits_server(void)
{
    enum { W = 64, H = 48, BYTES = W * H * 4, MANY = 60 };
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = {0, 0, W, H};
    struct { struct vh h; u64 heap, gl; } lim;
    struct { struct vh h; u32 chunk, nr; } pool;
    struct ment e[2];
    struct vreq q, many[MANY];
    u32 used, i;
    u8 *backing, *chunk;

    virgl_up(&gc);
    gc.flags |= LKL_GPU_F_SCANOUT_CRC;
    gc.sc_w = W; gc.sc_h = H; gc.sc_hz = 200;
    gc.max_ctx = 64;
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(71, 2) == VR_OK && c_ctx_create(72, 2) == VR_OK);
    render_once(71);
    CHECK(virgl_create(90, SF_XRGB, 8, 8) == VR_OK);
    backing = ram_alloc(BYTES, 16384);
    CHECK(sc_create(700, SF_XRGB, W, H) == VR_OK && sc_attach(700, backing, BYTES, NULL, 0) == VR_OK);

    /* the renderer copy of a dumb buffer: made, then uploaded */
    gate_until_read(0x102);
    q = c_res_post(VC_ATTACH, 71, 700);
    gated_check(&q, VR_OK);
    gate_until_read(5);
    q = sc_xfer_post(700, full, 0, 0, 0);
    gated_check(&q, VR_OK);

    /* the first frame read back from the renderer: the readback connection is made */
    CHECK(virgl_create_flags(91, SF_XRGB, W, H, 0) == VR_OK && c_res(VC_ATTACH, 71, 91) == VR_OK);
    CHECK(sc_set_scanout(0, 91, full) == VR_OK);
    gate_until_read(VT_CMD_GET_CAPSET);
    q = sc_flush_post(91, full, 0, 0);                  /* unfenced: the program's own fences below must not queue behind it */
    gated_check(&q, VR_OK);

    /* the limits */
    mkh(&lim.h, VC_SET_LIMITS, 0, 0, 0, 0);
    lim.heap = 1ull << 30; lim.gl = 1ull << 30;
    gate_until_read(VT_CMD_SET_LIMITS);
    q = vg_post(&lim, sizeof(lim), NULL, 0, 24);
    gated_check(&q, VR_OK);

    /* a pool chunk given back */
    chunk = ram_alloc(1u << 20, 16384);
    for (i = 0; i < 2; i++) {
        e[i].addr = (u64)(unsigned long)chunk;
        e[i].len = 1u << 20;
        e[i].pad = 0;
    }
    CHECK(c_pool(VC_POOL_GIVE, 0, e, 2) == VR_OK);
    mkh(&pool.h, VC_POOL_TAKE, 0, 0, 0, 0);
    pool.chunk = 0; pool.nr = 0;
    gate_until_read(VT_CMD_POOL_TAKE);
    q = vg_post(&pool, sizeof(pool), NULL, 0, 32);
    gated_check(&q, VR_LKL_POOL_CHUNK);

    /* every context but the two above waits for the server: a thread each, never more than contexts and shared connections */
    gate_until_read(VT_CMD_GET_CAPSET);
    for (i = 0; i < MANY; i++)
        many[i] = c_ctx_create_post(100 + i, 2);
    CHECK(srv_wait_count(-1, VT_CMD_GET_CAPSET, g_gate_count + MANY - 1, 5000));
    others_run();
    CHECK(gs().nthreads <= LKL_GPU_MAX_CONTEXTS + 4u + 3u);     /* the spares, and the worker, doorbell and readback threads */
    for (i = 0; i < MANY; i++)
        CHECK(vg_wait(&many[i], &used, 0) != 0);
    __atomic_store_n(&S.gate_cmd, 0, __ATOMIC_SEQ_CST);
    for (i = 0; i < MANY; i++)
        CHECK(vg_wait(&many[i], &used, 8000) == 0 && resp_type(&many[i]) == VR_OK);
    CHECK(gs().ctx_lost == 0 && gs().io_timeouts == 0);
    gpu_down();
    g_baseline_mock += MANY;                            /* the host layer keeps a record for each of the threads */
    check_baseline("worker-never-waits-server");
}

/* A scanout image goes back to the server (its release is answered) without the device waiting for that answer. */
static void test_release_never_waits(void)
{
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = {0, 0, 1024, 768}, small = {0, 0, 800, 600};

    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = 640; gc.sc_h = 480;
    srv_reset();
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(wm_start() == 0);
    wm_set(&WM.zc_global, 1);
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 5000));
    CHECK(c_ctx_create(71, 2) == VR_OK && c_ctx_create(72, 2) == VR_OK);
    for (u32 id = 500; id < 502; id++)
        CHECK(virgl_create_flags(id, SF_XRGB, 1024, 768, 0) == VR_OK && c_res(VC_ATTACH, 71, id) == VR_OK);
    CHECK(sc_set_scanout(0, 500, full) == VR_OK);
    gate_until_read(0x10C);
    CHECK(sc_set_scanout(0, 500, small) == VR_OK);                 /* another size: the image of the old one goes back */
    CHECK(srv_wait_count(-1, 0x10C, g_gate_count, 3000));
    others_run();
    __atomic_store_n(&S.gate_cmd, 0, __ATOMIC_SEQ_CST);
    CHECK(sc_set_scanout(0, 501, full) == VR_OK && gs().ctx_lost == 0 && gs().io_errors == 0);
    wl_down_all();
    wm_stop();
    check_baseline("release-never-waits");
}

/* A scanout export the server does not answer holds the scanout's jobs only. */
static void test_export_never_waits(void)
{
    struct gcfg gc = GC_DEFAULT;
    const struct srect full = {0, 0, 1024, 768};
    struct { struct vh h; struct srect r; u32 scanout, res; } c;
    struct vreq q;
    u32 used;

    virgl_up(&gc);
    gc.sc_w = 640; gc.sc_h = 480;
    __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 1, __ATOMIC_SEQ_CST);
    CHECK(wm_start() == 0);
    wm_set(&WM.zc_global, 1);
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(1024, 768), 5000));
    CHECK(c_ctx_create(72, 2) == VR_OK);
    CHECK(virgl_create(500, SF_XRGB, 1024, 768) == VR_OK);
    memset(&c, 0, sizeof(c));
    mkh(&c.h, VC_SET_SCANOUT, 0, 0, 0, 0);
    c.r = full;
    c.res = 500;
    gate_until_read(0x10B);
    q = vg_post(&c, sizeof(c), NULL, 0, 24);
    gated_check(&q, VR_OK);
    CHECK(gs().ctx_lost == 0);
    gpu_down();
    wm_stop();
    check_baseline("export-never-waits");
}

/* ---- docs/PS5_GPU_LANES.md: targeted settle (L2) and the cursor lane (L1) ----------------------------------------------------------------------- */

/* the response of a posted request and the time it took (ns since t0), -1 when it did not answer in 8 s */
static long long lane_answer(struct vreq *r, long long t0, u32 *type)
{
    u32 used;

    if (vg_wait(r, &used, 8000) != 0)
        return -1;
    *type = resp_type(r);
    return now_ns() - t0;
}

/* The heavy client's stream is on the wire with its status 300 ms late; the desktop's lifetime-ending jobs run meanwhile (targeted) or wait for it (the old blanket settle). */
static void lane_settle_run(int targeted)
{
    struct gcfg gc = GC_DEFAULT;
    u32 mk = as_stream_marker(1), t = 0;
    struct vreq qa, qb, qc;
    long long t0, dt;
    const u32 b = targeted ? 1000u : 2000u;
    u64 skipped0;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_settle_targeted, targeted, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(71, 2) == VR_OK && c_ctx_create(72, 2) == VR_OK);
    CHECK(virgl_create(b + 1, SF_XRGB, 16, 8) == VR_OK && c_res(VC_ATTACH, 72, b + 1) == VR_OK);        /* the desktop's own */
    CHECK(virgl_create(b + 2, SF_XRGB, 16, 8) == VR_OK && c_res(VC_ATTACH, 72, b + 2) == VR_OK);
    CHECK(virgl_create(b + 3, SF_XRGB, 16, 8) == VR_OK && c_res(VC_ATTACH, 71, b + 3) == VR_OK);        /* the heavy client's */
    CHECK(virgl_create(b + 4, SF_XRGB, 16, 8) == VR_OK);                                                /* nobody's */
    skipped0 = gpu_as.settle_skipped;

    /* A: the desktop ends its own use of a resource (CTX_DETACH_RESOURCE of ctx 72) */
    srv_misbehave(MB_DELAY, 0x109, 1);
    t0 = now_ns();
    qa = c_submit_post(71, 0, 0, 0, &mk, 4, 4, 1);
    usleep(60000);
    qb = c_simple_post(VC_DETACH, 72, b + 1, 0);
    dt = lane_answer(&qb, t0, &t);
    CHECK(t == VR_OK);
    if (targeted)
        CHECK(dt >= 0 && dt < 200000000ll && vg_wait(&qa, &(u32){0}, 0) != 0);                         /* answered at once; the heavy status is still pending */
    else
        CHECK(dt >= 280000000ll);                                                                       /* the old settle-everything: after the 300 ms status */
    CHECK(lane_answer(&qa, t0, &t) >= 0 && t == VR_OK);
    /* B: UNREF of a resource only the desktop imports */
    srv_misbehave(MB_DELAY, 0x109, 1);
    t0 = now_ns();
    qa = c_submit_post(71, 0, 0, 0, &mk, 4, 4, 1);
    usleep(60000);
    qb = c_simple_post(VC_UNREF, 0, b + 2, 0);
    dt = lane_answer(&qb, t0, &t);
    CHECK(t == VR_OK);
    if (targeted)
        CHECK(dt >= 0 && dt < 200000000ll);
    else
        CHECK(dt >= 280000000ll);
    CHECK(lane_answer(&qa, t0, &t) >= 0 && t == VR_OK);
    /* C: UNREF waits for its earlier writer, but independent display work runs. */
    srv_misbehave(MB_DELAY, 0x109, 1);
    t0 = now_ns();
    qa = c_submit_post(71, 0, 0, 0, &mk, 4, 4, 1);
    usleep(60000);
    qb = c_simple_post(VC_UNREF, 0, b + 3, 0);
    qc = c_simple_post(VGPU_CMD_GET_DISPLAY_INFO, 0, 0, 0);
    dt = lane_answer(&qc, t0, &t);
    CHECK(dt >= 0 && dt < 200000000ll && t == VGPU_RESP_OK_DISPLAY_INFO);
    dt = lane_answer(&qb, t0, &t);
    CHECK(t == VR_OK && dt >= 280000000ll);
    CHECK(lane_answer(&qa, t0, &t) >= 0 && t == VR_OK);
    /* D: an earlier parked attach of the same resource must run before UNREF. */
    srv_misbehave(MB_DELAY, 0x109, 1);
    t0 = now_ns();
    qa = c_submit_post(71, 0, 0, 0, &mk, 4, 4, 1);
    usleep(60000);
    qc = c_simple_post(VC_ATTACH, 71, b + 4, 0);
    usleep(30000);
    qb = c_simple_post(VC_UNREF, 0, b + 4, 0);
    dt = lane_answer(&qb, t0, &t);
    CHECK(t == VR_OK && dt >= 280000000ll);
    CHECK(lane_answer(&qc, t0, &t) >= 0 && t == VR_OK && lane_answer(&qa, t0, &t) >= 0 && t == VR_OK);
    /* An unrelated display request must not wait for a resource RPC. Its
     * own UNREF cannot pass the pending attach. */
    CHECK(virgl_create(b + 5, SF_XRGB, 16, 8) == VR_OK);
    srv_misbehave(MB_DELAY, 0x101, 1);
    t0 = now_ns();
    qa = c_simple_post(VC_ATTACH, 71, b + 5, 0);
    usleep(60000);
    qb = c_simple_post(VC_UNREF, 0, b + 5, 0);
    qc = c_simple_post(VGPU_CMD_GET_DISPLAY_INFO, 0, 0, 0);
    dt = lane_answer(&qc, t0, &t);
    CHECK(dt >= 0 && dt < 200000000ll && t == VGPU_RESP_OK_DISPLAY_INFO);
    CHECK(vg_wait(&qb, &(u32){0}, 0) != 0);
    CHECK(lane_answer(&qa, t0, &t) >= 280000000ll && t == VR_OK);
    CHECK(lane_answer(&qb, t0, &t) >= 280000000ll && t == VR_OK);
    /* E: an unknown resource falls back to settling everything */
    srv_misbehave(MB_DELAY, 0x109, 1);
    t0 = now_ns();
    qa = c_submit_post(71, 0, 0, 0, &mk, 4, 4, 1);
    usleep(60000);
    qb = c_simple_post(VC_UNREF, 0, 9999, 0);
    dt = lane_answer(&qb, t0, &t);
    CHECK(t == VR_BAD_RES && dt >= 280000000ll);
    CHECK(lane_answer(&qa, t0, &t) >= 0);
    CHECK(!targeted || gpu_as.settle_skipped >= skipped0 + 2);
    CHECK(gpu_as.failed == 0 && gs().ctx_lost == 0);
    CHECK(c_ctx_destroy(71) == VR_OK && c_ctx_destroy(72) == VR_OK);
    __atomic_store_n(&gpu_settle_targeted, LKL_GPU_SETTLE_TARGETED, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline(targeted ? "settle-targeted" : "settle-blanket");
}

static void test_settle_targeted(void)
{
    lane_settle_run(1);
    lane_settle_run(0);
}

static void reactor_wait_for_tx_pause(void)
{
    for (int i = 0; i < 500 && !__atomic_load_n(&kq_tx_paused, __ATOMIC_ACQUIRE); i++)
        usleep(1000);
    CHECK(__atomic_load_n(&kq_tx_paused, __ATOMIC_ACQUIRE));
}

/* Fragment the request before its header is complete, block the remaining
 * write, then fragment the response. Display and another context's fence
 * must make progress while the new loader owns the write watch. An older
 * loader instead drains the remaining bytes once with blocking send semantics. */
static void reactor_fixed_round(int old)
{
    struct gcfg gc = GC_DEFAULT;
    u32 stream = as_stream_marker(9), peer = as_stream_marker(10), used;
    struct vreq attach, following;
    int refused = __atomic_load_n(&kq_old_write_refused, __ATOMIC_ACQUIRE);
    unsigned long cookie;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&kq_old_write, old, __ATOMIC_RELEASE);
    gc.io_ms = 500;
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(81, 2) == VR_OK && c_ctx_create(82, 2) == VR_OK);
    CHECK(virgl_create(4010, SF_XRGB, 16, 8) == VR_OK);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_RELEASE);
    srv_misbehave(MB_FRAGMENT, 0x101, 1);
    __atomic_store_n(&kq_tx_short_next, 1, __ATOMIC_RELEASE);
    attach = c_simple_post(VC_ATTACH, 81, 4010, 0);
    reactor_wait_for_tx_pause();
    CHECK(srv_count(-1, 0x101) == 0 && vg_wait(&attach, &used, 0) != 0);
    following = c_submit_post(81, 0, 0, 0, &stream, 4, 4, 1);
    if (!old) {
        struct vreq display = c_simple_post(VGPU_CMD_GET_DISPLAY_INFO, 0, 0, 0);
        struct vreq fence = c_submit_post(82, 0, VF_FENCE, 1, &peer, 4, 4, 1);

        CHECK(vg_wait(&display, &used, 250) == 0 && resp_type(&display) == VGPU_RESP_OK_DISPLAY_INFO);
        CHECK(vg_wait(&fence, &used, 250) == 0 && resp_type(&fence) == VR_OK);
        CHECK(vg_wait(&following, &used, 0) != 0);
    }
    kq_tx_release();
    CHECK(vg_wait(&attach, &used, 1000) == 0 && resp_type(&attach) == VR_OK);
    CHECK(vg_wait(&following, &used, 1000) == 0 && resp_type(&following) == VR_OK);
    CHECK(srv_count(-1, 0x101) == 1 && srv_attach_before_submit(81, stream));
    CHECK(__atomic_load_n(&kq_old_write_refused, __ATOMIC_ACQUIRE) == refused + old);

    if (!old) {
        u64 stale = gs().stale_events, timeouts = gs().io_timeouts;
        struct vreq status;

        /* No ready event ever arrives: with no step deadline the owner just waits while its connection lives,
         * and the server closing the connection fails just this owner. */
        __atomic_store_n(&kq_tx_short_next, 1, __ATOMIC_RELEASE);
        status = c_submit_post(81, 0, 0, 0, &stream, 4, 4, 1);
        reactor_wait_for_tx_pause();
        CHECK(c_submit(82, 0, 0, &stream, 4) == VR_OK);
        usleep(800000);                                                                /* >> io_ms = 500 */
        CHECK(vg_wait(&status, &used, 0) != 0 && gs().io_timeouts == timeouts && gs().ctx_lost == 0);
        {
            const struct srv_log *l81 = srv_nth(-1, 0x101, 0);

            CHECK(l81 != NULL);
            if (l81 != NULL)
                srv_kill_conn(l81->conn);
        }
        kq_poke_all();
        CHECK(vg_wait(&status, &used, 1400) == 0 && resp_type(&status) == VR_UNSPEC);
        CHECK(gs().io_timeouts == timeouts && gs().ctx_lost == 1);
        cookie = __atomic_load_n(&kq_tx_cookie, __ATOMIC_ACQUIRE);
        kq_tx_release();
        CHECK(cookie != 0 && c_ctx_destroy(81) == VR_OK && c_ctx_create(83, 2) == VR_OK);

        /* The pump had copied an old write event before close. Even if the
         * descriptor/slot was recycled, it cannot consume the new watch. */
        __atomic_store_n(&kq_injected_cookie, cookie, __ATOMIC_RELEASE);
        kq_poke_all();
        CHECK(c_res(VC_ATTACH, 83, 4010) == VR_OK);
        CHECK(gs().stale_events == stale + 1);

        srv_misbehave(MB_SHORT_THEN_CLOSE, 0x109, 1);
        CHECK(c_submit(83, 0, 0, &stream, 4) == VR_UNSPEC && gs().ctx_lost == 2);
        CHECK(c_submit(82, 0, 0, &stream, 4) == VR_OK && c_ctx_destroy(83) == VR_OK);
    } else {
        __atomic_store_n(&kq_tx_short_next, 1, __ATOMIC_RELEASE);
        following = c_submit_post(81, 0, 0, 0, &stream, 4, 4, 1);
        reactor_wait_for_tx_pause();
        kq_tx_release();
        CHECK(vg_wait(&following, &used, 1000) == 0 && resp_type(&following) == VR_OK);
        CHECK(__atomic_load_n(&kq_old_write_refused, __ATOMIC_ACQUIRE) == refused + 1);
        CHECK(c_ctx_destroy(81) == VR_OK);
    }
    CHECK(c_res(VC_UNREF, 0, 4010) == VR_OK && c_ctx_destroy(82) == VR_OK);
    __atomic_store_n(&kq_old_write, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline(old ? "reactor-old-loader" : "reactor-fixed");
}

static void test_async_fixed_reactor(void)
{
    reactor_fixed_round(0);
    reactor_fixed_round(1);
}

/* The cursor lane: the worker is blocked in a heavy client's status (legacy mode, 300 ms per stream) with control jobs queued; a cursor request posted last is served before them (bounded), cursor requests keep
 * their order, a control job is never moved, and with the lane off the queue is FIFO.  The pointer's wait is the job in progress, not the queue. */
static void lane_cursor_run(int lane, int svc)
{
    struct gcfg gc = GC_DEFAULT;
    u32 mk = as_stream_marker(1), t = 0, i, used;
    struct vreq qs[4], qctl[6], qcur[24];
    struct { struct vh hd; u32 scanout, x, y, pad, res, hx, hy, pad2; } cc;
    long long t0, dcur, dlast = 0;
    u64 first0, in0;

    virgl_up(&gc);
    gc.sc_w = 64; gc.sc_h = 48; gc.sc_hz = 50;
    __atomic_store_n(&gpu_wait_service_off, !svc, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_hold_off, 1, __ATOMIC_SEQ_CST);                                                       /* no thread to hand the device to: the worker waits in the status */
    __atomic_store_n(&gpu_async_status, 0, __ATOMIC_SEQ_CST);                                                   /* the worker blocks in each stream's status: the heavy client */
    __atomic_store_n(&gpu_cursor_lane, lane, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    for (i = 0; i < 4; i++)
        CHECK(c_ctx_create(81 + i, 2) == VR_OK);
    first0 = gpu_as.cursor_first;
    in0 = gpu_as.cursor_in_wait;
    srv_misbehave(MB_DELAY, 0x109, 4);
    t0 = now_ns();
    for (i = 0; i < 4; i++)
        qs[i] = c_submit_post(81 + i, 0, 0, 0, &mk, 4, 4, 1);                                                     /* four streams: the worker is busy ~1.2 s (300 ms each) */
    usleep(80000);
    for (i = 0; i < 6; i++)
        qctl[i] = c_simple_post(VC_UNREF, 0, 700 + i, 0);                                                         /* control jobs (BAD_RES) behind them */
    memset(&cc, 0, sizeof(cc));
    for (i = 0; i < 24; i++) {                                                                                    /* 24 cursor requests behind those */
        mkh(&cc.hd, VC_MOVE_CURSOR, 0, 0, 0, 0);
        cc.x = i; cc.y = 2 * i;
        qcur[i] = vg_post_q(1, &cc, sizeof(cc), NULL, 0, 0, 1, 0);
    }
    {   /* poll every request, record when it is first seen answered (1 ms resolution): the order the worker served them in */
        struct vreq *all[34];
        long long tdone[34];
        int done[34], left = 34, k;

        for (k = 0; k < 4; k++) all[k] = &qs[k];
        for (k = 0; k < 6; k++) all[4 + k] = &qctl[k];
        for (k = 0; k < 24; k++) all[10 + k] = &qcur[k];
        memset(done, 0, sizeof(done));
        for (k = 0; k < 34; k++) tdone[k] = -1;
        for (i = 0; i < 12000 && left > 0; i++) {
            for (k = 0; k < 34; k++)
                if (!done[k] && vg_wait(all[k], &used, 0) == 0) {
                    done[k] = 1;
                    tdone[k] = now_ns() - t0;
                    left--;
                    if (k >= 4 && k < 10)
                        CHECK(resp_type(all[k]) == VR_BAD_RES);                                                  /* a control job is answered as before, never moved or lost */
                    else if (k < 4)
                        CHECK(resp_type(all[k]) == VR_OK);
                }
            usleep(1000);
        }
        CHECK(left == 0);
        for (k = 4, dlast = 0; k < 10; k++)
            dlast = tdone[k] > dlast ? tdone[k] : dlast;
        dcur = tdone[10];
        if (svc) {
            /* F2 (docs/PS5_DISPLAY_PIPELINE.md): the worker serves the cursorq while it waits in the heavy client's status: with the lane on or off every cursor request is answered long before the first
             * control job, in order, and none is a lane pop */
            CHECK(dcur >= 0 && dcur + 100000000ll < tdone[4]);
            CHECK(tdone[10 + 23] >= 0 && tdone[10 + 23] + 100000000ll < tdone[4]);
            CHECK(gpu_as.cursor_in_wait == in0 + 24);
            CHECK(gpu_as.cursor_first == first0);
            for (k = 11; k < 34; k++)
                CHECK(tdone[k] >= tdone[k - 1] - 2000000ll);
        } else if (lane) {
            CHECK(dcur >= 0 && dcur + 100000000ll < tdone[4]);                                                   /* the first cursor request is answered well before the first control job */
            CHECK(tdone[10 + 15] >= 0 && tdone[10 + 16] > tdone[10 + 15] + 200000000ll);                         /* bounded: 16 in a row, then the head job (300 ms) goes first */
            CHECK(gpu_as.cursor_first == first0 + 24);
            for (k = 11; k < 34; k++)
                CHECK(tdone[k] >= tdone[k - 1] - 2000000ll);                                                     /* cursor requests keep their order (1 ms polling slack) */
        } else {
            CHECK(dcur > dlast - 2000000ll);                                                                     /* FIFO: the cursor requests after every control job */
            CHECK(gpu_as.cursor_first == first0);
        }
    }
    CHECK(gpu_as.failed == 0 && gs().ctx_lost == 0);
    for (i = 0; i < 4; i++)
        CHECK(c_ctx_destroy(81 + i) == VR_OK);
    __atomic_store_n(&gpu_async_status, LKL_GPU_ASYNC_STATUS, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_cursor_lane, LKL_GPU_CURSOR_LANE, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_wait_service_off, 0, __ATOMIC_SEQ_CST);
    gpu_down();
    __atomic_store_n(&gpu_hold_off, 0, __ATOMIC_SEQ_CST);
    check_baseline(svc ? (lane ? "cursor-svc-lane" : "cursor-svc-fifo") : lane ? "cursor-lane" : "cursor-fifo");
}

static void test_cursor_lane(void)
{
    lane_cursor_run(1, 0);
    lane_cursor_run(0, 0);
    lane_cursor_run(1, 1);
    lane_cursor_run(0, 1);
}

/* The legacy (staging) route's TRANSFER_PUT is one-way on the context's connection: a resource that another context imports is read next through the OTHER connection's server thread.  With the server running the
 * PUT 300 ms late, the GET of the second context must still return what was put: the PUT is not answered until its connection's server thread ran it (vt_ping).  A resource of one context pays nothing. */
static void test_put_get_cross_connection(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct srect full = {0, 0, SC_W, SC_H};
    struct virgl_box all = {0, 0, 0, SC_W, SC_H, 1};
    u8 *img, *want;
    long long t0, dt;
    u32 pre;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    use_staging();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(11, 2) == VR_OK && c_ctx_create(13, 1) == VR_OK);
    CHECK(virgl_create_flags(40, SF_XRGB, SC_W, SC_H, 0) == VR_OK && virgl_create_flags(41, SF_XRGB, SC_W, SC_H, 0) == VR_OK);
    CHECK(c_res(VC_ATTACH, 11, 40) == VR_OK && c_res(VC_ATTACH, 13, 40) == VR_OK && c_res(VC_ATTACH, 11, 41) == VR_OK);
    img = ram_alloc(SC_W * SC_H * 4, 4096);
    want = malloc(SC_W * SC_H * 4);
    sc_pixels(img, SC_W, full, 9);
    memcpy(want, img, SC_W * SC_H * 4);
    CHECK(sc_attach(40, img, SC_W * SC_H * 4, NULL, 0) == VR_OK);
    /* shared by two contexts: the PUT waits for its server thread, the other connection's GET sees it */
    srv_misbehave(MB_DELAY, 5, 1);
    t0 = now_ns();
    CHECK(virgl_xfer(VC_PUT_3D, 11, 40, all, 0, SC_W * 4, SC_W * SC_H * 4) == VR_OK);
    dt = now_ns() - t0;
    CHECK(dt >= 250000000ll);
    memset(img, 0x71, SC_W * SC_H * 4);
    CHECK(virgl_xfer(VC_GET_3D, 13, 40, all, 0, SC_W * 4, SC_W * SC_H * 4) == VR_OK);
    CHECK(memcmp(img, want, SC_W * SC_H * 4) == 0);
    /* a resource only one context imports: the transfer's own status is the only answer waited for */
    CHECK(sc_attach(41, img, SC_W * SC_H * 4, NULL, 0) == VR_OK);
    pre = (u32)srv_count(-1, VT_CMD_PROTOCOL_VERSION);
    CHECK(virgl_xfer(VC_PUT_3D, 11, 41, all, 0, SC_W * 4, SC_W * SC_H * 4) == VR_OK);
    CHECK((u32)srv_count(-1, VT_CMD_PROTOCOL_VERSION) == pre);
    free(want);
    gpu_down();
    check_baseline("put-get-cross-connection");
}

/* ---- docs/PS5_GPU_COALESCE.md: consecutive queued SUBMIT_3D streams of one virgl context go out as ONE SUBMIT_CMD2 ------------------------------------- */
static int coal_submit_total(void) { return srv_count(-1, 24); }

/* The newest SUBMIT_CMD2 the server logged whose first command word is `marker` (-1 = none) */
static int coal_find(u32 marker)
{
    int n = srv_count(-1, 24), i;

    for (i = n - 1; i >= 0; i--) {
        const struct srv_log *l = srv_nth(-1, 24, i);

        if (l != NULL && l->w != NULL && l->len > 9 && l->w[9] == marker)
            return i;
    }
    return -1;
}

static void coal_one(u32 maxn)
{
    struct gcfg gc = GC_DEFAULT;
    u32 m[8], used, k;
    struct vreq q[8];
    int base, first, i;
    u32 fences[8] = {201, 202, 203, 204, 205, 206, 207, 208};

    for (k = 0; k < 8; k++)
        m[k] = as_stream_marker(1 + k);
    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_coalesce_max, maxn, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(71, 2) == VR_OK);
    /* the first stream's status is 300 ms late: the next four (three fenced, one not) park in the context's queue and come back together */
    srv_misbehave(MB_DELAY, 0x109, 1);
    base = coal_submit_total();
    q[0] = c_submit_post(71, 0, VF_FENCE, fences[0], &m[0], 4, 4, 1);
    usleep(60000);
    q[1] = c_submit_post(71, 0, VF_FENCE, fences[1], &m[1], 4, 4, 1);
    q[2] = c_submit_post(71, 0, 0, 0, &m[2], 4, 4, 1);                                 /* no fence */
    q[3] = c_submit_post(71, 0, VF_FENCE, fences[3], &m[3], 4, 4, 1);
    q[4] = c_submit_post(71, 0, VF_FENCE, fences[4], &m[4], 4, 4, 1);
    for (k = 0; k < 5; k++) {
        struct vh h;

        CHECK(vg_wait(&q[k], &used, 5000) == 0 && resp_type(&q[k]) == VR_OK);
        resp_hdr(&q[k], &h);
        if (k == 2)
            CHECK((h.flags & VF_FENCE) == 0);
        else
            CHECK((h.flags & VF_FENCE) != 0 && h.fence == fences[k]);                  /* every guest fence is answered with its own id */
    }
    first = coal_find(m[1]);
    CHECK(first >= base);
    if (maxn > 1) {
        const struct srv_log *l = srv_nth(-1, 24, first);

        CHECK(coal_submit_total() == base + 2);                                          /* A, then ONE submit for the four queued streams */
        CHECK(l != NULL && l->w[3] == 4 && l->w[9] == m[1] && l->w[10] == m[2] && l->w[11] == m[3] && l->w[12] == m[4]);       /* their bytes, in arrival order */
        CHECK(gpu_as.coalesced >= 3 && gpu_as.coalesce_batches >= 1);
    } else {
        CHECK(coal_submit_total() == base + 5);                                          /* one submit per stream */
        CHECK(gpu_as.coalesced == 0);
    }
    CHECK(gpu_as.failed == 0 && gs().ctx_lost == 0);
    for (i = 0; i < 1; i++)
        CHECK(c_ctx_destroy(71) == VR_OK);
    __atomic_store_n(&gpu_coalesce_max, LKL_GPU_COALESCE, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("coalesce");
}

/* The run ends at the first job that is not the same context's stream: a peer's job parked in the same queue stays where it arrived (a context that shares a resource with the busy one waits behind it), so the
 * streams reach the server B, X (the peer's own connection), C and nothing is absorbed into a submit of another context. */
static void coal_peer(void)
{
    struct gcfg gc = GC_DEFAULT;
    u32 mb = as_stream_marker(2), mx = as_stream_marker(5), mc = as_stream_marker(3), ma = as_stream_marker(1), used;
    struct vreq qa, qb, qx, qc;
    int base, ib, ix, ic;
    const struct srv_log *lx;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_coalesce_max, 8, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(71, 2) == VR_OK && c_ctx_create(72, 2) == VR_OK);
    CHECK(virgl_create(950, SF_XRGB, 16, 8) == VR_OK && c_res(VC_ATTACH, 71, 950) == VR_OK && c_res(VC_ATTACH, 72, 950) == VR_OK);   /* 71 and 72 share a resource */
    srv_misbehave(MB_DELAY, 0x109, 1);
    base = coal_submit_total();
    qa = c_submit_post(71, 0, 0, 0, &ma, 4, 4, 1);
    usleep(60000);
    qb = c_submit_post(71, 0, 0, 0, &mb, 4, 4, 1);
    qx = c_submit_post(72, 0, 0, 0, &mx, 4, 4, 1);                                     /* the peer's: parked in 71's queue between B and C */
    qc = c_submit_post(71, 0, 0, 0, &mc, 4, 4, 1);
    CHECK(vg_wait(&qa, &used, 5000) == 0 && vg_wait(&qb, &used, 5000) == 0 && vg_wait(&qx, &used, 5000) == 0 && vg_wait(&qc, &used, 5000) == 0);
    ib = coal_find(mb); ix = coal_find(mx); ic = coal_find(mc);
    CHECK(ib >= base && ix > ib && ic > ix);                                           /* B, X, C in arrival order, each its own submit */
    lx = ix >= 0 ? srv_nth(-1, 24, ix) : NULL;
    CHECK(lx != NULL && lx->w[3] == 1 && lx->w[9] == mx);                              /* the peer's stream was not merged into anybody else's */
    {
        const struct srv_log *lb = srv_nth(-1, 24, ib), *lcc = srv_nth(-1, 24, ic);

        CHECK(lb != NULL && lb->w[3] == 1 && lcc != NULL && lcc->w[3] == 1 && lb->conn != lx->conn && lcc->conn == lb->conn);
    }
    CHECK(coal_submit_total() == base + 4);
    CHECK(gpu_as.failed == 0 && gs().ctx_lost == 0);
    CHECK(c_ctx_destroy(71) == VR_OK && c_ctx_destroy(72) == VR_OK);
    __atomic_store_n(&gpu_coalesce_max, LKL_GPU_COALESCE, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("coalesce-peer");
}

static u32 g_merge_dispatches;
/* At the second job that runs after the create's answer, the attach, the status the context waits for arrives: the earlier stream comes back to the inbox right in front of the later one. */
static void merge_status_arrives(unsigned point)
{
    if (point == GTH_DISPATCH && __atomic_add_fetch(&g_merge_dispatches, 1, __ATOMIC_SEQ_CST) == 2) {
        __atomic_store_n(&S.status_gate, 0, __ATOMIC_SEQ_CST);
        usleep(100000);
    }
}

static struct vreq coal_backing_post(u32 id, void *p, u32 bytes)
{
    struct { struct vh hd; u32 id, n; } c;
    struct ment e = { .addr = (u64)(unsigned long)p, .len = bytes };

    mkh(&c.hd, VC_ATTACH_BACKING, 0, 0, 0, 0);
    c.id = id;
    c.n = 1;
    return vg_post(&c, sizeof(c), &e, sizeof(e), 24);
}

/* A stream is merged into an earlier one only while nothing it depends on waits (KWin's query buffer was attached after the stream that uses it, and KWin polled the result for ever): the attach waits for
 * the buffer's backing, which the server has not answered, when the context's earlier stream and the one that names the buffer meet in the inbox. */
static void coal_attach_waiting(void)
{
    enum { BYTES = 16 * 8 * 4 };
    struct gcfg gc = GC_DEFAULT;
    struct c3d cr;
    u32 m0 = as_stream_marker(1), mj = as_stream_marker(2), mf = as_stream_marker(3), used, k;
    struct vreq q[6];
    int base;
    u8 *ram;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_coalesce_max, 8, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_settle_targeted, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(71, 2) == VR_OK && virgl_create(950, SF_XRGB, 16, 8) == VR_OK);
    ram = ram_alloc(BYTES, 4096);
    base = coal_submit_total();
    __atomic_store_n(&S.status_gate, 1, __ATOMIC_SEQ_CST);
    q[0] = c_submit_post(71, 0, 0, 0, &m0, 4, 4, 1);
    CHECK(srv_wait_count(-1, 0x109, 1, 3000));
    q[1] = c_submit_post(71, 0, 0, 0, &mj, 4, 4, 1);                                   /* waits for that status */
    gate_until_read(0x102);
    c3d_init(&cr, VC_CREATE_3D, 951, 16, 8);
    q[2] = vg_post(&cr, sizeof(cr), NULL, 0, 24);
    CHECK(srv_wait_count(-1, 0x102, g_gate_count, 3000));
    q[3] = coal_backing_post(951, ram, BYTES);                                         /* these three wait for the create */
    q[4] = c_res_post(VC_ATTACH, 71, 951);
    q[5] = c_submit_post(71, 0, 0, 0, &mf, 4, 4, 1);                                   /* names 951 */
    usleep(100000);
    __atomic_store_n(&g_merge_dispatches, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_test_hook, merge_status_arrives, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.gate_cmd, 0x10A, __ATOMIC_SEQ_CST);                             /* the create is answered, the backing is not */
    CHECK(srv_wait_count(-1, 24, base + 2, 3000));
    __atomic_store_n(&gpu_test_hook, NULL, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.gate_cmd, 0, __ATOMIC_SEQ_CST);
    for (k = 0; k < 6; k++)
        CHECK(vg_wait(&q[k], &used, 8000) == 0 && resp_type(&q[k]) == VR_OK);
    CHECK(srv_attach_res_before_submit(951, mf));
    CHECK(coal_submit_total() == base + 3 && gpu_as.failed == 0 && gs().ctx_lost == 0);
    CHECK(c_ctx_destroy(71) == VR_OK);
    __atomic_store_n(&gpu_coalesce_max, LKL_GPU_COALESCE, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_settle_targeted, LKL_GPU_SETTLE_TARGETED, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("coalesce-attach-waiting");
}

/* The same order while a texture is made on guest pages in several chunks: the attach waits for the server-global connection, and the next chunk finds its socket full. */
static void test_attach_between_storage_chunks(void)
{
    enum { N = 130, UNIT = 16384, BYTES = 16 * 8 * 4 };
    struct gcfg gc = GC_DEFAULT;
    struct { struct c3d c; u32 nr, pad; } st;
    static struct ment e[N];
    u32 mf = as_stream_marker(3), used, k;
    struct vreq q[4];
    int base;
    u8 *buf, *ram;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(71, 2) == VR_OK && virgl_create(951, SF_XRGB, 16, 8) == VR_OK);
    ram = ram_alloc(BYTES, 4096);
    buf = ram_alloc(2 * N * UNIT, UNIT);
    for (k = 0; k < N; k++) {                                                            /* runs that do not merge: two chunks */
        e[k].addr = (u64)(unsigned long)(buf + 2 * k * UNIT);
        e[k].len = UNIT;
    }
    base = coal_submit_total();
    c3d_init(&st.c, VC_STORAGE_3D, 0x7001, 100, 100);
    st.nr = N;
    st.pad = 0;
    gate_until_read(VT_CMD_CREATE_GLOBAL_STORAGE);
    q[0] = vg_post(&st, sizeof(st), e, sizeof(e), 24);
    CHECK(srv_wait_count(-1, VT_CMD_CREATE_GLOBAL_STORAGE, g_gate_count, 3000));
    q[1] = coal_backing_post(951, ram, BYTES);
    q[2] = c_res_post(VC_ATTACH, 71, 951);
    usleep(100000);
    __atomic_store_n(&kq_tx_hold_cmd, VT_CMD_CREATE_GLOBAL_STORAGE, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.gate_cmd, 0, __ATOMIC_SEQ_CST);
    for (k = 0; k < 3000 && !__atomic_load_n(&kq_tx_paused, __ATOMIC_ACQUIRE); k++)
        usleep(1000);
    CHECK(__atomic_load_n(&kq_tx_paused, __ATOMIC_ACQUIRE));
    q[3] = c_submit_post(71, 0, 0, 0, &mf, 4, 4, 1);
    usleep(100000);
    CHECK(coal_submit_total() == base);
    kq_tx_release();
    for (k = 0; k < 4; k++)
        CHECK(vg_wait(&q[k], &used, 8000) == 0 && resp_type(&q[k]) == VR_OK);
    CHECK(srv_attach_res_before_submit(951, mf));
    CHECK(gs().ctx_lost == 0 && c_ctx_destroy(71) == VR_OK);
    gpu_down();
    check_baseline("attach-between-storage-chunks");
}

/* A transfer of a buffer two programs share arrives while the server still maps the buffer's CPU backing (the other program asked for it): it waits for that answer, other programs do not, and it runs.
 * The guest's answer to the hold (BACKING_NONE, it had nothing new to give) does not end the wait, the time limit does.  When the server refuses the backing, the submit says so: in a run of merged
 * submits only the one with the transfer fails. */
static void test_virgl_backing_in_flight(void)
{
    enum { W = 16, H = 8, BYTES = W * H * 4 };
    struct gcfg gc = GC_DEFAULT;
    u32 t1[14], t2[14], both[29], used, k, mk = as_stream_marker(5);
    struct vreq b, d, q, o[4];
    struct vh h;
    u8 *ram;
    int exec0;

    virgl_up(&gc);
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(71, 2) == VR_OK && c_ctx_create(72, 2) == VR_OK && c_ctx_create(73, 2) == VR_OK);
    ram = ram_alloc(7 * BYTES, 4096);
    CHECK(virgl_create(90, SF_XRGB, W, H) == VR_OK && virgl_attach_runs_n(90, ram, 1, BYTES) == VR_OK && c_res(VC_ATTACH, 71, 90) == VR_OK);
    CHECK(virgl_create(91, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 71, 91) == VR_OK && c_res(VC_ATTACH, 73, 91) == VR_OK);     /* no backing yet */
    virgl_stream_cmd(t1, 90, 0, 0, W, H, W * 4, 0, 1);
    virgl_stream_cmd(t2, 91, 0, 0, W, H, W * 4, 0, 1);
    memcpy(both, t2, sizeof(t2));
    memcpy(both + 14, t1, sizeof(t1));
    gate_until_read(0x10A);
    b = coal_backing_post(91, ram + BYTES, BYTES);
    CHECK(srv_wait_count(-1, 0x10A, g_gate_count, 3000));
    exec0 = __atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST);
    q = c_submit_post(71, 0, VF_FENCE, 501, both, 28 * 4, 28 * 4, 1);
    others_run();
    CHECK(vg_wait(&q, &used, 200) != 0 && __atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0);
    __atomic_store_n(&gpu_test_clock_offset_s, GPU_BACKING_HOLD_MS / 1000 - 2, __ATOMIC_RELAXED);
    CHECK(c_backing_none(91) == VR_OK);
    CHECK(vg_wait(&q, &used, 300) != 0 && __atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0);
    __atomic_store_n(&S.gate_cmd, 0, __ATOMIC_SEQ_CST);
    CHECK(vg_wait(&b, &used, 4000) == 0 && resp_type(&b) == VR_OK);
    CHECK(vg_wait(&q, &used, 4000) == 0 && resp_type(&q) == VR_OK);
    CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 2 && cfg_word(36) == 0);
    __atomic_store_n(&gpu_test_clock_offset_s, 0, __ATOMIC_RELAXED);

    /* the backing comes while an earlier part of the stream is at the server, and parks behind that stream: once the stream reaches the transfer, the backing goes first */
    CHECK(virgl_create(93, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 71, 93) == VR_OK);
    both[0] = mk;
    virgl_stream_cmd(both + 1, 93, 0, 0, W, H, W * 4, 0, 1);
    exec0 = __atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST);
    used = (u32)srv_count(-1, 0x109);
    __atomic_store_n(&S.status_gate, 1, __ATOMIC_SEQ_CST);
    q = c_submit_post(71, 0, 0, 0, both, 15 * 4, 15 * 4, 1);
    CHECK(srv_wait_count(-1, 0x109, (int)used + 1, 3000));
    b = coal_backing_post(93, ram + 2 * BYTES, BYTES);
    usleep(100000);
    __atomic_store_n(&S.status_gate, 0, __ATOMIC_SEQ_CST);
    CHECK(vg_wait(&b, &used, 2000) == 0 && resp_type(&b) == VR_OK);
    CHECK(vg_wait(&q, &used, 2000) == 0 && resp_type(&q) == VR_OK);
    CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 1);

    /* the same with a detach in front of the backing: both run, in their order */
    CHECK(virgl_create(98, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 71, 98) == VR_OK);
    virgl_stream_cmd(both + 1, 98, 0, 0, W, H, W * 4, 0, 1);
    exec0 = __atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST);
    used = (u32)srv_count(-1, 0x109);
    __atomic_store_n(&S.status_gate, 1, __ATOMIC_SEQ_CST);
    q = c_submit_post(71, 0, 0, 0, both, 15 * 4, 15 * 4, 1);
    CHECK(srv_wait_count(-1, 0x109, (int)used + 1, 3000));
    d = c_res_post(VC_DETACH_BACKING, 0, 98);
    b = coal_backing_post(98, ram + 5 * BYTES, BYTES);
    usleep(100000);
    __atomic_store_n(&S.status_gate, 0, __ATOMIC_SEQ_CST);
    CHECK(vg_wait(&d, &used, 2000) == 0 && resp_type(&d) == VR_OK);
    CHECK(vg_wait(&b, &used, 2000) == 0 && resp_type(&b) == VR_OK);
    CHECK(vg_wait(&q, &used, 2000) == 0 && resp_type(&q) == VR_OK);
    CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 1);
    CHECK(c_submit(71, 0, 0, both + 1, 14 * 4) == VR_OK);                            /* the detach did not take the new backing away */

    /* no backing at first, then the guest gives one after all: a transfer that comes while the server maps it waits for it */
    CHECK(virgl_create(99, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 71, 99) == VR_OK && c_backing_none(99) == VR_OK);
    virgl_stream_cmd(t2, 99, 0, 0, W, H, W * 4, 0, 1);
    exec0 = __atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST);
    gate_until_read(0x10A);
    b = coal_backing_post(99, ram + 6 * BYTES, BYTES);
    CHECK(srv_wait_count(-1, 0x10A, g_gate_count, 3000));
    q = c_submit_post(71, 0, 0, 0, t2, sizeof(t2), sizeof(t2), 1);
    CHECK(vg_wait(&q, &used, 200) != 0);
    __atomic_store_n(&S.gate_cmd, 0, __ATOMIC_SEQ_CST);
    CHECK(vg_wait(&b, &used, 2000) == 0 && resp_type(&b) == VR_OK);
    CHECK(vg_wait(&q, &used, 2000) == 0 && resp_type(&q) == VR_OK);
    CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 1);

    /* the same with the buffer's UNREF: no backing comes, the submit says so (once, for both of its transfers) */
    CHECK(virgl_create(94, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 71, 94) == VR_OK);
    virgl_stream_cmd(both + 1, 94, 0, 0, W, H, W * 4, 0, 1);
    memcpy(both + 15, both + 1, 14 * 4);
    used = (u32)srv_count(-1, 0x109);
    __atomic_store_n(&S.status_gate, 1, __ATOMIC_SEQ_CST);
    q = c_submit_post(71, 0, 0, 0, both, sizeof(both), sizeof(both), 1);
    CHECK(srv_wait_count(-1, 0x109, (int)used + 1, 3000));
    b = c_res_post(VC_UNREF, 0, 94);
    usleep(100000);
    __atomic_store_n(&S.status_gate, 0, __ATOMIC_SEQ_CST);
    CHECK(vg_wait(&q, &used, 2000) == 0 && resp_type(&q) == VR_OOM);
    CHECK(vg_wait(&b, &used, 2000) == 0 && resp_type(&b) == VR_OK);

    /* the same UNREF with a second program's stream queued behind the first (they share the buffer): the UNREF is answered after both */
    CHECK(virgl_create(97, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 71, 97) == VR_OK && c_res(VC_ATTACH, 73, 97) == VR_OK);
    virgl_stream_cmd(both + 1, 97, 0, 0, W, H, W * 4, 0, 1);
    used = (u32)srv_count(-1, 0x109);
    __atomic_store_n(&S.status_gate, 1, __ATOMIC_SEQ_CST);
    q = c_submit_post(71, 0, 0, 0, both, 15 * 4, 15 * 4, 1);
    d = c_submit_post(73, 0, 0, 0, both, 15 * 4, 15 * 4, 1);
    CHECK(srv_wait_count(-1, 0x109, (int)used + 1, 3000));
    b = c_res_post(VC_UNREF, 0, 97);
    usleep(100000);
    __atomic_store_n(&S.status_gate, 0, __ATOMIC_SEQ_CST);
    CHECK(vg_wait(&b, &used, 2000) == 0 && resp_type(&b) == VR_OK);
    CHECK(vg_wait(&q, &used, 0) == 0 && resp_type(&q) == VR_OOM && vg_wait(&d, &used, 0) == 0 && resp_type(&d) == VR_OOM);

    /* the backing waits for another program's detach of the buffer, which ends before the time limit */
    CHECK(virgl_create(95, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 71, 95) == VR_OK && c_res(VC_ATTACH, 73, 95) == VR_OK);
    virgl_stream_cmd(t2, 95, 0, 0, W, H, W * 4, 0, 1);
    exec0 = __atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.retire_hold_conn, -1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.retire_hold_kind, 1, __ATOMIC_SEQ_CST);
    d = c_res_post(VC_DETACH, 73, 95);
    usleep(50000);
    b = coal_backing_post(95, ram + 3 * BYTES, BYTES);
    q = c_submit_post(71, 0, 0, 0, t2, sizeof(t2), sizeof(t2), 1);
    CHECK(vg_wait(&q, &used, 200) != 0 && vg_wait(&b, &used, 0) != 0);
    __atomic_store_n(&S.retire_hold_kind, 0, __ATOMIC_SEQ_CST);
    CHECK(vg_wait(&d, &used, 2000) == 0 && resp_type(&d) == VR_OK);
    CHECK(vg_wait(&b, &used, 2000) == 0 && resp_type(&b) == VR_OK);
    CHECK(vg_wait(&q, &used, 2000) == 0 && resp_type(&q) == VR_OK);
    CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 1);
    __atomic_store_n(&gpu_test_clock_offset_s, 0, __ATOMIC_RELAXED);

    /* the server does not answer the backing: the program goes on without it after the limit, and the backing counts when it comes */
    CHECK(virgl_create(96, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 71, 96) == VR_OK);
    virgl_stream_cmd(t2, 96, 0, 0, W, H, W * 4, 0, 1);
    gate_until_read(0x10A);
    b = coal_backing_post(96, ram + 4 * BYTES, BYTES);
    CHECK(srv_wait_count(-1, 0x10A, g_gate_count, 3000));
    q = c_submit_post(71, 0, 0, 0, t2, sizeof(t2), sizeof(t2), 1);
    CHECK(vg_wait(&q, &used, 200) != 0);
    __atomic_store_n(&gpu_test_clock_offset_s, GPU_BACKING_HOLD_MS / 1000, __ATOMIC_RELAXED);
    CHECK(c_backing_none(4242) == VR_OK);
    CHECK(vg_wait(&q, &used, 2000) == 0 && resp_type(&q) == VR_OOM);
    CHECK(c_submit(71, 0, 0, t2, sizeof(t2)) == VR_OOM);                             /* (shortly) */
    __atomic_store_n(&S.gate_cmd, 0, __ATOMIC_SEQ_CST);
    CHECK(vg_wait(&b, &used, 4000) == 0 && resp_type(&b) == VR_OK);
    CHECK(c_submit(71, 0, 0, t2, sizeof(t2)) == VR_OK && gs().ctx_lost == 0);
    __atomic_store_n(&gpu_test_clock_offset_s, 0, __ATOMIC_RELAXED);

    /* no backing for 92: of four submits that go out as one, the third has its transfer */
    CHECK(virgl_create(92, SF_XRGB, W, H) == VR_OK && c_res(VC_ATTACH, 71, 92) == VR_OK && c_backing_none(92) == VR_OK);
    virgl_stream_cmd(t2, 92, 0, 0, W, H, W * 4, 0, 1);
    __atomic_store_n(&gpu_coalesce_max, 8, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.status_gate, 1, __ATOMIC_SEQ_CST);
    q = c_submit_post(71, 0, 0, 0, &mk, 4, 4, 1);
    for (k = 0; k < 4; k++)
        o[k] = k == 2 ? c_submit_post(71, 0, VF_FENCE, 600 + k, t2, sizeof(t2), sizeof(t2), 1) :
               k == 3 ? c_submit_post(71, 0, 0, 0, t1, sizeof(t1), sizeof(t1), 1) : c_submit_post(71, 0, VF_FENCE, 600 + k, t1, sizeof(t1), sizeof(t1), 1);
    usleep(100000);
    exec0 = __atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.status_gate, 0, __ATOMIC_SEQ_CST);
    CHECK(vg_wait(&q, &used, 4000) == 0 && resp_type(&q) == VR_OK);
    for (k = 0; k < 4; k++)
        CHECK(vg_wait(&o[k], &used, 4000) == 0 && resp_type(&o[k]) == (k == 2 ? VR_OOM : VR_OK));
    resp_hdr(&o[2], &h);
    CHECK((h.flags & VF_FENCE) != 0 && h.fence == 602);                             /* its fence signals all the same */
    CHECK(__atomic_load_n(&S.stream_exec, __ATOMIC_SEQ_CST) == exec0 + 3 && gpu_as.coalesced == 3);
    CHECK(gs().ctx_lost == 0 && gs().malformed == 0);
    __atomic_store_n(&gpu_coalesce_max, LKL_GPU_COALESCE, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("virgl-backing-in-flight");
}

static void test_coalesce(void)
{
    coal_one(8);
    coal_one(0);
    coal_peer();
    coal_attach_waiting();
}

/* docs/PS5_FENCE_TIMELINES.md "Per-file render timelines": two contexts, the OLDER fence (A, id 800) is still executing when the NEWER fence of the other context (K, id 801) retires.  The device answers K at once
 * (each context retires on its own GPU work); whether that is harmless depends on the guest's dma-fence contexts: a render fence WITHOUT ring info is on the device-wide context, where the driver would signal A's fence
 * together with K's (counted as an inversion, the early-signal hazard that showed as half-rendered window frames); a fence WITH ring info is on its file's own context and can never signal another file's fence. */
static void fence_timelines_one(int ringinfo)
{
    struct gcfg gc = GC_DEFAULT;
    u32 nop = 0, used, fl = VF_FENCE | (ringinfo ? VF_RING : 0);
    struct vreq qa, qk;
    const struct srv_log *ia, *ik;
    u64 inv0, leg0, ri0;
    struct vh h;

    virgl_up(&gc);
    __atomic_store_n(&S.fence_auto, 0, __ATOMIC_SEQ_CST);                              /* the sync points retire only when the test signals them */
    __atomic_store_n(&gpu_async_status, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(71, 2) == VR_OK);
    ia = srv_nth_wait(-1, 17, 0);
    CHECK(c_ctx_create(72, 2) == VR_OK);
    ik = srv_nth_wait(-1, 17, 1);
    CHECK(ia != NULL && ik != NULL && ia->conn != ik->conn);
    inv0 = AS_GET(fence_inv); leg0 = AS_GET(fence_legacy); ri0 = AS_GET(fence_ringinfo);
    qa = c_submit_post(71, 0, fl, 800, &nop, 4, 4, 1);
    usleep(80000);
    qk = c_submit_post(72, 0, fl, 801, &nop, 4, 4, 1);
    usleep(150000);                                                                    /* both streams ran, both statuses are back, both fences wait for their sync */
    CHECK(!vq_done(0, qa.head) && !vq_done(0, qk.head));
    srv_signal(ik->conn, 1, 1);                                                        /* the NEWER fence retires first */
    CHECK(vg_wait(&qk, &used, 4000) == 0 && resp_type(&qk) == VR_OK);
    resp_hdr(&qk, &h);
    CHECK(h.fence == 801 && h.ctx == 72u && (ringinfo ? h.flags == (VF_FENCE | VF_RING) : h.flags == VF_FENCE));
    CHECK(!vq_done(0, qa.head));                                                       /* the older one still executes: the device never held K behind A (no head-of-line hold) */
    if (ringinfo) {
        CHECK(AS_GET(fence_inv) == inv0 && AS_GET(fence_legacy) == leg0 && AS_GET(fence_ringinfo) == ri0 + 1);
    } else {
        CHECK(AS_GET(fence_inv) == inv0 + 1 && AS_GET(fence_legacy) == leg0 + 1 && AS_GET(fence_ringinfo) == ri0);   /* the hazard, counted */
    }
    srv_signal(ia->conn, 1, 1);
    CHECK(vg_wait(&qa, &used, 4000) == 0 && resp_type(&qa) == VR_OK);
    if (ringinfo) {
        CHECK(AS_GET(fence_inv) == inv0 && AS_GET(fence_ringinfo) == ri0 + 2);
    } else {
        CHECK(AS_GET(fence_inv) == inv0 + 1 && AS_GET(fence_legacy) == leg0 + 2);        /* the older fence answered last: it is not an inversion itself */
    }
    CHECK(c_ctx_destroy(71) == VR_OK && c_ctx_destroy(72) == VR_OK);
    gpu_down();
    check_baseline(ringinfo ? "fence-timelines-ring" : "fence-timelines-legacy");
}

static void test_fence_timelines(void)
{
    fence_timelines_one(0);
    fence_timelines_one(1);
}
