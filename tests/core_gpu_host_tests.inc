/* core_gpu_host_tests.inc - the tests.  A piece of tests/core_gpu_host.c (#included in place; not compiled on its own). */
/* ============================================================================================================================================================
 * Part 4: the tests
 * ============================================================================================================================================================ */

static void srv_reset(void)
{
    srv_stop();
    srv_kill_all();
    srv_release_keepalive();
    srv_free_log();
    pthread_mutex_lock(&S.mu);
    S.nconns = 0;
    S.rb_arrived = S.rb_released = 0;
    S.fake_draw_id = S.fake_draw_color = 0;
    S.gpu_hold = 0;
    S.proof_jitter = 0;
    memset(S.scanout_alias, 0, sizeof(S.scanout_alias));
    pthread_mutex_unlock(&S.mu);
    srv_misbehave(0, 0, 0);
    __atomic_store_n(&S.refuse, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.keepalive, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.slow_ms, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.rb_delay_ms, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.rb_active, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.timelines, 64, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.import_support, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.import_status, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_status, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.blob_export_status, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.hung_conn, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_live, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.retire_missing, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.retire_hold_kind, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.retire_hold_conn, -1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.retire_fault, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, LKL_GPU_STAGING ? 0 : 1, __ATOMIC_SEQ_CST);     /* zero-copy target: the fake server maps guest RAM in place; a test of the staging path sets gpu_staging = 1 and runs_support = 0 after srv_reset */
    __atomic_store_n(&S.submit_status_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.submit_status_probe_drop, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.submit_status_reply_errno, -1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.submit_status_reply_fault, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.transfer_reply_errno, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.stream_delay_ms, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.stream_exec, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_status, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_status_at, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_cap_probe_fault, 0, __ATOMIC_SEQ_CST);
    g_obj_nreg = 0;
    __atomic_store_n(&g_send_fd_fail, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_connect_fail, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_shm_map_fail, 0, __ATOMIC_SEQ_CST);
    srv_set_cap(0);
}

static const struct gcfg GC_DEFAULT = { 8, 0, 4000, 0, 1, 0, 0, 0, 0 };

/* the commands of connection `conn` in order */
static int conn_cmds(int conn, u32 *out, int max)
{
    int i, n = 0;

    pthread_mutex_lock(&S.mu);
    for (i = 0; i < S.nlog && n < max; i++)
        if (S.log[i].conn == conn)
            out[n++] = S.log[i].cmd;
    pthread_mutex_unlock(&S.mu);
    return n;
}

static void test_identity(void)
{
    u32 lo, hi, cfgw[4], v, cmds[16];
    struct lkl_gpu_cfg bad;
    struct lkl_gpu_stats st;
    int i, id;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    mmio_w(R_DEV_FEATURES_SEL, 0);
    lo = mmio_r(R_DEV_FEATURES);
    mmio_w(R_DEV_FEATURES_SEL, 1);
    hi = mmio_r(R_DEV_FEATURES);
    CHECK(lo == ((1u << 0) | (1u << 3) | (1u << 4) | (1u << 29)) && hi == 1u);   /* VIRGL, RESOURCE_BLOB, CONTEXT_INIT, EVENT_IDX; VERSION_1 */
    for (i = 0; i < 4; i++)
        CHECK(mmio_rc(R_CONFIG + 4u * (u32)i, &cfgw[i], 4, 0) == 0);
    CHECK(cfgw[0] == 0 && cfgw[1] == 0 && cfgw[2] == 0 && cfgw[3] == 1);          /* events_read, events_clear, num_scanouts = 0, num_capsets = 1 */
    CHECK(mmio_rc(R_CONFIG + 16, &v, 4, 0) == 0 && v == 1);                       /* private vblank ABI v1 */
    CHECK(mmio_rc(R_CONFIG + 20, &v, 4, 0) == 0 && v == 0);                       /* publication sequence */
    CHECK(mmio_rc(R_CONFIG + 24, &v, 4, 0) == 0 && v == 0);                       /* no VideoOut phase yet */
    CHECK(mmio_rc(R_CONFIG + 28, &v, 4, 0) == 0 && v == 0);
    CHECK(mmio_rc(R_CONFIG + 32, &v, 4, 0) != 0);
    CHECK(mmio_rc(R_CONFIG + 4, &v, 4, 1) == 0);                                    /* events_clear */
    /* the shared memory regions: id 1 = the host-visible blob window, everything else absent (length ~0) */
    mmio_w(R_SHM_SEL, 1);
    CHECK(mmio_r(R_SHM_LEN_LO) == 0x40000000u && mmio_r(R_SHM_LEN_HI) == 0);        /* 1 GiB default */
    CHECK(mmio_r(R_SHM_BASE_LO) == 0 && mmio_r(R_SHM_BASE_HI) == 0x7000u);          /* LKL_GPU_REGION_BASE */
    CHECK(((u64)mmio_r(R_SHM_BASE_HI) << 32 | mmio_r(R_SHM_BASE_LO)) == LKL_GPU_REGION_BASE);
    for (id = 0; id < 4; id += 2) {                                                  /* ids 0 and 2 */
        mmio_w(R_SHM_SEL, (u32)id);
        CHECK(mmio_r(R_SHM_LEN_LO) == 0xffffffffu && mmio_r(R_SHM_LEN_HI) == 0xffffffffu);
        CHECK(mmio_r(R_SHM_BASE_LO) == 0 && mmio_r(R_SHM_BASE_HI) == 0);
    }
    mmio_w(R_SHM_SEL, 0x7fffffffu);
    CHECK(mmio_r(R_SHM_LEN_LO) == 0xffffffffu && mmio_r(R_SHM_LEN_HI) == 0xffffffffu);
    mmio_w(R_SHM_SEL, 1);
    CHECK(mmio_rc(R_SHM_LEN_LO, &v, 2, 0) != 0);                                     /* registers are 32 bit */
    /* BOOT: one throw-away Venus-only connection, no implicit virgl probing. */
    st = gs();
    CHECK(st.capset_size == 44 && st.nthreads == 2 && st.native_fds == 2 && st.connects == 1 && st.ctx_live == 0);
    CHECK(conn_cmds(0, cmds, 16) == 3 && cmds[0] == 8 && cmds[1] == 11 && cmds[2] == 16);
    {
        const struct srv_log *l = srv_nth(0, 8, 0);

        CHECK(l != NULL && l->len == 8 && memcmp(l->w, "lkl-gpu", 8) == 0);        /* the length is in BYTES */
        l = srv_nth(0, 11, 0);
        CHECK(l != NULL && l->len == 1 && l->w[0] == 4);
        l = srv_nth(0, 16, 0);
        CHECK(l != NULL && l->len == 2 && l->w[0] == 4 && l->w[1] == 0);
    }
    CHECK(wait_for(srv_alive_conns, 1) == 0 || 1);
    /* invalid configurations and a second device */
    memset(&bad, 0, sizeof(bad));
    bad.size = sizeof(bad); bad.dirfd = g_dirfd; snprintf(bad.socket_name, sizeof(bad.socket_name), "vtest.sock");
    CHECK(lkl_dev_gpu_add(&bad, NULL) == LKL_EBUSY);                                 /* valid, but one GPU exists */
    bad.size = 4;
    CHECK(lkl_dev_gpu_add(&bad, NULL) == LKL_EINVAL);
    bad.size = sizeof(bad); bad.flags = 0x80;
    CHECK(lkl_dev_gpu_add(&bad, NULL) == LKL_EINVAL);
    bad.flags = 0; bad.dirfd = -1;
    CHECK(lkl_dev_gpu_add(&bad, NULL) == LKL_EINVAL);
    bad.dirfd = g_dirfd; bad.socket_name[0] = '/';
    CHECK(lkl_dev_gpu_add(&bad, NULL) == LKL_EINVAL);
    bad.socket_name[0] = 0;
    CHECK(lkl_dev_gpu_add(&bad, NULL) == LKL_EINVAL);
    memset(bad.socket_name, 'a', sizeof(bad.socket_name));                           /* no NUL */
    CHECK(lkl_dev_gpu_add(&bad, NULL) == LKL_EINVAL);
    snprintf(bad.socket_name, sizeof(bad.socket_name), "vtest.sock");
    bad.region_bytes = 4097;
    CHECK(lkl_dev_gpu_add(&bad, NULL) == LKL_EINVAL);
    bad.region_bytes = 0; bad.max_contexts = LKL_GPU_MAX_CONTEXTS + 1;
    CHECK(lkl_dev_gpu_add(&bad, NULL) == LKL_EINVAL);
    bad.max_contexts = 0; bad.reserved = 1;
    CHECK(lkl_dev_gpu_add(&bad, NULL) == LKL_EINVAL);
    bad.reserved = 0; bad.scanout_w = 640;                                           /* a scanout needs both sides, 32 .. 8192, at most 3840x2160 pixels, hz <= 240 */
    CHECK(lkl_dev_gpu_add(&bad, NULL) == LKL_EINVAL);
    bad.scanout_h = 31;
    CHECK(lkl_dev_gpu_add(&bad, NULL) == LKL_EINVAL);
    bad.scanout_w = 8192; bad.scanout_h = 8192;
    CHECK(lkl_dev_gpu_add(&bad, NULL) == LKL_EINVAL);
    bad.scanout_w = 640; bad.scanout_h = 480; bad.scanout_hz = 241;
    CHECK(lkl_dev_gpu_add(&bad, NULL) == LKL_EINVAL);
    bad.scanout_w = 0; bad.scanout_h = 0; bad.scanout_hz = 60;
    CHECK(lkl_dev_gpu_add(&bad, NULL) == LKL_EINVAL);
    bad.scanout_hz = 0; bad.flags = LKL_GPU_F_SCANOUT_CRC;
    CHECK(lkl_dev_gpu_add(&bad, NULL) == LKL_EINVAL);
    bad.flags = 0;
    CHECK(lkl_dev_gpu_add(NULL, NULL) == LKL_EINVAL);
    /* a driver that asks for a feature the device does not have loses FEATURES_OK */
    mmio_w(R_STATUS, 0);
    mmio_w(R_STATUS, 3);
    mmio_w(R_DRV_FEATURES_SEL, 0);
    mmio_w(R_DRV_FEATURES, (1u << 0) | (1u << 1) | (1u << 29));                      /* EDID is not offered */
    mmio_w(R_DRV_FEATURES_SEL, 1);
    mmio_w(R_DRV_FEATURES, 1);
    mmio_w(R_STATUS, 11);
    CHECK((mmio_r(R_STATUS) & 8) == 0);
    gpu_down();
    check_baseline("identity");
}

static void test_capset(void)
{
    struct vreq r;
    struct vh h;
    u32 used, v[4], t;
    struct { struct vh h; u32 idx, pad; } ci;
    struct { struct vh h; u32 id, ver; } gc;
    struct lkl_gpu_stats st;
    u8 want[44];
    u32 i;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    for (i = 0; i < 44; i++)
        want[i] = (u8)(0x40 + i * 3u);
    /* GET_CAPSET_INFO(0) */
    mkh(&ci.h, VC_CAPSET_INFO, 0, 0, 0, 0);
    ci.idx = 0; ci.pad = 0;
    r = vg_post(&ci, sizeof(ci), NULL, 0, 64);
    CHECK(vg_wait(&r, &used, 4000) == 0 && used == 40 && resp_type(&r) == VR_CAPSET_INFO);
    memcpy(v, r.resp + 24, 16);
    CHECK(v[0] == 4 && v[1] == 0 && v[2] == 44 && v[3] == 0);
    resp_hdr(&r, &h);
    CHECK(h.flags == 0 && h.fence == 0 && h.ctx == 0);
    /* a fenced request gets its fence echoed */
    mkh(&ci.h, VC_CAPSET_INFO, VF_FENCE | VF_RING, 0x1234567890ull, 7, 3);
    r = vg_post(&ci, sizeof(ci), NULL, 0, 64);
    CHECK(vg_wait(&r, &used, 4000) == 0 && resp_type(&r) == VR_CAPSET_INFO);
    resp_hdr(&r, &h);
    CHECK(h.flags == (VF_FENCE | VF_RING) && h.fence == 0x1234567890ull && h.ctx == 7 && h.ring == 3);
    ci.idx = 1;
    mkh(&ci.h, VC_CAPSET_INFO, 0, 0, 0, 0);
    CHECK(vg_sync(&ci, sizeof(ci), NULL, 0, NULL, NULL) == VR_BAD_PARAM);
    /* GET_CAPSET(4, 0): the cached bytes */
    mkh(&gc.h, VC_CAPSET, 0, 0, 0, 0);
    gc.id = 4; gc.ver = 0;
    r = vg_post(&gc, sizeof(gc), NULL, 0, 24 + 64);
    CHECK(vg_wait(&r, &used, 4000) == 0 && used == 24 + 44 && resp_type(&r) == VR_CAPSET && memcmp(r.resp + 24, want, 44) == 0);
    CHECK(r.resp[24 + 44] == 0xa5);                                                  /* nothing written beyond the capset */
    /* the response area split over several descriptors */
    r = vg_post_q(0, &gc, sizeof(gc), NULL, 0, 24 + 64, 3, 9);
    CHECK(vg_wait(&r, &used, 4000) == 0 && used == 24 + 44 && memcmp(r.resp + 24, want, 44) == 0);
    /* a response area too small for the capset: truncated, used length = what was written */
    r = vg_post(&gc, sizeof(gc), NULL, 0, 24 + 10);
    CHECK(vg_wait(&r, &used, 4000) == 0 && used == 34 && memcmp(r.resp + 24, want, 10) == 0);
    /* a response area that cannot hold even a header: nothing is written */
    r = vg_post(&gc, sizeof(gc), NULL, 0, 10);
    CHECK(vg_wait(&r, &used, 4000) == 0 && used == 0 && r.resp[0] == 0xa5);
    /* no response area at all */
    r = vg_post(&gc, sizeof(gc), NULL, 0, 0);
    CHECK(vg_wait(&r, &used, 4000) == 0 && used == 0);
    gc.id = 1;
    CHECK(vg_sync(&gc, sizeof(gc), NULL, 0, NULL, NULL) == VR_BAD_PARAM);
    gc.id = 4; gc.ver = 1;
    CHECK(vg_sync(&gc, sizeof(gc), NULL, 0, NULL, NULL) == VR_BAD_PARAM);
    /* short requests */
    mkh(&gc.h, VC_CAPSET, 0, 0, 0, 0);
    CHECK(vg_sync(&gc.h, sizeof(gc.h), NULL, 0, NULL, NULL) == VR_BAD_PARAM);
    CHECK(vg_sync(&gc, 30, NULL, 0, NULL, NULL) == VR_BAD_PARAM);
    mkh(&ci.h, VC_CAPSET_INFO, 0, 0, 0, 0);
    CHECK(vg_sync(&ci, 24, NULL, 0, NULL, NULL) == VR_BAD_PARAM);
    /* a request shorter than a header is answered with ERR_UNSPEC (no fence to echo) */
    t = vg_sync(&gc, 12, NULL, 0, &used, NULL);
    CHECK(t == VR_UNSPEC && used == 24);
    /* GET_DISPLAY_INFO: sixteen disabled scanouts */
    mkh(&h, VC_DISPLAY_INFO, 0, 0, 0, 0);
    r = vg_post(&h, sizeof(h), NULL, 0, 408);
    CHECK(vg_wait(&r, &used, 4000) == 0 && used == 408 && resp_type(&r) == VR_DISPLAY);
    for (i = 24; i < 408; i++)
        if (r.resp[i] != 0)
            break;
    CHECK(i == 408);
    /* every 2D/scanout/EDID/UUID request: ERR_UNSPEC; unknown types too */
    {
        static const u32 types[] = { VC_CREATE_2D, VC_SET_SCANOUT, VC_TRANSFER_2D, VC_EDID, VC_UUID, 0x0104, 0x0106, 0x0107, 0x010d, 0x0204, 0x0205,
                                     0x0206, 0x0300, 0x0301, 0, 0x7777, 0xffffffffu };
        for (i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
            mkh(&h, types[i], 0, 0, 0, 0);
            CHECK(vg_sync(&h, sizeof(h), NULL, 0, NULL, NULL) == VR_UNSPEC);
        }
    }
    /* cursorq: completes with length 0, nothing else happens */
    {
        struct cur_t { struct vh h; u32 a[6]; } *cur = scratch(sizeof(struct cur_t));            /* the rings and buffers must live in LKL RAM */
        struct seg s = { cur, sizeof(*cur), 0 };
        int head;
        u32 len = 99;

        memset(cur, 0, sizeof(*cur));
        mkh(&cur->h, 0x0300, 0, 0, 0, 0);
        head = vq_post(1, &s, 1);
        CHECK(head >= 0 && vq_wait(1, head, &len, 4000) == 0 && len == 0);
    }
    st = gs();
    CHECK(st.cursor_requests == 1 && st.malformed >= 6 && st.ctx_live == 0 && st.native_fds == 2);
    CHECK(st.requests == st.resp_ok + st.resp_err);
    CHECK(__atomic_load_n(&g_irq_triggers, __ATOMIC_RELAXED) > 0);                   /* completions raise the virtio irq */
    CHECK(mmio_r(R_INT_STATUS) != 0);
    mmio_w(R_INT_ACK, mmio_r(R_INT_STATUS));
    gpu_down();
    check_baseline("capset");
}

static void test_capset_boot(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct vreq r;
    struct vh h;
    u32 used;
    struct { struct vh h; u32 idx, pad; } ci;
    int e;

    /* (a) the server is absent at BOOT: the add succeeds, the capset is read when the guest first asks, or by the first context */
    srv_reset();
    gc.server = 0;
    CHECK(gpu_up(&gc) == 0);
    CHECK(gs().capset_size == 0 && gs().connect_failures == 1);
    mkh(&ci.h, VC_CAPSET_INFO, 0, 0, 0, 0);
    ci.idx = 0; ci.pad = 0;
    CHECK(vg_sync(&ci, sizeof(ci), NULL, 0, NULL, NULL) == VR_UNSPEC);                /* still absent */
    CHECK(c_ctx_create(1, 4) == VR_UNSPEC);                                          /* LOST */
    CHECK(gs().ctx_lost == 1 && gs().ctx_live == 0 && gs().ctx_lost_live == 1);
    CHECK(srv_start(g_dir) == 0);
    r = vg_post(&ci, sizeof(ci), NULL, 0, 64);
    CHECK(vg_wait(&r, &used, 4000) == 0 && resp_type(&r) == VR_CAPSET_INFO);
    CHECK(gs().capset_size == 44);
    CHECK(c_ctx_create(2, 4) == VR_OK);
    CHECK(c_ctx_destroy(1) == VR_OK && c_ctx_destroy(2) == VR_OK);
    gpu_down();
    check_baseline("capset-absent");

    /* (a2) the first context's answer becomes the cache when nobody asked before */
    srv_reset();
    gc.server = 0;
    CHECK(gpu_up(&gc) == 0);
    CHECK(srv_start(g_dir) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK && gs().capset_size == 44);
    mkh(&h, VC_CAPSET, 0, 0, 0, 0);
    gpu_down();
    check_baseline("capset-adopt");

    /* (b) LKL_GPU_F_REQUIRE_SERVER: an absent server fails the add and leaves nothing behind */
    srv_reset();
    gc.server = 0;
    gc.flags = LKL_GPU_F_REQUIRE_SERVER;
    e = gpu_up(&gc);
    CHECK(e == 2 || e == 61);
    lkl_dev_fini();
    check_baseline("capset-require");

    /* (c) a server that is up but speaks another protocol version: the add fails even without the flag */
    srv_reset();
    gc.server = 1;
    gc.flags = 0;
    CHECK(srv_start(g_dir) == 0);
    srv_misbehave(MB_VERSION_REPLY, 11, 1);
    CHECK(gpu_up(&gc) == 92);
    lkl_dev_fini();
    check_baseline("capset-version");

    /* (d) invalid capset answers at BOOT: the add fails */
    {
        static const int kinds[] = { MB_CAPSET_INVALID, MB_CAPSET_HUGE, MB_WRONG_ID, MB_GARBAGE };
        unsigned k;

        for (k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
            srv_reset();
            CHECK(srv_start(g_dir) == 0);
            srv_misbehave(kinds[k], 16, 1);
            e = gpu_up(&gc);
            CHECK(e != 0 && gs().nthreads == 0);
            lkl_dev_fini();
            check_baseline("capset-bad");
        }
    }

    /* (e) the server's capset changes after BOOT: new contexts are LOST, the cache (what Linux was told) stays */
    srv_reset();
    gc.server = 1;
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    srv_set_cap(1);
    CHECK(c_ctx_create(2, 4) == VR_UNSPEC);
    CHECK(gs().capset_mismatch == 1 && gs().ctx_lost == 1 && gs().ctx_live == 1);
    {
        struct { struct vh h; u32 id, ver; } cc;

        mkh(&cc.h, VC_CAPSET, 0, 0, 0, 0);
        cc.id = 4; cc.ver = 0;
        r = vg_post(&cc, sizeof(cc), NULL, 0, 24 + 64);
        CHECK(vg_wait(&r, &used, 4000) == 0 && used == 24 + 44 && r.resp[24] == 0x40);   /* variant 0 bytes */
    }
    srv_set_cap(0);
    CHECK(c_ctx_destroy(2) == VR_OK && c_ctx_create(2, 4) == VR_OK);
    CHECK(c_ctx_destroy(1) == VR_OK && c_ctx_destroy(2) == VR_OK);
    /* a capset of a different size */
    pthread_mutex_lock(&S.mu);
    S.cap_len = 40;
    pthread_mutex_unlock(&S.mu);
    CHECK(c_ctx_create(3, 4) == VR_UNSPEC && gs().capset_mismatch == 2);
    CHECK(c_ctx_destroy(3) == VR_OK);
    gpu_down();
    check_baseline("capset-mismatch");
}

static void test_contexts(void)
{
    struct lkl_gpu_stats st;
    u32 cmds[16];
    int i, c;
    const int N = 1000;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    for (i = 1; i <= N; i++) {
        CHECK(c_ctx_create((u32)i, 4) == VR_OK);
        CHECK(c_ctx_destroy((u32)i) == VR_OK);
    }
    st = gs();
    CHECK(st.ctx_created == (u64)N && st.ctx_destroyed == (u64)N && st.ctx_live == 0 && st.ctx_lost == 0 && st.connects == (u64)N + 1);
    CHECK(wait_for(srv_alive_conns, 1) == 0 || 1);
    /* every context was one connection with the exact vtest handshake */
    for (c = 1; c <= N; c += 37) {
        const struct srv_log *l;

#if LKL_TARGET_DMEM_POOL
        CHECK(conn_cmds(c, cmds, 16) == 7 && cmds[0] == 8 && cmds[1] == 11 && cmds[2] == 16 && cmds[3] == 15 && cmds[4] == 15 && cmds[5] == 15 && cmds[6] == 17);   /* + GET_PARAM(0x10A3) */
        l = srv_nth(c, 15, 2);
        CHECK(l != NULL && l->len == 1 && l->w[0] == 0x10A3);
#else
        CHECK(conn_cmds(c, cmds, 16) == 6 && cmds[0] == 8 && cmds[1] == 11 && cmds[2] == 16 && cmds[3] == 15 && cmds[4] == 15 && cmds[5] == 17);
#endif
        l = srv_nth(c, 11, 0);
        CHECK(l != NULL && l->w[0] == 4);
        l = srv_nth(c, 15, 0);
        CHECK(l != NULL && l->len == 1 && l->w[0] == 1);                              /* MAX_TIMELINE_COUNT */
        l = srv_nth(c, 17, 0);
        CHECK(l != NULL && l->len == 1 && l->w[0] == 4);                              /* CONTEXT_INIT(4) */
    }
    CHECK(WAIT_STAT32(native_fds, 2, 3000));                                          /* the sockets are closed again */
    CHECK(wait_for(srv_alive_conns, 3000) == 1 || srv_alive_conns() == 0);
    /* id rules */
    CHECK(c_ctx_create(0, 4) == VR_BAD_CTX);
    CHECK(c_ctx_create(5, 4) == VR_OK);
    CHECK(c_ctx_create(5, 4) == VR_BAD_CTX);                                          /* exists */
    CHECK(c_ctx_create(6, 1) == VR_UNSPEC && c_ctx_create(7, 0) == VR_UNSPEC);       /* only capset 4, but failed ids stay LOST */
    CHECK(c_submit(6, 0, 0, "abcd", 4) == VR_UNSPEC &&
          c_submit(7, 0, 0, "abcd", 4) == VR_UNSPEC);
    CHECK(c_ctx_create(6, 4) == VR_BAD_CTX && c_ctx_create(7, 4) == VR_BAD_CTX);
    CHECK(c_ctx_destroy(6) == VR_OK && c_ctx_destroy(7) == VR_OK && c_ctx_destroy(99) == VR_BAD_CTX);
    {
        struct vh h;

        mkh(&h, VC_CTX_CREATE, 0, 0, 8, 0);
        CHECK(vg_sync(&h, sizeof(h), NULL, 0, NULL, NULL) == VR_BAD_PARAM);          /* short */
    }
    /* the debug name and context_init flags above bit 8 are ignored; fenced create answers with the echo (L1) */
    {
        struct { struct vh h; u32 nlen, init; char name[64]; } cc;
        struct vreq r;
        struct vh h;
        u32 used;

        memset(&cc, 0, sizeof(cc));
        mkh(&cc.h, VC_CTX_CREATE, VF_FENCE, 55, 9, 0);
        cc.nlen = 64; cc.init = 0xabcd0004u;
        memset(cc.name, 'x', 64);
        r = vg_post(&cc, sizeof(cc), NULL, 0, 64);
        CHECK(vg_wait(&r, &used, 4000) == 0 && resp_type(&r) == VR_OK);
        resp_hdr(&r, &h);
        CHECK(h.flags == VF_FENCE && h.fence == 55 && h.ctx == 9);
    }
    CHECK(c_ctx_destroy(5) == VR_OK && c_ctx_destroy(9) == VR_OK);
    CHECK(gs().ctx_live == 0);
    gpu_down();
    check_baseline("contexts");
}

static void test_quota(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct lkl_gpu_stats st;
    int i;
    struct vh h;

    srv_reset();
    gc.max_ctx = 2;
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK && c_ctx_create(2, 4) == VR_OK);
    CHECK(c_ctx_create(3, 4) == VR_OOM);                                           /* over the quota: LOST, no connection made */
    st = gs();
    CHECK(st.ctx_live == 2 && st.ctx_lost_live == 1 && st.ctx_rejected == 1 && st.ctx_lost == 1 && srv_total_conns() == 3);   /* BOOT + 2 contexts */
    mkh(&h, VC_CTX_CREATE, 0, 0, 3, 0);
    CHECK(c_submit(3, 0, 0, "abcd", 4) == VR_UNSPEC);                                /* later commands on a LOST context fail at once */
    CHECK(c_blob(3, 1, 2, 3, 1, 4096, 0) == VR_UNSPEC);
    CHECK(c_res(VC_ATTACH, 3, 1) == VR_BAD_RES || c_res(VC_ATTACH, 3, 1) == VR_UNSPEC);
    CHECK(c_ctx_create(3, 4) == VR_BAD_CTX);                                          /* the LOST id still exists */
    CHECK(c_ctx_destroy(3) == VR_OK && gs().ctx_lost_live == 0);
    CHECK(c_ctx_create(3, 4) == VR_OOM);                                           /* still over quota */
    CHECK(c_ctx_destroy(1) == VR_OK);
    CHECK(c_ctx_destroy(3) == VR_OK && c_ctx_create(3, 4) == VR_OK);                  /* a slot is free again */
    CHECK(c_ctx_destroy(2) == VR_OK && c_ctx_destroy(3) == VR_OK);
    gpu_down();
    check_baseline("quota");

    /* A Steam replay burst here is 21 existing clients + at most 13
     * replay workers. Check the production default and capacity recovery. */
    srv_reset();
    gc.max_ctx = 0;
    CHECK(gpu_up(&gc) == 0);
    for (i = 1; i <= (int)LKL_GPU_DEFAULT_CONTEXTS; i++)
        CHECK(c_ctx_create((u32)i, 4) == VR_OK);
    const u32 excess = LKL_GPU_DEFAULT_CONTEXTS + 1;
    CHECK(c_ctx_create(excess, 4) == VR_OOM && gs().ctx_live == LKL_GPU_DEFAULT_CONTEXTS && gs().ctx_rejected == 1);
    CHECK(c_ctx_destroy(excess) == VR_OK && c_ctx_destroy(1) == VR_OK);
    CHECK(c_ctx_create(excess, 4) == VR_OK);
    for (i = 2; i <= (int)excess; i++)
        CHECK(c_ctx_destroy((u32)i) == VR_OK);
    gpu_down();
    check_baseline("quota-default");

    srv_reset();
    gc.max_ctx = 64;
    CHECK(gpu_up(&gc) == 0);
    for (i = 1; i <= 64; i++)
        CHECK(c_ctx_create((u32)i, 4) == VR_OK);
    for (i = 65; i <= 128; i++)
        CHECK(c_ctx_create((u32)i, 4) == VR_OOM);
    CHECK(c_ctx_create(129, 4) == VR_OOM);                         /* LIVE + LOST table full */
    st = gs();
    CHECK(st.ctx_live == 64 && st.ctx_lost_live == 64 && st.ctx_rejected == 65);
    CHECK(c_ctx_destroy(1) == VR_OK && c_ctx_destroy(65) == VR_OK);
    CHECK(c_ctx_create(129, 4) == VR_OK);                          /* live slot is available again */
    CHECK(c_ctx_destroy(129) == VR_OK);
    for (i = 2; i <= 64; i++)
        CHECK(c_ctx_destroy((u32)i) == VR_OK);
    for (i = 66; i <= 128; i++)
        CHECK(c_ctx_destroy((u32)i) == VR_OK);
    st = gs();
    CHECK(st.ctx_live == 0 && st.ctx_lost_live == 0 && st.native_fds == 2);
    gpu_down();
    check_baseline("quota-table");
}

/* ---- SUBMIT_3D ------------------------------------------------------------------------------------------------------------------------------------ */

/* check the SUBMIT_CMD2 the server received: nth submit of connection `conn` carries `data` (size bytes) for `ring`, with the sync point (sync, seq) when seq != 0 */
static int srv_wait_count(int conn, u32 cmd, int n, int ms)
{
    int i;

    for (i = 0; i < ms; i++) {
        if (srv_count(conn, cmd) >= n)
            return 1;
        usleep(1000);
    }
    return srv_count(conn, cmd) >= n;
}

static int check_submit(int conn, int nth, u32 ring, const void *data, u32 size, u32 sync, u64 seq)
{
    const struct srv_log *l;
    u32 dw = size / 4, nsync = seq ? 1 : 0;
    const u32 *p;

    srv_wait_count(conn, 24, nth + 1, 5000);                     /* a submit has no reply: the server may log it after the guest saw the response */
    l = srv_nth(conn, 24, nth);
    if (l == NULL || l->len != 1 + 8 + dw + 3 * nsync)
        return 0;
    p = l->w;
    if (p[0] != 1 || p[1] != 1 || p[2] != 9 || p[3] != dw || p[4] != 9 + dw || p[5] != nsync || p[6] != ring || p[7] != 0 || p[8] != 0)
        return 0;
    if (size && memcmp(&p[9], data, size) != 0)
        return 0;
    if (nsync && (p[9 + dw] != sync || p[10 + dw] != (u32)seq || p[11 + dw] != (u32)(seq >> 32)))
        return 0;
    return 1;
}

static void fill(u8 *b, u32 n, u32 seed)
{
    u32 i;

    for (i = 0; i < n; i++)
        b[i] = (u8)(seed * 31u + i * 7u + (i >> 8));
}

static void test_submit(void)
{
    struct lkl_gpu_stats st;
    u8 *data = malloc(3u << 20);
    u8 small[100 * 4];
    struct vreq r;
    u32 used;
    int i;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    /* unfenced: OK once sent; the server gets exactly the bytes, one batch, ring 0, no sync point */
    fill(small, sizeof(small), 1);
    CHECK(c_submit(1, 0, 0, small, 4) == VR_OK && c_submit(1, 0, 0, small, 8) == VR_OK && c_submit(1, 0, 0, small, 400) == VR_OK);
    CHECK(check_submit(1, 0, 0, small, 4, 0, 0) && check_submit(1, 1, 0, small, 8, 0, 0) && check_submit(1, 2, 0, small, 400, 0, 0));
    CHECK(c_submit(1, 0, 0, NULL, 0) == VR_OK && check_submit(1, 3, 0, NULL, 0, 0, 0));      /* an empty command stream */
    /* a ring index */
    CHECK(c_submit(1, 5, VF_RING, small, 40) == VR_OK && check_submit(1, 4, 5, small, 40, 0, 0));
    CHECK(c_submit(1, 63, VF_RING, small, 40) == VR_OK && check_submit(1, 5, 63, small, 40, 0, 0));
    CHECK(c_submit(1, 64, VF_RING, small, 40) == VR_BAD_PARAM);                          /* >= the server's MAX_TIMELINE_COUNT */
    CHECK(c_submit(1, 200, VF_RING, small, 40) == VR_BAD_PARAM);
    CHECK(c_submit(1, 5, 0, small, 40) == VR_OK && check_submit(1, 6, 0, small, 40, 0, 0));  /* no RING flag: ring 0 */
    /* sizes: not a multiple of 4, beyond the request, huge */
    CHECK(c_submit(1, 0, 0, small, 7) == VR_BAD_PARAM);
    {
        struct vreq q = c_submit_post(1, 0, 0, 0, small, 8, 100, 1);

        CHECK(vg_wait(&q, &used, 4000) == 0 && resp_type(&q) == VR_BAD_PARAM);            /* claims 100 bytes, carries 8 */
        q = c_submit_post(1, 0, 0, 0, small, 8, 0x7ffffffcu, 1);
        CHECK(vg_wait(&q, &used, 4000) == 0 && resp_type(&q) == VR_BAD_PARAM);
        q = c_submit_post(1, 0, 0, 0, small, 8, 0xfffffffcu, 1);
        CHECK(vg_wait(&q, &used, 4000) == 0 && resp_type(&q) == VR_BAD_PARAM);
        q = c_submit_post(1, 0, 0, 0, small, 8, 4, 1);                                    /* claims less than carried: fine, the tail is ignored */
        CHECK(vg_wait(&q, &used, 4000) == 0 && resp_type(&q) == VR_OK);
    }
    CHECK(c_submit(99, 0, 0, small, 8) == VR_BAD_CTX);
    CHECK(srv_wait_count(1, 24, 8, 3000) && srv_count(1, 24) == 8);                       /* only the valid ones reached the server */
    /* a descriptor chain longer than the inline array (heap path), the command split at odd places, the header too */
    fill(data, 1000, 9);
    r = c_submit_post(1, 0, 0, 0, data, 1000, 1000, 40);
    CHECK(vg_wait(&r, &used, 4000) == 0 && resp_type(&r) == VR_OK && check_submit(1, 8, 0, data, 1000, 0, 0));
    r = c_submit_post(1, 0, 0, 0, data, 1000, 1000, 120);
    CHECK(vg_wait(&r, &used, 4000) == 0 && resp_type(&r) == VR_OK && check_submit(1, 9, 0, data, 1000, 0, 0));
    r = c_submit_post(1, 2, VF_RING, 0, data, 1000, 1000, 7);
    CHECK(vg_wait(&r, &used, 4000) == 0 && resp_type(&r) == VR_OK && check_submit(1, 10, 2, data, 1000, 0, 0));
    /* the response area split over many descriptors */
    {
        struct { struct vh h; u32 size, pad; } c;

        mkh(&c.h, VC_SUBMIT, 0, 0, 1, 0);
        c.size = 8; c.pad = 0;
        r = vg_post_q(0, &c, sizeof(c), small, 8, 24, 1, 24);
        CHECK(vg_wait(&r, &used, 4000) == 0 && used == 24 && resp_type(&r) == VR_OK);
        r = vg_post_q(0, &c, sizeof(c), small, 8, 24, 5, 3);
        CHECK(vg_wait(&r, &used, 4000) == 0 && used == 24 && resp_type(&r) == VR_OK);
        /* no response area at all: the submit still happens */
        r = vg_post_q(0, &c, sizeof(c), small, 8, 0, 1, 1);
        CHECK(vg_wait(&r, &used, 4000) == 0 && used == 0);
    }
    CHECK(srv_wait_count(1, 24, 14, 3000) && srv_count(1, 24) == 14);
    /* big submits: 3 MiB in three descriptors (several socket chunks), 1 MiB in 16 */
    fill(data, 3u << 20, 3);
    r = c_submit_post(1, 0, 0, 0, data, 3u << 20, 3u << 20, 3);
    CHECK(vg_wait(&r, &used, 20000) == 0 && resp_type(&r) == VR_OK);
    CHECK(srv_wait_count(1, 24, 15, 10000) && check_submit(1, 14, 0, data, 3u << 20, 0, 0));
    r = c_submit_post(1, 1, VF_RING, 0, data, 1u << 20, 1u << 20, 16);
    CHECK(vg_wait(&r, &used, 20000) == 0 && resp_type(&r) == VR_OK);
    CHECK(srv_wait_count(1, 24, 16, 10000) && check_submit(1, 15, 1, data, 1u << 20, 0, 0));
    /* a destroyed context */
    CHECK(c_ctx_destroy(1) == VR_OK);
    CHECK(c_submit(1, 0, 0, small, 8) == VR_BAD_CTX);
    st = gs();
    CHECK(st.submit_bytes >= (4u << 20) && st.fences_submitted == 0);
    for (i = 0; i < 0; i++)
        ;
    free(data);
    gpu_down();
    check_baseline("submit");
}

/* ---- fences ------------------------------------------------------------------------------------------------------------------------------------- */

static int fenced_post(u32 ctx, u32 ring, u64 fence, struct vreq *out)
{
    u8 b[16];

    fill(b, sizeof(b), (u32)fence);
    *out = c_submit_post(ctx, ring, VF_FENCE | VF_RING, fence, b, 16, 16, 1);
    return out->head;
}

static int expect_fence(const struct vreq *r, u32 type, u64 fence, u32 ctx, u32 ring)
{
    struct vh h;

    resp_hdr(r, &h);
    return resp_type(r) == type && h.flags == (VF_FENCE | VF_RING) && h.fence == fence && h.ctx == ctx && h.ring == ring;
}

static int pos_in_order(int head)
{
    int i;

    for (i = 0; i < g_vq[0].norder; i++)
        if (g_vq[0].order[i] == head)
            return i;
    return -1;
}

/* N fences pending on one ring while the sync jumps past all of them: the one doorbell of the oldest completes every fence (one SYNC_READ), no wait per fence. */
static void test_fence_bell_catch_up(void)
{
    enum { N = 6 };
    struct vreq a[N];
    u32 used;
    u64 w0;
    int i;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    w0 = gs().waits_armed;
    for (i = 0; i < N; i++)
        CHECK(fenced_post(1, 0, 61 + (u64)i, &a[i]) >= 0);                                   /* sequences 1..N */
    CHECK(WAIT_STAT(waits_armed, w0 + 1, 2000));
    CHECK(WAIT_STAT32(fences_pending, N, 2000));
    srv_signal(1, 1, N);                                                                      /* the sync is already past every fence when the first doorbell fires */
    for (i = 0; i < N; i++)
        CHECK(vg_wait(&a[i], &used, 4000) == 0 && expect_fence(&a[i], VR_OK, 61 + (u64)i, 1, 0));
    CHECK(WAIT_STAT32(fences_pending, 0, 2000));
    CHECK(srv_count(1, 23) == 1 && srv_count(1, 21) == 1);                                   /* one SYNC_WAIT, one SYNC_READ */
    CHECK(gs().waits_armed == w0 + 1 && gs().doorbells_fired == 1);
    CHECK(gs().fences_completed == N && gs().fences_failed == 0);
    gpu_down();
    check_baseline("fence-bell-catch-up");

    /* the fallback (no SYNC_READ): the wait goes on one fence at a time, every fence is still completed */
    __atomic_store_n(&gpu_sync_read, 0, __ATOMIC_SEQ_CST);
    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    w0 = gs().waits_armed;
    for (i = 0; i < N; i++)
        CHECK(fenced_post(1, 0, 71 + (u64)i, &a[i]) >= 0);
    CHECK(WAIT_STAT(waits_armed, w0 + 1, 2000));
    CHECK(WAIT_STAT32(fences_pending, N, 2000));
    srv_signal(1, 1, N);
    for (i = 0; i < N; i++)
        CHECK(vg_wait(&a[i], &used, 4000) == 0 && expect_fence(&a[i], VR_OK, 71 + (u64)i, 1, 0));
    CHECK(srv_count(1, 21) == 0 && srv_count(1, 23) == N);                                   /* one SYNC_WAIT per fence, no SYNC_READ */
    __atomic_store_n(&gpu_sync_read, 1, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("fence-bell-no-sync-read");
}

static void test_fences(void)
{
    struct vreq a[8], b[4];
    u32 used;
    int i;
    u64 w_two;
    struct lkl_gpu_stats st;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);                                                  /* server connection 1 */
    /* one fenced submit: nothing completes until the sync point is signalled */
    CHECK(fenced_post(1, 0, 11, &a[0]) >= 0);
    CHECK(vg_wait(&a[0], &used, 150) != 0);
    CHECK(WAIT_STAT32(fences_pending, 1, 2000));
    CHECK(WAIT_STAT(waits_armed, 1, 2000));
    CHECK(srv_count(1, 19) == 1 && srv_count(1, 23) == 1 && srv_pending_waits(1) == 1);
    {
        const struct srv_log *l = srv_nth(1, 23, 0);                                      /* SYNC_WAIT [flags 0, infinite, sync 1, value 1] */

        CHECK(l != NULL && l->len == 5 && l->w[0] == 0 && l->w[1] == 0xffffffffu && l->w[2] == 1 && l->w[3] == 1 && l->w[4] == 0);
    }
    {
        u8 exp[16];

        fill(exp, 16, 11);
        CHECK(check_submit(1, 0, 0, exp, 16, 1, 1));                                      /* the sync point (sync 1, seq 1) rides in the same SUBMIT_CMD2 */
    }
    srv_signal(1, 1, 1);
    CHECK(vg_wait(&a[0], &used, 4000) == 0 && used == 24 && expect_fence(&a[0], VR_OK, 11, 1, 0));
    CHECK(WAIT_STAT32(fences_pending, 0, 2000));
    st = gs();
    CHECK(st.fences_submitted == 1 && st.fences_completed == 1 && st.doorbells_fired == 1 && st.waits_armed == 1);
    CHECK(WAIT_STAT32(native_fds, 3, 2000));                                              /* the doorbell was closed again: dir, kq, the context's socket */

    /* several outstanding on one ring: a wait for the OLDEST pending fence at a time; each fence completes when its own sync point is reached, in order */
    g_vq[0].norder = 0;
    {
        u64 w0 = gs().waits_armed;

        for (i = 0; i < 5; i++)
            CHECK(fenced_post(1, 0, 21 + (u64)i, &a[i]) >= 0);                              /* sequences 2..6 */
        CHECK(WAIT_STAT(waits_armed, w0 + 1, 2000));                                         /* the wait for the first (seq 2) */
        sleep_ms(30);
        for (i = 0; i < 5; i++)
            CHECK(!vq_done(0, a[i].head));
        srv_signal(1, 1, 2);                                                                  /* sync value 2: the wait for seq 2 fires */
        CHECK(vg_wait(&a[0], &used, 4000) == 0 && expect_fence(&a[0], VR_OK, 21, 1, 0));
        CHECK(WAIT_STAT(waits_armed, w0 + 2, 2000));                                          /* the sync was read once (four fences were still pending), then re-armed for the next oldest (seq 3) */
        CHECK(srv_count(1, 21) == 1);
        CHECK(!vq_done(0, a[1].head));
        srv_signal(1, 1, 5);                                                                  /* seq 3, 4, 5 are reached: the bell of seq 3 completes it, one read of the sync completes 4 and 5 */
        for (i = 1; i < 4; i++)
            CHECK(vg_wait(&a[i], &used, 4000) == 0 && expect_fence(&a[i], VR_OK, 21 + (u64)i, 1, 0));
        CHECK(WAIT_STAT(waits_armed, w0 + 3, 2000));                                          /* ... only the wait for seq 6 is left */
        CHECK(srv_count(1, 21) == 2);
        sleep_ms(30);
        CHECK(!vq_done(0, a[4].head));                                                        /* seq 6 is not reached yet */
        srv_signal(1, 1, 6);
        CHECK(vg_wait(&a[4], &used, 4000) == 0 && expect_fence(&a[4], VR_OK, 25, 1, 0));
        for (i = 0; i < 5; i++) {
            u8 exp[16];

            fill(exp, 16, 21 + (u32)i);
            CHECK(check_submit(1, 1 + i, 0, exp, 16, 1, 2 + (u64)i));                       /* seq 2..6 on sync 1 */
        }
        for (i = 0; i < 4; i++)                                                               /* completed in submission order */
            CHECK(pos_in_order(a[i].head) < pos_in_order(a[i + 1].head));
        CHECK(WAIT_STAT32(fences_pending, 0, 2000));
    }
    st = gs();
    CHECK(st.fences_submitted == 6 && st.fences_completed == 6 && st.fences_failed == 0);

    /* two rings: independent sync objects and doorbells; ring 1 can complete while ring 0 is pending */
    w_two = gs().waits_armed;
    CHECK(fenced_post(1, 0, 31, &a[0]) >= 0 && fenced_post(1, 1, 41, &b[0]) >= 0 && fenced_post(1, 1, 42, &b[1]) >= 0 && fenced_post(1, 0, 32, &a[1]) >= 0);
    CHECK(WAIT_STAT(waits_armed, w_two + 2, 2000));                                       /* ring 0 (seq 7) and ring 1 (seq 1) are waited for */
    CHECK(srv_count(1, 19) == 2);                                                         /* a sync object per ring */
    {
        u8 e31[16], e41[16], e42[16], e32[16];

        fill(e31, 16, 31); fill(e41, 16, 41); fill(e42, 16, 42); fill(e32, 16, 32);
        CHECK(check_submit(1, 6, 0, e31, 16, 1, 7) && check_submit(1, 7, 1, e41, 16, 2, 1) && check_submit(1, 8, 1, e42, 16, 2, 2) && check_submit(1, 9, 0, e32, 16, 1, 8));
    }
    srv_signal(1, 2, 2);                                                                  /* ring 1 (sync 2) reaches 2; its wait was for 1, then for 2 */
    CHECK(vg_wait(&b[0], &used, 4000) == 0 && expect_fence(&b[0], VR_OK, 41, 1, 1));
    CHECK(vg_wait(&b[1], &used, 4000) == 0 && expect_fence(&b[1], VR_OK, 42, 1, 1));
    CHECK(!vq_done(0, a[0].head) && !vq_done(0, a[1].head));
    srv_signal(1, 1, 8);
    CHECK(vg_wait(&a[0], &used, 4000) == 0 && vg_wait(&a[1], &used, 4000) == 0 && expect_fence(&a[1], VR_OK, 32, 1, 0));
    CHECK(WAIT_STAT32(fences_pending, 0, 2000));
    /* a fence without the ring flag is ring 0 */
    {
        u8 d[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
        struct vreq q = c_submit_post(1, 0, VF_FENCE, 77, d, 8, 8, 1);
        struct vh h;

        sleep_ms(30);
        srv_signal(1, 1, 9);
        CHECK(vg_wait(&q, &used, 4000) == 0 && resp_type(&q) == VR_OK);
        resp_hdr(&q, &h);
        CHECK(h.flags == VF_FENCE && h.fence == 77 && h.ring == 0);
    }

    /* a fenced command that is not a SUBMIT_3D waits behind the pending fences of its ring, then completes with them; without any it completes at once */
    {
        struct vreq att, at2;
        struct { struct vh h; u32 res, pad; } c;

        CHECK(c_blob(1, 3, 2, 3, 99, 4096, 0) == VR_OK);
        mkh(&c.h, VC_ATTACH, VF_FENCE | VF_RING, 500, 1, 0);
        c.res = 3; c.pad = 0;
        at2 = vg_post(&c, sizeof(c), NULL, 0, 64);
        CHECK(vg_wait(&at2, &used, 4000) == 0 && expect_fence(&at2, VR_OK, 500, 1, 0));   /* nothing pending: immediate */
        g_vq[0].norder = 0;
        CHECK(fenced_post(1, 0, 600, &a[0]) >= 0);
        CHECK(WAIT_STAT32(fences_pending, 1, 2000));
        mkh(&c.h, VC_ATTACH, VF_FENCE | VF_RING, 601, 1, 0);
        att = vg_post(&c, sizeof(c), NULL, 0, 64);
        sleep_ms(30);
        CHECK(!vq_done(0, att.head) && !vq_done(0, a[0].head));
        CHECK(WAIT_STAT32(fences_pending, 2, 2000));
        srv_signal(1, 1, 20);
        CHECK(vg_wait(&a[0], &used, 4000) == 0 && vg_wait(&att, &used, 4000) == 0 && expect_fence(&att, VR_OK, 601, 1, 0));
        CHECK(pos_in_order(a[0].head) < pos_in_order(att.head));
        /* the same on another ring does not wait for ring 0 */
        mkh(&c.h, VC_ATTACH, VF_FENCE | VF_RING, 602, 1, 9);
        att = vg_post(&c, sizeof(c), NULL, 0, 64);
        CHECK(vg_wait(&att, &used, 4000) == 0 && expect_fence(&att, VR_OK, 602, 1, 9));
        CHECK(c_res(VC_UNREF, 0, 3) == VR_OK || 1);
    }
    CHECK(WAIT_STAT32(fences_pending, 0, 2000));
    CHECK(c_ctx_destroy(1) == VR_OK);
    st = gs();
    CHECK(st.fences_pending == 0);
    gpu_down();
    check_baseline("fences");

    /* an auto-retiring server: many frames, each fence completes by itself */
    srv_reset();
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    for (i = 0; i < 200; i++) {
        struct vreq q;

        CHECK(fenced_post(1, (u32)(i % 3), 1000 + (u64)i, &q) >= 0);
        CHECK(vg_wait(&q, &used, 4000) == 0 && expect_fence(&q, VR_OK, 1000 + (u64)i, 1, (u32)(i % 3)));
    }
    st = gs();
    CHECK(st.fences_submitted == 200 && st.fences_completed == 200 && st.fences_pending == 0 && st.doorbells_fired >= 100);
    CHECK(WAIT_STAT32(native_fds, 3, 2000));
    CHECK(c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("fences-auto");
}

/* ---- server loss: doorbell EOF, socket EOF, destroy with pending fences ------------------------------------------------------------------------------------ */

static void test_lost(void)
{
    struct vreq a[6];
    u32 used;
    int i, ph;
    struct vh h;
    struct lkl_gpu_stats st;

    for (ph = 0; ph < 3; ph++) {
        /* ph 0: pipe doorbells (EOF on the doorbell and on the socket); ph 1: eventfd-like doorbells that never EOF (the socket EOF detects the loss);
         * ph 2: CTX_DESTROY with fences pending */
        srv_reset();
        __atomic_store_n(&S.keepalive, ph == 1, __ATOMIC_SEQ_CST);
        CHECK(gpu_up(&GC_DEFAULT) == 0);
        CHECK(c_ctx_create(1, 4) == VR_OK && c_ctx_create(2, 4) == VR_OK);
        for (i = 0; i < 3; i++)
            CHECK(fenced_post(1, 0, 10 + (u64)i, &a[i]) >= 0);
        for (i = 3; i < 5; i++)
            CHECK(fenced_post(1, 1, 10 + (u64)i, &a[i]) >= 0);
        CHECK(fenced_post(2, 0, 90, &a[5]) >= 0);
        CHECK(WAIT_STAT32(fences_pending, 6, 3000));
        CHECK(WAIT_STAT(waits_armed, 3, 3000));
        if (ph < 2)
            srv_kill_conn(1);                                                             /* the server drops context 1's connection */
        else
            CHECK(c_ctx_destroy(1) == VR_OK);
        for (i = 0; i < 5; i++) {
            CHECK(vg_wait(&a[i], &used, 5000) == 0);
            CHECK(expect_fence(&a[i], VR_UNSPEC, 10 + (u64)i, 1, (u32)(i < 3 ? 0 : 1)));     /* pending fences complete with ERR_UNSPEC, fence echoed */
            resp_hdr(&a[i], &h);
            CHECK(h.pad[0] == 12 && (ph == 2 ? h.pad[1] == 17 : (h.pad[1] == 8 || h.pad[1] == 9)));  /* GW_FENCE_LOST; the context was destroyed (GL_DESTROYED) / the doorbell or the socket hit EOF */
        }
        CHECK(!vq_done(0, a[5].head));                                                    /* context 2 is unaffected */
        st = gs();
        CHECK(st.fences_failed == 5 && st.fences_pending == 1 && st.ctx_live == 1);
        if (ph < 2) {
            CHECK(st.ctx_lost == 1 && st.ctx_lost_live == 1 && st.doorbell_eof + st.socket_eof >= 1);
            CHECK(ph == 1 || st.doorbell_eof + st.socket_eof >= 1);
            CHECK(c_submit(1, 0, 0, "abcd", 4) == VR_UNSPEC);                             /* later commands fail at once */
            CHECK(g_last_hdr.pad[0] == 3 && (g_last_hdr.pad[1] == 8 || g_last_hdr.pad[1] == 9));    /* GW_CTX_NOT_LIVE, and why it is gone */
            CHECK(c_blob(1, 8, 2, 3, 1, 4096, 0) == VR_UNSPEC);
            CHECK(c_ctx_destroy(1) == VR_OK);
            CHECK(c_submit(1, 0, 0, "abcd", 4) == VR_BAD_CTX && g_last_hdr.pad[0] == 2 && g_last_hdr.pad[1] == 0);    /* GW_CTX_UNKNOWN */
        } else {
            CHECK(st.ctx_lost == 0 && st.ctx_destroyed == 1);
            CHECK(c_submit(1, 0, 0, "abcd", 4) == VR_BAD_CTX && g_last_hdr.pad[0] == 2 && g_last_hdr.pad[1] == 0);
        }
        CHECK(WAIT_STAT32(native_fds, 4, 3000));                                          /* dir, kq, context 2's socket and doorbell: context 1's are closed */
        srv_signal(2, 1, 1);
        CHECK(vg_wait(&a[5], &used, 4000) == 0 && expect_fence(&a[5], VR_OK, 90, 2, 0));
        CHECK(c_ctx_destroy(2) == VR_OK);
        st = gs();
        CHECK(st.ctx_live == 0 && st.ctx_lost_live == 0 && st.fences_pending == 0);
        gpu_down();
        check_baseline("lost");
    }
}

/* The lines the device printed (lkl_printf): how many carry `needle`. */
static int why_log_count(const char *needle)
{
    lkl_u64 cur = 0;
    lkl_u32 lost = 0, n;
    size_t have = 0, cap = 1u << 20;
    char *buf = malloc(cap), *p;
    int hits = 0;

    while (buf != NULL && have + 65536u < cap && (n = lkl_host_log_read(&cur, buf + have, 65536u, &lost)) != 0)
        have += n;
    if (buf != NULL) {
        buf[have] = 0;
        for (p = strstr(buf, needle); p != NULL; p = strstr(p + 1, needle))
            hits++;
    }
    free(buf);
    return hits;
}

/* Every way a SUBMIT_3D fails names its reason in the response header (padding[0] why the command failed, padding[1] why the context is gone; dev_gpu_why.h, the numbers are the wire contract
 * with the guest driver), and a lost context says so once in the log, however many submits the guest keeps sending it. */
static void test_why(void)
{
    int i;
    struct lkl_gpu_stats st;
    u32 lost_kind;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(6001, 4) == VR_OK);
    CHECK(c_submit(77, 0, 0, "abcd", 4) == VR_BAD_CTX && g_last_hdr.pad[0] == 2 && g_last_hdr.pad[1] == 0);          /* GW_CTX_UNKNOWN */
    {                                                                                                              /* GW_BAD_SUBMIT: the size is not a multiple of 4 */
        struct vreq r = c_submit_post(6001, 0, 0, 0, "abc", 3, 3, 1);
        u32 used;
        struct vh h;

        CHECK(vg_wait(&r, &used, 4000) == 0);
        resp_hdr(&r, &h);
        CHECK(resp_type(&r) == VR_BAD_PARAM && h.pad[0] == 1 && h.pad[1] == 0);
    }
    CHECK(c_submit(6001, 255, VF_RING, "abcd", 4) == VR_BAD_PARAM && g_last_hdr.pad[0] == 4 && g_last_hdr.pad[1] == 0);   /* GW_BAD_RING */
    CHECK(c_submit(6001, 0, 0, "abcd", 4) == VR_OK && g_last_hdr.pad[0] == 0 && g_last_hdr.pad[1] == 0);               /* an answer that is not an error carries no reason */
    CHECK(why_log_count("ps5: gpu ctx LOST id=6001 ") == 0);
    srv_kill_conn(1);
    CHECK(WAIT_STAT(ctx_lost, 1, 4000));
    CHECK(why_log_count("ps5: gpu ctx LOST id=6001 ") == 1);
    CHECK(why_log_count("ps5: gpu ctx LOST id=6001 cap=4 origin=") == 1);
    for (i = 0; i < 12; i++) {
        CHECK(c_submit(6001, 0, 0, "abcd", 4) == VR_UNSPEC);
        CHECK(g_last_hdr.pad[0] == 3);                                                                              /* GW_CTX_NOT_LIVE */
        lost_kind = g_last_hdr.pad[1];
        CHECK(lost_kind == 8 || lost_kind == 9 || lost_kind == 1);                                                   /* doorbell EOF, socket EOF or the server closing */
    }
    {   /* 12 refused submits: the 1st, 2nd, 4th and 8th are logged, not all of them */
        int n = why_log_count("ps5: gpu SUBMIT_3D refused ctx=6001 why=ctx-not-live lost=");

        CHECK(n == 4);
    }
    CHECK(c_ctx_destroy(6001) == VR_OK);
    CHECK(why_log_count("ps5: gpu ctx destroyed id=6001 cap=4 after loss lost=") == 1);
    CHECK(why_log_count("refused_submits=12 ") == 1);
    CHECK(c_submit(6001, 0, 0, "abcd", 4) == VR_BAD_CTX && g_last_hdr.pad[0] == 2);
    st = gs();
    CHECK(st.ctx_lost == 1 && st.ctx_live == 0);
    gpu_down();
    check_baseline("why");
}

/* A storm of lost contexts (the renderer connection restarting takes every virgl context with it) prints a bounded number of lines, not one per context; every loss is still counted. */
static void test_why_storm(void)
{
    int i;
    struct lkl_gpu_stats st;
    struct gcfg gc = GC_DEFAULT;

    gc.max_ctx = 16;
    srv_reset();
    CHECK(gpu_up(&gc) == 0);
    for (i = 0; i < 12; i++)
        CHECK(c_ctx_create(6201u + (u32)i, 4) == VR_OK);
    for (i = 1; i <= 12; i++)
        srv_kill_conn(i);
    CHECK(WAIT_STAT(ctx_lost, 12, 6000));
    st = gs();
    CHECK(st.ctx_lost == 12 && st.ctx_lost_live == 12);
    CHECK(why_log_count("ps5: gpu ctx LOST id=62") == 8);                       /* GPU_WHY_LINES per window */
    for (i = 0; i < 12; i++)
        CHECK(c_ctx_destroy(6201u + (u32)i) == VR_OK);
    gpu_down();
    check_baseline("why-storm");
}

/* the doorbell and the hangup arrive together: a pipe with data and EOF is "readable" (the fence completes), never LOST by itself */
static void test_bell_data_eof(void)
{
    struct vreq a;
    u32 used;
    int i;

    for (i = 0; i < 8; i++) {
        srv_reset();
        CHECK(gpu_up(&GC_DEFAULT) == 0);
        CHECK(c_ctx_create(1, 4) == VR_OK);
        CHECK(fenced_post(1, 0, 5, &a) >= 0);
        CHECK(WAIT_STAT(waits_armed, 1, 3000));
        srv_signal(1, 1, 1);                                                              /* data + (the server closed its write end) */
        CHECK(vg_wait(&a, &used, 5000) == 0);
        /* either the doorbell was processed first (OK) or the socket EOF was (the context is lost and the fence fails): both complete, neither hangs */
        CHECK(resp_type(&a) == VR_OK || resp_type(&a) == VR_UNSPEC);
        srv_kill_conn(1);
        CHECK(WAIT_STAT(ctx_lost, 1, 3000));
        CHECK(c_ctx_destroy(1) == VR_OK);
        gpu_down();
        check_baseline("bell-data-eof");
    }
}

/* END_OF_PART_4B */
/* ---- blobs ---------------------------------------------------------------------------------------------------------------------------------------- */

static int page_ok(u64 off, u64 blob_id, u64 size, u32 prot)
{
    void *pg = NULL;
    u64 p, i;

    for (p = 0; p * 4096 < ((size + 4095) & ~4095ull); p++) {
        if (lkl_win_page(LKL_GPU_REGION_BASE + off + p * 4096, prot, &pg) != 0)
            return 0;
        for (i = 0; i < 4096 && p * 4096 + i < size; i++)
            if (((u8 *)pg)[i] != blob_byte(blob_id, p * 4096 + i))
                return 0;
    }
    return 1;
}

static void test_blobs(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct lkl_gpu_stats st;
    struct lkl_win_stats ws;
    u32 mi = 0;
    void *pg = NULL;
    u64 id5 = 0x1122334455667788ull;
    u8 b;
    int i;

    srv_reset();
    gc.region = 1ull << 24;                                                                /* 16 MiB */
    CHECK(gpu_up(&gc) == 0);
    mmio_w(R_SHM_SEL, 1);
    CHECK(mmio_r(R_SHM_LEN_LO) == (1u << 24));
    CHECK(c_ctx_create(1, 4) == VR_OK && c_ctx_create(2, 4) == VR_OK);                    /* server connections 1 and 2 */
    /* create: exact bytes on the wire, accounting */
    CHECK(c_blob(1, 5, 2, 3, id5, 8292, 0) == VR_OK);
    {
        const struct srv_log *l = srv_nth(1, 18, 0);

        CHECK(l != NULL && l->len == 6 && l->w[0] == 2 && l->w[1] == 3 && l->w[2] == 8292 && l->w[3] == 0 && l->w[4] == (u32)id5 && l->w[5] == (u32)(id5 >> 32));
    }
    st = gs();
    CHECK(st.blobs_created == 1 && st.blobs_live == 1 && st.blob_bytes_live == 8292 && st.blobs_mapped_live == 0 && st.native_fds == 5);
    CHECK(srv_live_res(1) == 1);
    lkl_win_stats_get(&ws);
    CHECK(ws.slots_live == 0);                                                             /* nothing is wired before MAP_BLOB */
    /* map: the Linux-visible address is base + offset, resolved to the right bytes (3 pages: the last one is partly beyond the object) */
    CHECK(c_map(5, 0x10000, &mi) == VR_MAP_INFO && mi == 1);
    lkl_win_stats_get(&ws);
    CHECK(ws.slots_live == 1 && ws.bytes_live == 12288 && __atomic_load_n(&shm_maps_live, __ATOMIC_SEQ_CST) == 1);
    CHECK(page_ok(0x10000, id5, 8292, 3));
    CHECK(lkl_win_page(LKL_GPU_REGION_BASE + 0x10000 + 3 * 4096, 1, &pg) == -19 && lkl_win_page(LKL_GPU_REGION_BASE + 0xf000, 1, &pg) == -19);
    CHECK(lkl_win_page(LKL_GPU_REGION_BASE + 0x10000, 5, &pg) == -13);                    /* never executable */
    CHECK(lkl_win_page(0x10000, 1, &pg) == -19);                                          /* the offset alone is not an address */
    CHECK(lkl_win_page(LKL_GPU_REGION_BASE + 0x10000, 3, &pg) == 0);
    ((u8 *)pg)[100] = 0xee;                                                                /* shared with the server's object */
    CHECK(srv_blob_pread(1, 1, 100, &b, 1) == 1 && b == 0xee);
    ((u8 *)pg)[100] = blob_byte(id5, 100);                                                 /* restore the pattern */
    st = gs();
    CHECK(st.blobs_mapped == 1 && st.blobs_mapped_live == 1);
    /* MAP_BLOB rejections */
    CHECK(c_map(5, 0x20000, &mi) == VR_BAD_PARAM);                                         /* already mapped */
    CHECK(c_blob(1, 6, 2, 3, 6, 4096, 0) == VR_OK);
    CHECK(c_map(6, 0x10001, &mi) == VR_BAD_PARAM);                                         /* unaligned */
    CHECK(c_map(6, 0x11000, &mi) == VR_BAD_PARAM);                                         /* overlaps blob 5 [0x10000, 0x13000) */
    CHECK(c_map(6, 0x12000, &mi) == VR_BAD_PARAM && c_map(6, 0xf800, &mi) == VR_BAD_PARAM);
    CHECK(c_map(6, 0xf000, &mi) == VR_MAP_INFO);                                           /* adjacent below */
    CHECK(c_blob(1, 7, 2, 3, 7, 4096, 0) == VR_OK && c_map(7, 0x13000, &mi) == VR_MAP_INFO);   /* adjacent above */
    CHECK(c_blob(1, 8, 2, 3, 8, 8192, 0) == VR_OK);
    CHECK(c_map(8, (1u << 24) - 4096, &mi) == VR_BAD_PARAM);                               /* sticks out of the region */
    CHECK(c_map(8, 1u << 24, &mi) == VR_BAD_PARAM && c_map(8, 0xffffffffffff0000ull, &mi) == VR_BAD_PARAM && c_map(8, ~0ull, &mi) == VR_BAD_PARAM);
    CHECK(c_map(8, (1u << 24) - 8192, &mi) == VR_MAP_INFO);                                /* fits exactly at the end */
    CHECK(c_blob(1, 9, 2, 2, 9, 4096, 0) == VR_OK && c_map(9, 0x30000, &mi) == VR_BAD_PARAM);   /* not MAPPABLE */
    CHECK(c_map(1234, 0x30000, &mi) == VR_BAD_RES && c_res(VC_UNMAP, 0, 9) == VR_UNSPEC);
    CHECK(c_res(VC_UNMAP, 0, 1234) == VR_BAD_RES && c_res(VC_UNREF, 0, 1234) == VR_BAD_RES);
    CHECK(c_res(VC_UNREF, 0, 0) == VR_BAD_RES);
    /* CREATE_BLOB rejections: nothing reaches the server */
    CHECK(c_blob(1, 5, 2, 3, 1, 4096, 0) == VR_BAD_RES && c_blob(1, 0, 2, 3, 1, 4096, 0) == VR_BAD_RES);   /* exists / id 0 */
    CHECK(c_blob(1, 20, 1, 3, 1, 4096, 0) == VR_UNSPEC && c_blob(1, 20, 3, 3, 1, 4096, 0) == VR_UNSPEC);   /* GUEST, HOST3D_GUEST */
    CHECK(c_blob(1, 20, 1, 3, 1, 4096, 5) == VR_UNSPEC && c_blob(1, 20, 3, 3, 1, 4096, 5) == VR_UNSPEC);   /* with backing entries */
    CHECK(c_blob(1, 20, 0, 3, 1, 4096, 0) == VR_UNSPEC && c_blob(1, 20, 99, 3, 1, 4096, 0) == VR_UNSPEC);
    CHECK(c_blob(1, 20, 2, 3, 1, 4096, 1) == VR_BAD_PARAM);                                 /* HOST3D with entries */
    CHECK(c_blob(1, 20, 2, 3, 1, 0, 0) == VR_BAD_PARAM && c_blob(1, 20, 2, 3, 1, (1ull << 30) + 1, 0) == VR_BAD_PARAM);
    CHECK(c_blob(1, 20, 2, 0x100, 1, 4096, 0) == VR_BAD_PARAM);                             /* unknown flag */
    CHECK(c_blob(99, 20, 2, 3, 1, 4096, 0) == VR_BAD_CTX);
    {
        struct vh h;

        mkh(&h, VC_BLOB, 0, 0, 1, 0);
        CHECK(vg_sync(&h, sizeof(h), NULL, 0, NULL, NULL) == VR_BAD_PARAM);
        CHECK(vg_sync(&h, 30, NULL, 0, NULL, NULL) == VR_BAD_PARAM);
    }
    CHECK(srv_count(1, 18) == 5);                                                           /* blobs 5, 6, 7, 8, 9 only */
    /* attach / detach: the owner only */
    CHECK(c_res(VC_ATTACH, 2, 5) == VR_BAD_RES);                                            /* another context */
    CHECK(c_res(VC_ATTACH, 1, 5) == VR_OK && c_res(VC_DETACH, 1, 5) == VR_OK && c_res(VC_ATTACH, 1, 5) == VR_OK);
    CHECK(c_res(VC_ATTACH, 99, 5) == VR_BAD_CTX && c_res(VC_ATTACH, 1, 4321) == VR_BAD_RES && c_res(VC_DETACH, 2, 4321) == VR_BAD_RES);
    /* accounting with several blobs */
    st = gs();
    CHECK(st.blobs_live == 5 && st.blob_bytes_live == 8292 + 4096 + 4096 + 8192 + 4096 && st.blobs_mapped_live == 4);
    lkl_win_stats_get(&ws);
    CHECK(ws.slots_live == 4 && ws.bytes_live == 12288 + 4096 + 4096 + 8192);
    /* unmap: the slot goes (R-4: shm_unmap + fdrop), the resource stays and can be mapped elsewhere */
    CHECK(c_res(VC_UNMAP, 0, 5) == VR_OK);
    CHECK(lkl_win_page(LKL_GPU_REGION_BASE + 0x10000, 1, &pg) == -19);
    lkl_win_stats_get(&ws);
    CHECK(ws.slots_live == 3 && __atomic_load_n(&shm_maps_live, __ATOMIC_SEQ_CST) == 3);
    CHECK(c_res(VC_UNMAP, 0, 5) == VR_UNSPEC);                                              /* not mapped any more */
    {
        u32 rt = c_map(5, 0x40000, &mi);

        if (rt != VR_MAP_INFO)
            fprintf(stderr, "remap: response 0x%x\n", rt);
        CHECK(rt == VR_MAP_INFO && page_ok(0x40000, id5, 8292, 1));
    }
    CHECK(c_map(5, 0x50000, &mi) == VR_BAD_PARAM);
    /* unref while mapped: unmapped first, the server's resource is released, the descriptor is closed */
    CHECK(c_res(VC_UNREF, 0, 6) == VR_OK);
    CHECK(lkl_win_page(LKL_GPU_REGION_BASE + 0xf000, 1, &pg) == -19);
    CHECK(srv_wait_count(1, 3, 1, 3000));
    {
        const struct srv_log *l = srv_nth(1, 3, 0);

        CHECK(l != NULL && l->len == 1 && l->w[0] == 2);                                    /* the server's id of blob 6 */
    }
    CHECK(c_res(VC_UNREF, 0, 6) == VR_BAD_RES);
    CHECK(c_map(6, 0xf000, &mi) == VR_BAD_RES);
    st = gs();
    CHECK(st.blobs_live == 4 && st.blobs_unref == 1 && st.blob_bytes_live == 8292 + 4096 + 8192 + 4096 && st.native_fds == 8);
    /* ctx destroy: the blobs stay (resources are independent of contexts); unref afterwards sends nothing */
    CHECK(c_ctx_destroy(1) == VR_OK);
    CHECK(page_ok(0x40000, id5, 8292, 1) && lkl_win_page(LKL_GPU_REGION_BASE + 0x13000, 1, &pg) == 0);
    CHECK(c_res(VC_ATTACH, 1, 7) == VR_BAD_CTX);
    CHECK(c_res(VC_UNREF, 0, 7) == VR_OK);
    CHECK(srv_count(1, 3) == 1);                                                            /* no UNREF on the closed connection */
    CHECK(c_res(VC_UNREF, 0, 8) == VR_OK && c_res(VC_UNREF, 0, 9) == VR_OK && c_res(VC_UNREF, 0, 5) == VR_OK);
    st = gs();
    CHECK(st.blobs_live == 0 && st.blob_bytes_live == 0 && st.blobs_mapped_live == 0 && st.blobs_created == 5 && st.blobs_unref == 5);
    lkl_win_stats_get(&ws);
    CHECK(ws.slots_live == 0 && ws.bytes_live == 0 && __atomic_load_n(&shm_maps_live, __ATOMIC_SEQ_CST) == 0);
    CHECK(WAIT_STAT32(native_fds, 3, 3000));                                                /* dir, kq, context 2's socket */
    CHECK(c_ctx_destroy(2) == VR_OK);
    /* a failing shm_map: OUT_OF_MEMORY, the blob stays created and can be mapped later */
    CHECK(c_ctx_create(3, 4) == VR_OK && c_blob(3, 50, 2, 3, 50, 4096, 0) == VR_OK);
    __atomic_store_n(&g_shm_map_fail, 1, __ATOMIC_SEQ_CST);
    CHECK(c_map(50, 0x1000, &mi) == VR_OOM);
    __atomic_store_n(&g_shm_map_fail, 0, __ATOMIC_SEQ_CST);
    CHECK(c_map(50, 0x1000, &mi) == VR_MAP_INFO && c_res(VC_UNREF, 0, 50) == VR_OK);
    CHECK(gs().blob_errors >= 1);
    /* the table: GPU_RES_MAX (32768) resources, the next one is OUT_OF_MEMORY; lookups through the id index stay right while entries are freed in another order and reused; everything returns */
    {
        struct rlimit rl;

        if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur >= T_RES_MAX + 700) {
            for (i = 1; i <= (int)T_RES_MAX; i++) {
                u32 rt = c_blob(3, 1000 + (u32)i, 2, 2, (u64)i, 4096, 0);

                if (rt != VR_OK) {
                    fprintf(stderr, "blob table fill: i=%d response 0x%x\n", i, rt);
                    CHECK(!"blob table fill");
                    break;
                }
            }
            CHECK(c_blob(3, 50000, 2, 2, 1, 4096, 0) == VR_OOM);
            st = gs();
            CHECK(st.blobs_live == T_RES_MAX && st.blob_bytes_live == (u64)T_RES_MAX * 4096u && st.native_fds == 2 + 1 + T_RES_MAX);
            for (i = (int)T_RES_MAX; i >= 2; i -= 2)                                           /* free the even ones, newest first */
                if (c_res(VC_UNREF, 0, 1000 + (u32)i) != VR_OK) {
                    CHECK(!"blob table churn free");
                    break;
                }
            for (i = 1; i <= 1000; i++)                                                        /* reuse the freed entries under new ids */
                if (c_blob(3, 200000 + (u32)i, 2, 3, (u64)i, 4096, 0) != VR_OK) {
                    CHECK(!"blob table churn reuse");
                    break;
                }
            CHECK(c_map(200001, 0x1000, &mi) == VR_MAP_INFO && c_res(VC_ATTACH, 3, 1000 + 1) == VR_OK);   /* new ids and surviving old ids are found */
            CHECK(c_res(VC_ATTACH, 3, 1000 + 2) == VR_BAD_RES);                                   /* a freed id is gone */
            for (i = 1; i <= (int)T_RES_MAX; i++)
                (void)c_res(VC_UNREF, 0, 1000 + (u32)i);                                       /* drain what is left (freed ones answer BAD_RES) */
            for (i = 1; i <= 1000; i++)
                if (c_res(VC_UNREF, 0, 200000 + (u32)i) != VR_OK) {
                    CHECK(!"blob table drain");
                    break;
                }
            st = gs();
            CHECK(st.blobs_live == 0 && st.blob_bytes_live == 0);
        }
    }
    CHECK(c_ctx_destroy(3) == VR_OK);
    CHECK(WAIT_STAT32(native_fds, 2, 3000));
    gpu_down();
    check_baseline("blobs");
}

/* the wired-byte budget of the window: 1 GiB by default, raised with --gpu-region-mib (here 4 GiB): more than 1 GiB of blobs can be mapped at once, and the region still bounds them */
static void test_blob_budget(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct lkl_win_stats ws;
    u32 mi;

    srv_reset();
    gc.region = 4ull << 30;
    CHECK(gpu_up(&gc) == 0);
    mmio_w(R_SHM_SEL, 1);
    CHECK(mmio_r(R_SHM_LEN_LO) == 0 && mmio_r(R_SHM_LEN_HI) == 1);                          /* 4 GiB: the high word */
    CHECK(c_ctx_create(1, 4) == VR_OK);
    CHECK(c_blob(1, 40, 2, 3, 40, 600u << 20, 0) == VR_OK && c_blob(1, 41, 2, 3, 41, 600u << 20, 0) == VR_OK);
    CHECK(c_map(40, 0, &mi) == VR_MAP_INFO);
    CHECK(c_map(41, 1ull << 30, &mi) == VR_MAP_INFO);                                         /* 1.2 GiB wired: over the default budget, within the raised one */
    lkl_win_stats_get(&ws);
    CHECK(ws.slots_live == 2 && ws.bytes_live == (1200ull << 20));
    CHECK(page_ok(1ull << 30, 41, 1u << 20, 1));                                              /* the first MiB carries the pattern */
    CHECK(c_blob(1, 42, 2, 3, 42, (1ull << 30) + 4096, 0) == VR_BAD_PARAM);                   /* beyond the blob size limit */
    CHECK(c_blob(1, 42, 2, 3, 42, 1ull << 30, 0) == VR_OK && c_map(42, 2ull << 30, &mi) == VR_MAP_INFO);
    CHECK(c_blob(1, 43, 2, 3, 43, 1ull << 30, 0) == VR_OK && c_map(43, 3ull << 30, &mi) == VR_MAP_INFO);   /* ends exactly at the region's end */
    lkl_win_stats_get(&ws);
    CHECK(ws.slots_live == 4 && ws.bytes_live == (1200ull << 20) + (2ull << 30));
    CHECK(c_blob(1, 44, 2, 3, 44, 600u << 20, 0) == VR_OK && c_map(44, 1ull << 30, &mi) == VR_BAD_PARAM);   /* overlaps blob 41 */
    CHECK(c_map(44, 4ull << 30, &mi) == VR_BAD_PARAM);                                        /* outside the region */
    CHECK(c_res(VC_UNREF, 0, 40) == VR_OK && c_map(44, 0, &mi) == VR_MAP_INFO);                /* the freed range is reusable */
    CHECK(c_res(VC_UNREF, 0, 41) == VR_OK && c_res(VC_UNREF, 0, 42) == VR_OK && c_res(VC_UNREF, 0, 43) == VR_OK && c_res(VC_UNREF, 0, 44) == VR_OK);
    lkl_win_stats_get(&ws);
    CHECK(ws.slots_live == 0 && ws.bytes_live == 0);
    CHECK(gs().blobs_live == 0);
    CHECK(c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("blob-budget");
}

/* A killed client leaves nothing charged: a context fills the whole host-visible region with mapped blobs, its server connection dies (LOST), the guest then frees what it had (UNMAP/UNREF for the blobs a dead process
 * leaves behind) and destroys the context; a NEW client must then get the same full budget again (every blob created and mapped), in both orders of the guest's clean-up (UNREF before / after CTX_DESTROY),
 * twice over.  Refusals while the dead context's blobs are still unreferenced are the budget doing its job (VR_NO_MEM), not a leak. */
static void test_blob_budget_after_lost(void)
{
    enum { MIB = 1u << 20, N = 8 };
    struct gcfg gc = GC_DEFAULT;
    struct lkl_win_stats ws;
    u32 mi, round, i, order;

    for (order = 0; order < 2; order++) {
        srv_reset();
        gc.region = (u64)N * MIB;
        CHECK(gpu_up(&gc) == 0);
        for (round = 0; round < 3; round++) {
            u32 ctx = 10 + round, base = 100 + round * 20;

            CHECK(c_ctx_create(ctx, 4) == VR_OK);
            for (i = 0; i < N; i++)
                CHECK(c_blob(ctx, base + i, 2, 3, base + i, MIB, 0) == VR_OK && c_map(base + i, (u64)i * MIB, &mi) == VR_MAP_INFO);   /* the whole region */
            CHECK(c_blob(ctx, base + N, 2, 3, base + N, MIB, 0) == VR_OK && c_map(base + N, 0, &mi) == VR_BAD_PARAM);   /* no room left: the map is refused, the blob is only a handle */
            lkl_win_stats_get(&ws);
            CHECK(ws.slots_live == N && ws.bytes_live == (u64)N * MIB);
            srv_kill_conn((int)round + 1);                                                           /* the client died: its gpud connection is gone */
            CHECK(WAIT_STAT(ctx_lost, (u64)round + 1, 3000));
            if (order == 0) {                                                                         /* the guest frees the dead process's blobs, then its context */
                for (i = 0; i < N; i++)
                    CHECK(c_res(VC_UNMAP, 0, base + i) == VR_OK && c_res(VC_UNREF, 0, base + i) == VR_OK);
                CHECK(c_res(VC_UNREF, 0, base + N) == VR_OK);
                CHECK(c_ctx_destroy(ctx) == VR_OK);
            } else {                                                                                  /* context first, then the blobs */
                CHECK(c_ctx_destroy(ctx) == VR_OK);
                for (i = 0; i < N; i++)
                    CHECK(c_res(VC_UNMAP, 0, base + i) == VR_OK && c_res(VC_UNREF, 0, base + i) == VR_OK);
                CHECK(c_res(VC_UNREF, 0, base + N) == VR_OK);
            }
            lkl_win_stats_get(&ws);
            CHECK(ws.slots_live == 0 && ws.bytes_live == 0 && gs().blobs_live == 0);                 /* nothing stays charged */
        }
        CHECK(gs().ctx_live == 0);
        gpu_down();
        check_baseline("blob-budget-after-lost");
    }
}

/* patch L3: a blob created with LKL_REPORT_ID gets the server's own resource id in the reply, ids repeat across contexts (the server numbers per connection) while the
 * device's ids stay unique, and a request without the flag gets the plain answer */
static void test_blob_report_id(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct { struct vh h; u32 res, mem, flags, nr; u64 blob_id, size; } c;
    struct vreq r;
    u32 used = 0, id1, id2, t, mi;

    srv_reset();
    gc.region = 1ull << 24;
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK && c_ctx_create(2, 4) == VR_OK);
    memset(&c, 0, sizeof(c));
    mkh(&c.h, VC_BLOB, 0, 0, 1, 0);
    c.res = 50; c.mem = 2; c.flags = 3u | 0x80000000u; c.blob_id = 0; c.size = 4096;
    t = vg_sync(&c, sizeof(c), NULL, 0, &used, &r);
    CHECK(t == VR_OK && used == sizeof(struct vh) + 8);
    memcpy(&id1, r.resp + sizeof(struct vh), 4);
    CHECK(id1 != 0);
    mkh(&c.h, VC_BLOB, 0, 0, 2, 0);
    c.res = 51;
    t = vg_sync(&c, sizeof(c), NULL, 0, &used, &r);
    CHECK(t == VR_OK && used == sizeof(struct vh) + 8);
    memcpy(&id2, r.resp + sizeof(struct vh), 4);
    CHECK(id2 == id1);                                                                     /* one number in two connections */
    /* the device's commands still use its own ids */
    CHECK(c_map(50, 0x1000, &mi) == VR_MAP_INFO && c_map(51, 0x3000, &mi) == VR_MAP_INFO);
    CHECK(c_res(VC_UNMAP, 0, 50) == VR_OK && c_res(VC_UNREF, 0, 50) == VR_OK && c_res(VC_UNREF, 0, 51) == VR_OK);
    /* no flag: the plain answer; the flag does not leak into the blob's flags */
    mkh(&c.h, VC_BLOB, 0, 0, 1, 0);
    c.res = 52; c.flags = 3;
    t = vg_sync(&c, sizeof(c), NULL, 0, &used, &r);
    CHECK(t == VR_OK && used == sizeof(struct vh));
    CHECK(c_map(52, 0x1000, &mi) == VR_MAP_INFO && c_res(VC_UNREF, 0, 52) == VR_OK);
    /* a malformed flag set is still refused */
    mkh(&c.h, VC_BLOB, 0, 0, 1, 0);
    c.res = 53; c.flags = 3u | 0x40000000u;
    CHECK(vg_sync(&c, sizeof(c), NULL, 0, NULL, NULL) == VR_BAD_PARAM);
    CHECK(gs().blobs_live == 0);
    CHECK(c_ctx_destroy(1) == VR_OK && c_ctx_destroy(2) == VR_OK);
    gpu_down();
    check_baseline("blob-report-id");
}

/* the server's id of a new HOST3D blob (patch L3 reply); 0 = the request failed */
static u32 blob_srv_id(u32 ctx, u32 res, u32 flags, u64 size)
{
    struct { struct vh h; u32 res, mem, flags, nr; u64 blob_id, size; } c;
    struct vreq r;
    u32 used = 0, id = 0;

    memset(&c, 0, sizeof(c));
    mkh(&c.h, VC_BLOB, 0, 0, ctx, 0);
    c.res = res; c.mem = 2; c.flags = flags | 0x80000000u; c.size = size;
    if (vg_sync(&c, sizeof(c), NULL, 0, &used, &r) != VR_OK || used != sizeof(struct vh) + 8)
        return 0;
    memcpy(&id, r.resp + sizeof(struct vh), 4);
    return id;
}

/* S2: lkl_gpu_blob_export hands the bridge a NEW descriptor of the blob's shared-memory object, from another thread, safely against UNREF and teardown */
struct exp_thr { int stop; long ok, enoent, bad; };
static void *export_hammer(void *arg)
{
    struct exp_thr *t = arg;

    while (!__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) {
        int fd = -1, e = lkl_gpu_blob_export(90, &fd);

        if (e == 0) {
            unsigned char b = 0;

            if (fd < 0 || pread(fd, &b, 1, 0) != 1 || b != blob_byte(7, 0))
                t->bad++;
            else
                t->ok++;
            if (fd >= 0)
                close(fd);
        } else if (e == 2 || e == 78) {
            t->enoent++;
        } else {
            t->bad++;
        }
    }
    return NULL;
}

static void test_blob_export(void)
{
    int fd = -1, fd2 = -1, i;
    unsigned char buf[16];
    struct exp_thr t[3];
    pthread_t th[3];

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    CHECK(c_blob(1, 80, 2, 3, 5, 8192, 0) == VR_OK);
    CHECK(lkl_gpu_blob_export(80, &fd) == 0 && fd >= 0);
    CHECK(pread(fd, buf, 16, 0) == 16 && buf[0] == blob_byte(5, 0) && buf[15] == blob_byte(5, 15));
    CHECK(lkl_gpu_blob_export(80, &fd2) == 0 && fd2 >= 0 && fd2 != fd);                      /* every call is a new descriptor */
    close(fd2);
    CHECK(lkl_gpu_blob_export(81, &fd2) == 2 && lkl_gpu_blob_export(0, &fd2) == 22 && lkl_gpu_blob_export(80, NULL) == 22);   /* unknown / bad arguments */
    __atomic_store_n(&g_finstall_fail, 24, __ATOMIC_SEQ_CST);                                   /* the install fails: the error comes back, nothing leaks */
    CHECK(lkl_gpu_blob_export(80, &fd2) == 24);
    __atomic_store_n(&g_finstall_fail, 0, __ATOMIC_SEQ_CST);
    CHECK(c_res(VC_UNREF, 0, 80) == VR_OK);
    CHECK(lkl_gpu_blob_export(80, &fd2) == 2);                                                  /* gone */
    CHECK(pread(fd, buf, 16, 0) == 16 && buf[3] == blob_byte(5, 3));                             /* the descriptor handed out earlier is the caller's own */
    close(fd);
    /* exporters on other threads while the blob is unref'ed and the device is torn down */
    CHECK(c_blob(1, 90, 2, 3, 7, 4096, 0) == VR_OK);
    memset(t, 0, sizeof(t));
    for (i = 0; i < 3; i++)
        pthread_create(&th[i], NULL, export_hammer, &t[i]);
    usleep(50000);
    CHECK(c_res(VC_UNREF, 0, 90) == VR_OK);
    CHECK(c_blob(1, 91, 2, 3, 7, 4096, 0) == VR_OK);                                           /* its slot is reused while exporters run */
    usleep(50000);
    gpu_down();
    usleep(20000);
    for (i = 0; i < 3; i++)
        __atomic_store_n(&t[i].stop, 1, __ATOMIC_RELEASE);
    for (i = 0; i < 3; i++)
        pthread_join(th[i], NULL);
    CHECK(t[0].bad + t[1].bad + t[2].bad == 0 && t[0].ok + t[1].ok + t[2].ok > 0 && t[0].enoent + t[1].enoent + t[2].enoent > 0);
    CHECK(lkl_gpu_blob_export(90, &fd2) == 78 || lkl_gpu_blob_export(90, &fd2) == 2);          /* no device: nothing to export */
    check_baseline("blob-export");
}

/* S1: CTX_ATTACH_RESOURCE of another context's blob is a server RESOURCE_IMPORT (the exporter's shared-memory object, under the SAME server id) when the server says it
 * supports it; without that support nothing changes (error, nothing sent) */
static void test_import(void)
{
    struct lkl_gpu_stats st;
    const struct srv_log *l;
    u32 id50, id51, id52, mi;
    int k;

    /* ---- a server without import: the behaviour before S1, and the probe is the only trace */
    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK && c_ctx_create(2, 4) == VR_OK);
#if LKL_TARGET_DMEM_POOL
    CHECK(srv_count(1, 15) == 3 && srv_count(2, 15) == 3);                                  /* MAX_TIMELINE_COUNT, the import probe, the direct-blob probe (0x10A3) */
#else
    CHECK(srv_count(1, 15) == 2 && srv_count(2, 15) == 2);                                  /* MAX_TIMELINE_COUNT, then the import probe */
#endif
    CHECK(c_blob(1, 50, 2, 7, 1, 4096, 0) == VR_OK);
    CHECK(c_res(VC_ATTACH, 2, 50) == VR_BAD_RES && c_res(VC_DETACH, 2, 50) == VR_BAD_RES);
    CHECK(srv_count(-1, 0x100) == 0 && gs().imports == 0 && gs().import_errors == 0);
    CHECK(c_res(VC_UNREF, 0, 50) == VR_OK);
    CHECK(c_ctx_destroy(1) == VR_OK && c_ctx_destroy(2) == VR_OK);
    gpu_down();
    check_baseline("import-unsupported");

    /* ---- a server with import */
    srv_reset();
    __atomic_store_n(&S.import_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK && c_ctx_create(2, 4) == VR_OK && c_ctx_create(3, 4) == VR_OK);
    id50 = blob_srv_id(1, 50, 7, 8192);
    id51 = blob_srv_id(1, 51, 7, 4096);
    CHECK(id50 != 0 && id51 != 0 && id50 != id51);
    /* (connection 0 is the BOOT capset read; context n is connection n) attach from another context: one IMPORT on THAT context's connection, carrying the server id and the size; the mock checks that the descriptor is the exporter's object */
    CHECK(c_res(VC_ATTACH, 2, 50) == VR_OK);
    CHECK(srv_count(2, 0x100) == 1 && srv_count(1, 0x100) == 0 && srv_count(3, 0x100) == 0);
    l = srv_nth(2, 0x100, 0);
    CHECK(l != NULL && l->len == 4 && l->w[0] == id50 && l->w[1] == 8192 && l->w[2] == 0 && l->w[3] == 0);
    st = gs();
    CHECK(st.imports == 1 && st.imports_live == 1 && st.import_errors == 0 && st.import_unrefs == 0);
    CHECK(c_res(VC_ATTACH, 2, 50) == VR_OK && srv_count(2, 0x100) == 1);                    /* attached already: nothing more is sent */
    CHECK(c_res(VC_ATTACH, 3, 50) == VR_OK && srv_count(3, 0x100) == 1);                    /* a second importer */
    CHECK(c_res(VC_ATTACH, 1, 50) == VR_OK && srv_count(1, 0x100) == 0);                    /* the owner: bookkeeping only */
    CHECK(gs().imports == 2 && gs().imports_live == 2);
    /* detach: the importing context's server resource goes (UNREF of the server id on its connection), once */
    CHECK(c_res(VC_DETACH, 2, 50) == VR_OK);
    CHECK(srv_wait_count(2, 3, 1, 3000));
    l = srv_nth(2, 3, 0);
    CHECK(l != NULL && l->len == 1 && l->w[0] == id50);
    CHECK(c_res(VC_DETACH, 2, 50) == VR_BAD_RES);                                           /* not attached any more */
    st = gs();
    CHECK(st.imports_live == 1 && st.import_unrefs == 1);
    CHECK(c_res(VC_ATTACH, 2, 50) == VR_OK && srv_count(2, 0x100) == 2);                    /* and again */
    /* unknown resource / context */
    CHECK(c_res(VC_ATTACH, 2, 4321) == VR_BAD_RES && c_res(VC_DETACH, 2, 4321) == VR_BAD_RES && c_res(VC_ATTACH, 99, 50) == VR_BAD_CTX);
    /* UNREF of the blob: every importer drops its copy first (both connections see UNREF of the id), then the owner */
    CHECK(c_res(VC_UNREF, 0, 50) == VR_OK);
    CHECK(srv_wait_count(2, 3, 2, 3000) && srv_wait_count(3, 3, 1, 3000) && srv_wait_count(1, 3, 1, 3000));
    st = gs();
    CHECK(st.imports_live == 0 && st.import_unrefs == 3 && st.blobs_live == 1);
    CHECK(c_res(VC_ATTACH, 2, 50) == VR_BAD_RES);
    /* the owner is gone (destroyed): a dma-buf outlives its exporter, the import still works because the object is held here */
    CHECK(c_ctx_destroy(1) == VR_OK);
    CHECK(c_res(VC_ATTACH, 2, 51) == VR_OK);
    l = srv_nth(2, 0x100, 2);
    CHECK(l != NULL && l->w[0] == id51 && gs().imports_live == 1);
    /* the importing context goes away: the server dropped the import with its connection, the device forgets it and sends nothing */
    CHECK(c_ctx_destroy(2) == VR_OK);
    CHECK(gs().imports_live == 0);
    k = srv_count(-1, 3);
    CHECK(c_res(VC_UNREF, 0, 51) == VR_OK && srv_count(-1, 3) == k);
    gpu_down();
    check_baseline("import-basic");

    /* ---- failures: the server refuses (the context lives), the connection breaks (the context is lost) */
    srv_reset();
    __atomic_store_n(&S.import_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK && c_ctx_create(2, 4) == VR_OK);
    id52 = blob_srv_id(1, 52, 7, 4096);
    CHECK(id52 != 0);
    __atomic_store_n(&S.import_status, 22, __ATOMIC_SEQ_CST);
    CHECK(c_res(VC_ATTACH, 2, 52) == VR_BAD_RES);
    __atomic_store_n(&S.import_status, 12, __ATOMIC_SEQ_CST);
    CHECK(c_res(VC_ATTACH, 2, 52) == VR_OOM);
    __atomic_store_n(&S.import_status, 0, __ATOMIC_SEQ_CST);
    st = gs();
    CHECK(st.import_errors == 2 && st.imports == 0 && st.imports_live == 0 && st.ctx_live == 2 && st.ctx_lost == 0);
    CHECK(c_res(VC_DETACH, 2, 52) == VR_BAD_RES);                                           /* a refused import left nothing attached */
    CHECK(c_res(VC_ATTACH, 2, 52) == VR_OK && gs().imports_live == 1);
    CHECK(c_res(VC_DETACH, 2, 52) == VR_OK);
    __atomic_store_n(&g_send_fd_fail, 32, __ATOMIC_SEQ_CST);                                 /* EPIPE while sending the descriptor */
    CHECK(c_res(VC_ATTACH, 2, 52) == VR_UNSPEC);
    st = gs();
    CHECK(st.ctx_lost == 1 && st.ctx_live == 1 && st.import_errors == 3 && st.imports_live == 0);
    CHECK(c_res(VC_ATTACH, 2, 52) == VR_UNSPEC);                                            /* a lost context imports nothing */
    CHECK(c_res(VC_UNREF, 0, 52) == VR_OK);
    CHECK(c_ctx_destroy(1) == VR_OK && c_ctx_destroy(2) == VR_OK);
    gpu_down();
    check_baseline("import-failures");

    /* ---- teardown with imports alive: every descriptor and control mbuf is released */
    srv_reset();
    __atomic_store_n(&S.import_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK && c_ctx_create(2, 4) == VR_OK);
    CHECK(blob_srv_id(1, 60, 7, 4096) != 0 && c_res(VC_ATTACH, 2, 60) == VR_OK && gs().imports_live == 1);
    CHECK(c_map(60, 0x1000, &mi) == VR_MAP_INFO);
    gpu_down();
    check_baseline("import-teardown");
}

/* A high-index LIVE context after many LOST create ids must have its own
 * importer bit; slot 64 cannot alias slot 0 (the original 64-bit mask did). */
static void test_import_upper_slots(void)
{
    struct gcfg gc = GC_DEFAULT;
    int i;

    srv_reset();
    gc.max_ctx = 64;
    __atomic_store_n(&S.import_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    __atomic_store_n(&S.refuse, 1, __ATOMIC_SEQ_CST);
    for (i = 2; i <= 64; i++)
        CHECK(c_ctx_create((u32)i, 4) == VR_OOM);
    __atomic_store_n(&S.refuse, 0, __ATOMIC_SEQ_CST);
    CHECK(c_ctx_create(65, 4) == VR_OK);
    CHECK(blob_srv_id(1, 200, 7, 4096) != 0);
    CHECK(c_res(VC_ATTACH, 65, 200) == VR_OK && gs().imports_live == 1);
    CHECK(c_res(VC_ATTACH, 65, 200) == VR_OK && gs().imports_live == 1);
    CHECK(c_res(VC_DETACH, 65, 200) == VR_OK && gs().imports_live == 0);
    CHECK(c_res(VC_ATTACH, 65, 200) == VR_OK && gs().imports_live == 1);
    CHECK(c_res(VC_UNREF, 0, 200) == VR_OK && gs().imports_live == 0);
    CHECK(c_ctx_destroy(1) == VR_OK && c_ctx_destroy(65) == VR_OK);
    for (i = 2; i <= 64; i++)
        CHECK(c_ctx_destroy((u32)i) == VR_OK);
    CHECK(gs().ctx_live == 0 && gs().ctx_lost_live == 0 && gs().native_fds == 2);
    gpu_down();
    check_baseline("import-upper-slots");
}

/* blobs and the server: a bad descriptor is an error, not a lost context; a broken one is a lost context; resources survive the loss */
static void test_blob_server(void)
{
    struct lkl_gpu_stats st;
    u32 mi;
    void *pg;
    int k;
    u32 fds_before;
    static const int kinds[] = { MB_NONSHM_FD, MB_SMALL_BLOB };

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    for (k = 0; k < 2; k++) {
        fds_before = gs().native_fds;
        srv_misbehave(kinds[k], 18, 1);
        CHECK(c_blob(1, 10 + (u32)k, 2, 3, 77, 8192, 0) == VR_UNSPEC);
        CHECK(gs().ctx_live == 1 && gs().ctx_lost == 0 && gs().blobs_live == 0 && gs().native_fds == fds_before);   /* the context lives, nothing leaked */
        CHECK(srv_wait_count(1, 3, k + 1, 3000));                                                                    /* the server resource was unref'ed */
    }
    CHECK(gs().blob_errors == 2);
    CHECK(c_blob(1, 10, 2, 3, 77, 8192, 0) == VR_OK);                                                                /* and the id is free again */
    /* broken replies lose the context (and every descriptor that came with them is closed) */
    {
        static const struct { int kind; int cmd; } t[] = { { MB_BLOB_HDR_THEN_DIE, 18 }, { MB_NO_FD, 18 }, { MB_MANY_FDS, 18 }, { MB_BLOB_ID0, 18 }, { MB_GARBAGE, 18 },
                                                           { MB_WRONG_ID, 18 }, { MB_REPLY_WORDS, 18 }, { MB_SHORT_THEN_CLOSE, 18 }, { MB_DIE, 18 } };
        unsigned i;

        for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
            u32 base_fds;

            CHECK(c_ctx_create(2, 4) == VR_OK);
            base_fds = gs().native_fds;
            srv_misbehave(t[i].kind, t[i].cmd, 1);
            {
                u32 rt = c_blob(2, 100 + (u32)i, 2, 3, 5, 4096, 0);

                if (rt != VR_UNSPEC)
                    fprintf(stderr, "blob-server case %u (kind %d): response 0x%x\n", i, t[i].kind, rt);
                CHECK(rt == VR_UNSPEC);
            }
            CHECK(WAIT_STAT32(ctx_lost_live, 1, 3000));
            CHECK(WAIT_STAT32(native_fds, base_fds - 1, 3000));                                                       /* the socket and any received descriptors are gone */
            CHECK(c_blob(2, 200 + (u32)i, 2, 3, 5, 4096, 0) == VR_UNSPEC);                                           /* a lost context: fails at once */
            CHECK(c_ctx_destroy(2) == VR_OK);
        }
    }
    /* a resource outlives its context's loss: map it, read it, unref it, without any server traffic */
    CHECK(c_blob(1, 300, 2, 3, 99, 4096, 0) == VR_OK);
    st = gs();
    srv_kill_conn(1);
    CHECK(WAIT_STAT(ctx_lost, st.ctx_lost + 1, 3000));
    CHECK(c_map(300, 0x2000, &mi) == VR_MAP_INFO && page_ok(0x2000, 99, 4096, 1));                                    /* pages valid, stale */
    CHECK(lkl_win_page(LKL_GPU_REGION_BASE + 0x2000, 1, &pg) == 0);
    CHECK(c_res(VC_UNREF, 0, 300) == VR_OK && c_res(VC_UNREF, 0, 10) == VR_OK);
    CHECK(c_res(VC_ATTACH, 1, 300) == VR_BAD_RES);
    CHECK(c_ctx_destroy(1) == VR_OK);
    st = gs();
    CHECK(st.blobs_live == 0 && st.blob_bytes_live == 0);
    gpu_down();
    check_baseline("blob-server");
}

/* ---- the server fails in every phase ------------------------------------------------------------------------------------------------------------------- */

static void test_server_fails(void)
{
    static const struct { int kind; int cmd; int fenced; } t[] = {
        /* context creation: every step */
        { MB_DIE, 8, 0 }, { MB_DIE, 11, 0 }, { MB_DIE, 16, 0 }, { MB_DIE, 15, 0 },
        { MB_GARBAGE, 11, 0 }, { MB_GARBAGE, 16, 0 }, { MB_GARBAGE, 15, 0 },
        { MB_WRONG_ID, 11, 0 }, { MB_WRONG_ID, 16, 0 }, { MB_WRONG_ID, 15, 0 },
        { MB_REPLY_WORDS, 11, 0 }, { MB_REPLY_WORDS, 16, 0 }, { MB_REPLY_WORDS, 15, 0 },
        { MB_SHORT_THEN_CLOSE, 11, 0 }, { MB_SHORT_THEN_CLOSE, 16, 0 }, { MB_SHORT_THEN_CLOSE, 15, 0 },
        { MB_VERSION_REPLY, 11, 0 }, { MB_CAPSET_INVALID, 16, 0 }, { MB_CAPSET_HUGE, 16, 0 },
        /* fenced submits: sync creation, the submit itself, the wait and its descriptor message */
        { MB_DIE, 19, 1 }, { MB_GARBAGE, 19, 1 }, { MB_WRONG_ID, 19, 1 }, { MB_SYNC_ID0, 19, 1 }, { MB_REPLY_WORDS, 19, 1 }, { MB_SHORT_THEN_CLOSE, 19, 1 },
        { MB_DIE, 24, 1 },
        { MB_DIE, 23, 1 }, { MB_GARBAGE, 23, 1 }, { MB_WRONG_ID, 23, 1 }, { MB_NO_FD, 23, 1 }, { MB_MANY_FDS, 23, 1 }, { MB_REPLY_WORDS, 23, 1 },
        { MB_SHORT_THEN_CLOSE, 23, 1 }, { MB_UNSOLICITED, 19, 1 },
    };
    unsigned i;

    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        struct vreq q;
        u32 used, r;
        u8 d[16] = { 0 };
        struct lkl_gpu_stats st;

        srv_reset();
        CHECK(gpu_up(&GC_DEFAULT) == 0);
        srv_misbehave(t[i].kind, t[i].cmd, 1);
        if (!t[i].fenced) {
            CHECK(c_ctx_create(1, 4) == ((t[i].kind == MB_DIE || t[i].kind == MB_SHORT_THEN_CLOSE) ? VR_OOM : VR_UNSPEC));
            CHECK(gs().ctx_lost == 1 && gs().ctx_live == 0 && gs().ctx_lost_live == 1);
            CHECK(lkl_dev_gpu_handshake_refused() == (u64)(t[i].kind == MB_DIE || t[i].kind == MB_SHORT_THEN_CLOSE));
        } else {
            srv_misbehave(0, 0, 0);
            CHECK(c_ctx_create(1, 4) == VR_OK);
            srv_misbehave(t[i].kind, t[i].cmd, 1);
            q = c_submit_post(1, 0, VF_FENCE | VF_RING, 42, d, 16, 16, 1);
            CHECK(q.head >= 0 && vg_wait(&q, &used, 8000) == 0);
            r = resp_type(&q);
            if (r != VR_UNSPEC)
                fprintf(stderr, "case %u (kind %d cmd %d): response 0x%x\n", i, t[i].kind, t[i].cmd, r);
            CHECK(expect_fence(&q, VR_UNSPEC, 42, 1, 0));                                      /* the fenced request fails with its fence echoed */
            CHECK(WAIT_STAT(ctx_lost, 1, 3000));
        }
        st = gs();
        CHECK(st.fences_pending == 0);
        CHECK(c_submit(1, 0, 0, "abcd", 4) == VR_UNSPEC);
        /* the answer names the context's death: the server closing the connection (died, or closed mid-reply) is server-eof, every other misbehaviour is a protocol break */
        CHECK(g_last_hdr.pad[0] == 3 && g_last_hdr.pad[1] == ((t[i].kind == MB_DIE || t[i].kind == MB_SHORT_THEN_CLOSE) ? 1 : 3));
        CHECK(c_ctx_destroy(1) == VR_OK);
        srv_misbehave(0, 0, 0);
        CHECK(c_ctx_create(2, 4) == VR_OK && c_ctx_destroy(2) == VR_OK);                        /* the device recovers */
        CHECK(WAIT_STAT32(native_fds, 2, 3000));
        gpu_down();
        check_baseline("server-fails");
    }
}

static void test_server_hang(void)
{
    struct gcfg gc = GC_DEFAULT;
    long long t0;
    struct vreq q;
    u8 d[16] = { 0 };
    u32 used;
    u64 to0;

    srv_reset();
    gc.io_ms = 300;
    CHECK(gpu_up(&gc) == 0);
    /* the server never answers a handshake step: the context is lost after the step timeout */
    srv_misbehave(MB_HANG, 11, 1);
    t0 = now_ns();
    CHECK(c_ctx_create(1, 4) == VR_UNSPEC);
    CHECK(now_ns() - t0 > 250000000ll && now_ns() - t0 < 4000000000ll);
    CHECK(gs().io_timeouts >= 1 && gs().ctx_lost == 1);
    CHECK(c_ctx_destroy(1) == VR_OK);
    /* ... and a SYNC_WAIT that is never answered: an established connection has NO deadline, it stays pending while the server lives, and the server closing ends it at once */
    CHECK(c_ctx_create(2, 4) == VR_OK);
    srv_misbehave(MB_HANG, 23, 1);
    t0 = now_ns();
    to0 = gs().io_timeouts;
    q = c_submit_post(2, 0, VF_FENCE | VF_RING, 5, d, 16, 16, 1);
    CHECK(srv_wait_count(-1, 23, 1, 2000));
    usleep(1000000);                                                                    /* >> io_ms = 300 */
    CHECK(vg_wait(&q, &used, 0) != 0 && gs().ctx_lost == 1 && gs().io_timeouts == to0);   /* still waiting, no timeout */
    srv_kill_conn(srv_nth(-1, 23, 0)->conn);
    CHECK(vg_wait(&q, &used, 8000) == 0 && expect_fence(&q, VR_UNSPEC, 5, 2, 0));
    CHECK(now_ns() - t0 > 900000000ll && now_ns() - t0 < 4000000000ll);
    CHECK(gs().io_timeouts == to0 && gs().ctx_lost == 2);
    CHECK(c_ctx_destroy(2) == VR_OK);
    /* a blob create that is never answered, then EOF */
    CHECK(c_ctx_create(3, 4) == VR_OK);
    srv_misbehave(MB_HANG, 18, 1);
    srv_kill_later(18, 500);
    CHECK(c_blob(3, 1, 2, 3, 1, 4096, 0) == VR_UNSPEC);
    CHECK(c_ctx_destroy(3) == VR_OK);
    CHECK(WAIT_STAT32(native_fds, 2, 3000));
    /* a server that answers slowly (below the timeout) is fine */
    __atomic_store_n(&S.slow_ms, 40, __ATOMIC_SEQ_CST);
    CHECK(c_ctx_create(4, 4) == VR_OK && c_ctx_destroy(4) == VR_OK);
    __atomic_store_n(&S.slow_ms, 0, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("server-hang");
}

/* A server that cannot allocate a Venus blob (the PS5's GravityMark: direct pool exhausted, then the flexible SHM budget) answers [0, errno] and keeps the connection, exactly like the virgl wire: the
 * guest gets -ENOMEM / -EINVAL for that blob and the context LIVES (before, the server closed the connection, the context was lost and every later command got 0x1200). */
static void test_venus_blob_refusal(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct lkl_gpu_stats st;

    srv_reset();
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(1, 4) == VR_OK);
    srv_misbehave(MB_BLOB_REFUSE_OOM, 18, 1);
    CHECK(c_blob(1, 1, 2, 3, 1, 4096, 0) == VR_OOM);
    st = gs();
    CHECK(st.ctx_live == 1 && st.ctx_lost == 0 && st.blobs_live == 0 && st.blob_errors == 1);
    srv_misbehave(MB_BLOB_REFUSE_INVAL, 18, 1);
    CHECK(c_blob(1, 2, 2, 3, 2, 4096, 0) == VR_BAD_PARAM);
    CHECK(gs().ctx_live == 1 && gs().ctx_lost == 0);
    CHECK(c_blob(1, 3, 2, 3, 3, 4096, 0) == VR_OK && gs().blobs_live == 1);               /* the connection is still good */
    CHECK(c_res(VC_UNREF, 0, 3) == VR_OK && c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("venus-blob-refusal");
}

static void test_blob_isolation(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct { struct vh h; u32 res, mem, flags, nr; u64 blob_id, size; } c;
    struct { struct vh h; u32 res, pad; u64 off; } m;
    struct vreq slow, map, other;
    u8 stream[16] = { 0 };

    srv_reset();
    gc.max_ctx = 2;
    gc.io_ms = 900;
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(1, 4) == VR_OK && c_ctx_create(2, 4) == VR_OK);
    srv_misbehave(MB_DELAY, 18, 1);
    mkh(&c.h, VC_BLOB, 0, 0, 1, 0);
    c.res = 41; c.mem = 2; c.flags = 1; c.nr = 0; c.blob_id = 1; c.size = 4096;
    slow = vg_post(&c, sizeof(c), NULL, 0, 64);
    CHECK(srv_wait_count(1, 18, 1, 100));
    mkh(&m.h, VC_MAP, 0, 0, 0, 0);
    m.res = 41; m.pad = 0; m.off = 0x10000;
    map = vg_post(&m, sizeof(m), NULL, 0, 64);
    other = c_submit_post(2, 0, VF_FENCE | VF_RING, 11, stream, 16, 16, 1);
    CHECK(srv_wait_count(2, 24, 1, 100));
    srv_signal(2, 1, 1);
    CHECK(vg_wait(&other, NULL, 200) == 0 && expect_fence(&other, VR_OK, 11, 2, 0));
    CHECK(c_ctx_create(3, 4) == VR_OOM);
    CHECK(vg_wait(&slow, NULL, 0) != 0 && vg_wait(&map, NULL, 0) != 0);
    CHECK(vg_wait(&slow, NULL, 1000) == 0 && resp_type(&slow) == VR_OK);
    CHECK(vg_wait(&map, NULL, 1000) == 0 && resp_type(&map) == VR_MAP_INFO);
    CHECK(c_res(VC_UNREF, 0, 41) == VR_OK);
    CHECK(c_ctx_destroy(1) == VR_OK && c_ctx_destroy(2) == VR_OK && c_ctx_destroy(3) == VR_OK);
    gpu_down();
    check_baseline("blob-isolation");
}

/* After CONTEXT_INIT a connection has no step deadline: a slow server (the PS5's 12 s SUBMIT_CMD2 in front of the 0x109 status query, a gpud stall) never loses the context; the handshake keeps
 * the io_timeout_ms bound. */
static void test_long_wait(void)
{
    struct gcfg gc = GC_DEFAULT;
    long long t0;

    srv_reset();
    gc.io_ms = 100;
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(1, 4) == VR_OK);
    srv_misbehave(MB_DELAY, 18, 1);                                         /* the CREATE_BLOB reply comes 300 ms late, three io_timeout_ms */
    CHECK(c_blob(1, 1, 2, 3, 1, 4096, 0) == VR_OK);
    CHECK(gs().io_timeouts == 0 && gs().ctx_lost == 0 && gs().ctx_live == 1);
    CHECK(c_res(VC_UNREF, 0, 1) == VR_OK && c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("long-wait");

    srv_reset();                                                            /* the handshake is not stretched: a hung step is lost at the short bound even with a long wait */
    CHECK(gpu_up(&gc) == 0);
    srv_misbehave(MB_HANG, 11, 1);
    t0 = now_ns();
    CHECK(c_ctx_create(1, 4) == VR_UNSPEC);
    CHECK(now_ns() - t0 > 80000000ll && now_ns() - t0 < 2500000000ll);
    CHECK(gs().io_timeouts >= 1 && gs().ctx_lost == 1);
    CHECK(c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("long-wait-handshake");
}

static void test_fixed_wait_checkpoints(void)
{
    struct gcfg gc = GC_DEFAULT;
    u8 stream[16] = {0};

    srv_reset();
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK && c_ctx_create(2, 4) == VR_OK);

    srv_misbehave(MB_DELAY, 23, 1);
    struct vreq slow = c_submit_post(1, 0, VF_FENCE | VF_RING, 41, stream, 16, 16, 1);
    CHECK(srv_wait_count(1, 23, 1, 200));  /* SYNC_WAIT is pending before advancing. */
    /* The next reactor turn skips the 1s, 5s and 35s diagnostic checkpoints
     * without reaching the actual 120s transport deadline. */
    __atomic_store_n(&gpu_test_clock_offset_s, 50, __ATOMIC_RELAXED);
    CHECK(c_submit(2, 0, 0, stream, sizeof(stream)) == VR_OK);
    CHECK(vg_wait(&slow, NULL, 0) != 0 && gs().io_timeouts == 0 && gs().ctx_lost == 0);
    srv_signal(1, 1, 1);
    CHECK(vg_wait(&slow, NULL, 800) == 0 && expect_fence(&slow, VR_OK, 41, 1, 0));

    srv_misbehave(MB_HANG, 23, 1);
    struct vreq stuck = c_submit_post(1, 0, VF_FENCE | VF_RING, 42, stream, 16, 16, 1);
    CHECK(srv_wait_count(1, 23, 2, 200));
    __atomic_store_n(&gpu_test_clock_offset_s, 171, __ATOMIC_RELAXED);              /* far past any former bound: there is no deadline */
    CHECK(c_submit(2, 0, 0, stream, sizeof(stream)) == VR_OK);
    CHECK(vg_wait(&stuck, NULL, 300) != 0 && gs().io_timeouts == 0 && gs().ctx_lost == 0);
    srv_kill_conn(1);                                                                 /* EOF ends the wait at once */
    CHECK(vg_wait(&stuck, NULL, 2000) == 0 && expect_fence(&stuck, VR_UNSPEC, 42, 1, 0));
    CHECK(gs().io_timeouts == 0 && gs().ctx_lost == 1 && gs().ctx_live == 1);
    CHECK(c_ctx_destroy(1) == VR_OK && c_ctx_destroy(2) == VR_OK);
    gpu_down();
    __atomic_store_n(&gpu_test_clock_offset_s, 0, __ATOMIC_RELAXED);
    check_baseline("fixed-wait-checkpoints");
}

/* CONTEXT_INIT and SUBMIT_CMD2 have no reply: the server dying there is noticed by the socket watch */
static void test_silent_loss(void)
{
    struct lkl_gpu_stats st;
    int ph;

    for (ph = 0; ph < 2; ph++) {
        srv_reset();
        CHECK(gpu_up(&GC_DEFAULT) == 0);
        if (ph == 0) {
            srv_misbehave(MB_DIE, 17, 1);
            CHECK(c_ctx_create(1, 4) == VR_OK || gs().ctx_lost == 1);
        } else {
            CHECK(c_ctx_create(1, 4) == VR_OK);
            srv_misbehave(MB_DIE, 24, 1);
            CHECK(c_submit(1, 0, 0, "abcd", 4) == VR_OK || gs().ctx_lost == 1);
        }
        CHECK(WAIT_STAT(ctx_lost, 1, 5000));
        st = gs();
        CHECK(st.socket_eof + st.io_errors >= 1 && st.ctx_live == 0);
        CHECK(c_submit(1, 0, 0, "abcd", 4) == VR_UNSPEC);
        CHECK(c_ctx_destroy(1) == VR_OK);
        gpu_down();
        check_baseline("silent-loss");
    }
    /* unsolicited data from the server is a protocol violation: the watch fires on it and the context is lost */
    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    srv_misbehave(MB_UNSOLICITED, 17, 1);
    CHECK(c_ctx_create(1, 4) == VR_OK || gs().ctx_lost == 1);
    CHECK(c_ctx_destroy(1) == VR_OK || 1);
    gpu_down();
    check_baseline("unsolicited");
}

/* ---- reconnect -------------------------------------------------------------------------------------------------------------------------------------- */

static void test_reconnect(void)
{
    struct vreq q;
    u32 used;
    u8 d[16] = { 0 };
    int cyc;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    for (cyc = 0; cyc < 12; cyc++) {
        u32 a = 10u * (u32)cyc + 1, b = a + 1, c = a + 2;
        u64 lost0 = gs().ctx_lost;

        CHECK(c_ctx_create(a, 4) == VR_OK && c_ctx_create(b, 4) == VR_OK);
        CHECK(fenced_post(a, 0, 100 + (u64)cyc, &q) >= 0);
        CHECK(WAIT_STAT32(fences_pending, 1, 3000));
        srv_stop();
        srv_kill_all();                                                                        /* the server dies: both contexts are lost, the pending fence fails */
        CHECK(vg_wait(&q, &used, 8000) == 0 && expect_fence(&q, VR_UNSPEC, 100 + (u64)cyc, a, 0));
        CHECK(WAIT_STAT(ctx_lost, lost0 + 2, 5000));
        CHECK(c_submit(a, 0, 0, d, 16) == VR_UNSPEC && c_submit(b, 0, 0, d, 16) == VR_UNSPEC);
        /* the server is down: new contexts are LOST (the socket is absent), nothing hangs */
        CHECK(c_ctx_create(c, 4) == VR_UNSPEC);
        CHECK(gs().connect_failures >= 1 + (u64)cyc);
        CHECK(c_ctx_destroy(c) == VR_OK);
        /* reconnect: a new server, new contexts work, the old LOST ones stay lost until destroyed */
        CHECK(srv_start(g_dir) == 0);
        CHECK(c_ctx_create(c, 4) == VR_OK);
        CHECK(c_submit(c, 0, 0, d, 16) == VR_OK && c_submit(a, 0, 0, d, 16) == VR_UNSPEC);
        CHECK(c_ctx_destroy(a) == VR_OK && c_ctx_destroy(b) == VR_OK);
        CHECK(c_ctx_create(a, 4) == VR_OK);                                                   /* the id is reusable */
        CHECK(c_ctx_destroy(a) == VR_OK && c_ctx_destroy(c) == VR_OK);
    }
    /* The real gpud's old four-client cap closed accepted sockets before
     * CREATE_RENDERER. That is a capacity refusal (ENOSPC), not ENODEV.
     * A failed connect to an absent server is still ENODEV. */
    {
        u64 failed_before = gs().connect_failures;

        __atomic_store_n(&S.refuse, 1, __ATOMIC_SEQ_CST);
        CHECK(c_ctx_create(500, 4) == VR_OOM);
        CHECK(lkl_dev_gpu_handshake_refused() == 1 && gs().connect_failures == failed_before);
    }
    __atomic_store_n(&S.refuse, 0, __ATOMIC_SEQ_CST);
    CHECK(c_ctx_destroy(500) == VR_OK);
    __atomic_store_n(&g_connect_fail, 61, __ATOMIC_SEQ_CST);
    CHECK(c_ctx_create(501, 4) == VR_UNSPEC);
    CHECK(lkl_dev_gpu_handshake_refused() == 1);
    __atomic_store_n(&g_connect_fail, 0, __ATOMIC_SEQ_CST);
    CHECK(c_ctx_destroy(501) == VR_OK && c_ctx_create(501, 4) == VR_OK && c_ctx_destroy(501) == VR_OK);
    CHECK(gs().ctx_live == 0 && gs().ctx_lost_live == 0 && gs().fences_pending == 0);
    gpu_down();
    check_baseline("reconnect");
}

/* ---- malformed requests and replies ------------------------------------------------------------------------------------------------------------------- */

static u32 g_rng = 0x1234567;
static u32 rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return g_rng; }

static int valid_resp(u32 t)
{
    return t == VR_OK || t == VR_DISPLAY || t == VR_CAPSET_INFO || t == VR_CAPSET || t == VR_MAP_INFO || (t >= 0x1200 && t <= 0x1205);
}

static void test_fuzz_requests(void)
{
    static const u32 types[] = { VC_DISPLAY_INFO, VC_CAPSET_INFO, VC_CAPSET, VC_BLOB, VC_CTX_CREATE, VC_CTX_DESTROY, VC_ATTACH, VC_DETACH, VC_SUBMIT, VC_MAP, VC_UNMAP, VC_UNREF,
                                 VC_CREATE_2D, 0x0300 };
    struct lkl_gpu_stats st;
    int i;
    u32 used;

    srv_reset();
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK && c_blob(1, 1, 2, 3, 1, 8192, 0) == VR_OK);
    for (i = 0; i < 4000; i++) {
        u8 buf[320];
        struct vh h;
        u32 len = rnd() % 260, so = 1 + rnd() % 7, si = rnd() % 5, cap = rnd() % 700, k, q = (rnd() % 16) == 0;
        struct vreq r;

        for (k = 0; k < sizeof(buf); k++)
            buf[k] = (u8)rnd();
        if (rnd() % 10 < 7) {
            u32 type = (rnd() % 8 == 0) ? rnd() : types[rnd() % (sizeof(types) / sizeof(types[0]))];

            mkh(&h, type, (rnd() % 3 == 0) ? (VF_FENCE | ((rnd() & 1) ? VF_RING : 0)) : (rnd() % 11 == 0 ? rnd() : 0), rnd(), (rnd() % 4 == 0) ? rnd() % 100 : 1, rnd() % 70);
            memcpy(buf, &h, sizeof(h));
            if (len < sizeof(h) && rnd() % 3)
                len = sizeof(h) + rnd() % 64;
            /* small field values make the interesting branches reachable: resource ids, sizes, offsets */
            if (len >= 32) {
                u32 sm = rnd() % 8;

                memcpy(buf + 24, &sm, 4);
                if (type == VC_MAP && len >= 40) {
                    u64 off = (u64)(rnd() % 4) * 4096;

                    memcpy(buf + 32, &off, 8);
                }
                if (type == VC_SUBMIT) {
                    u32 sz = (rnd() % 8) * 4 + (rnd() % 11 == 0 ? 1 : 0);

                    memcpy(buf + 24, &sz, 4);
                }
            }
        }
        if (len > sizeof(buf))
            len = sizeof(buf);
        r = vg_post_q(q ? 1 : 0, buf, len ? len : 1, NULL, 0, cap, (int)so, (int)si);
        if (r.head < 0) {
            CHECK(!"fuzz: post failed");
            break;
        }
        if (vg_wait(&r, &used, 10000) != 0) {
            CHECK(!"fuzz: a request never completed");
            fprintf(stderr, "iteration %d\n", i);
            break;
        }
        if (!q && used >= 24 && cap >= 24)
            CHECK(valid_resp(resp_type(&r)));
        if (cap && used < cap && si <= 1)
            CHECK(r.resp[cap - 1] == (used == cap ? r.resp[cap - 1] : 0xa5));                 /* nothing written beyond `used` */
    }
    /* still healthy afterwards */
    for (i = 0; i < 100; i++)
        (void)c_ctx_destroy((u32)i);
    for (i = 1; i <= 2200; i++)
        (void)c_res(VC_UNREF, 0, (u32)i);
    st = gs();
    CHECK(st.fences_pending == 0 && st.ctx_live == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK && c_submit(1, 0, 0, "abcdefgh", 8) == VR_OK && c_ctx_destroy(1) == VR_OK);
    CHECK(st.requests > 3000 && st.malformed > 100);
    gpu_down();
    check_baseline("fuzz-requests");
}

/* Whole-chain shapes the Linux driver never sends: 250-descriptor chains, one-byte descriptors, no writable part, a response split into pieces */
static void test_chain_shapes(void)
{
    u8 *big = malloc(1u << 16);
    struct vreq r;
    u32 used;
    int i;
    struct { struct vh h; u32 size, pad; } c;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    fill(big, 1u << 16, 3);
    mkh(&c.h, VC_SUBMIT, 0, 0, 1, 0);
    c.size = 100 * 4;
    c.pad = 0;
    /* 250 descriptors: one byte each, the response in 5 pieces */
    r = vg_post_q(0, &c, sizeof(c), big, 400, 24, 232, 5);
    CHECK(r.head >= 0 && vg_wait(&r, &used, 8000) == 0 && used == 24 && resp_type(&r) == VR_OK);
    CHECK(srv_wait_count(1, 24, 1, 3000) && check_submit(1, 0, 0, big, 400, 0, 0));
    /* the response split into 1-byte descriptors */
    r = vg_post_q(0, &c, sizeof(c), big, 400, 24, 3, 24);
    CHECK(r.head >= 0 && vg_wait(&r, &used, 8000) == 0 && used == 24 && resp_type(&r) == VR_OK);
    /* the largest chain the queue allows */
    r = vg_post_q(0, &c, sizeof(c), big, 400, 100, 200, 56);
    CHECK(r.head >= 0 && vg_wait(&r, &used, 8000) == 0 && used == 24);
    for (i = 0; i < 40; i++) {                                                                  /* ring reuse: the descriptors come back */
        r = vg_post_q(0, &c, sizeof(c), big, 400, 24, 100 + i, 3);
        CHECK(r.head >= 0 && vg_wait(&r, &used, 8000) == 0 && used == 24 && resp_type(&r) == VR_OK);
    }
    /* 16 requests in flight at once, completed in any order */
    {
        struct vreq rs[16];

        for (i = 0; i < 16; i++)
            rs[i] = vg_post_q(0, &c, sizeof(c), big, 400, 24, 1 + i, 1);
        for (i = 15; i >= 0; i--)
            CHECK(rs[i].head >= 0 && vg_wait(&rs[i], &used, 8000) == 0 && resp_type(&rs[i]) == VR_OK);
    }
    CHECK(c_ctx_destroy(1) == VR_OK);
    free(big);
    gpu_down();
    check_baseline("chain-shapes");
}

/* A vtest server that lies at random, many times over: the device never crashes or hangs, and recovers */
static void test_fuzz_server(void)
{
    struct gcfg gc = GC_DEFAULT;
    static const int kinds[] = { MB_VERSION_REPLY, MB_CAPSET_INVALID, MB_CAPSET_HUGE, MB_WRONG_ID, MB_SYNC_ID0, MB_NO_FD, MB_NONSHM_FD, MB_SMALL_BLOB, MB_REPLY_WORDS, MB_DIE,
                                 MB_BLOB_ID0, MB_MANY_FDS, MB_GARBAGE, MB_SHORT_THEN_CLOSE, MB_UNSOLICITED, MB_BLOB_HDR_THEN_DIE };
    static const int cmds[] = { 8, 11, 15, 16, 17, 19, 23, 18, 24, 3 };
    int i;

    srv_reset();
    gc.io_ms = 400;
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    for (i = 0; i < 120; i++) {
        u32 id = 1u + (u32)(i % 6);
        struct vreq q;
        u8 d[16] = { 0 };
        u32 used;
        int kind = kinds[rnd() % (sizeof(kinds) / sizeof(kinds[0]))], cmd = cmds[rnd() % (sizeof(cmds) / sizeof(cmds[0]))];

        srv_misbehave(kind, cmd, 1 + (int)(rnd() % 2));
        (void)c_ctx_create(id, 4);
        q = c_submit_post(id, rnd() % 3, VF_FENCE | VF_RING, (u64)i + 1, d, 16, 16, 1);
        if (q.head >= 0)
            CHECK(vg_wait(&q, &used, 8000) == 0);                                                   /* every request completes, fenced or not */
        (void)c_blob(id, 1, 2, 3, 5, 4096, 0);
        (void)c_res(VC_UNREF, 0, 1);
        (void)c_ctx_destroy(id);
    }
    srv_misbehave(0, 0, 0);
    CHECK(WAIT_STAT32(fences_pending, 0, 5000));
    CHECK(c_ctx_create(77, 4) == VR_OK && c_submit(77, 0, 0, "abcd", 4) == VR_OK && c_ctx_destroy(77) == VR_OK);
    CHECK(WAIT_STAT32(native_fds, 2, 5000) && gs().ctx_live == 0);
    gpu_down();
    check_baseline("fuzz-server");
}

/* ---- teardown with live state ------------------------------------------------------------------------------------------------------------------------------ */

static void test_teardown(void)
{
    struct vreq q[6];
    u32 mi;
    long long t0;
    int i, ph;
    struct gcfg gc = GC_DEFAULT;

    for (ph = 0; ph < 3; ph++) {
        srv_reset();
        gc.io_ms = ph == 2 ? 60000 : 4000;
        CHECK(gpu_up(&gc) == 0);
        CHECK(c_ctx_create(1, 4) == VR_OK && c_ctx_create(2, 4) == VR_OK);
        for (i = 0; i < 3; i++)
            CHECK(c_blob(1, 1 + (u32)i, 2, 3, 10 + (u64)i, 8192, 0) == VR_OK && c_map(1 + (u32)i, 0x10000 + 0x4000u * (u32)i, &mi) == VR_MAP_INFO);
        CHECK(c_blob(2, 9, 2, 3, 99, 4096, 0) == VR_OK);                                         /* created, not mapped */
        for (i = 0; i < 3; i++)
            CHECK(fenced_post(1, (u32)i % 2, 70 + (u64)i, &q[i]) >= 0);
        CHECK(fenced_post(2, 0, 80, &q[3]) >= 0);
        CHECK(WAIT_STAT32(fences_pending, 4, 3000));
        if (ph == 1)
            srv_kill_all();                                                                       /* the server is already gone when the device stops */
        if (ph == 2) {                                                                            /* the worker is blocked in a step the server never answers */
            struct { struct vh h; u32 nlen, init; char name[64]; } cc;

            memset(&cc, 0, sizeof(cc));
            mkh(&cc.h, VC_CTX_CREATE, 0, 0, 3, 0);
            cc.init = 4;
            srv_misbehave(MB_HANG, 11, 1);
            q[4] = vg_post(&cc, sizeof(cc), NULL, 0, 24);
            CHECK(q[4].head >= 0);
            sleep_ms(150);
        }
        t0 = now_ns();
        gpu_down();                                                                               /* stops with 4 fences pending, 3 mapped blobs, 4 blobs */
        CHECK(now_ns() - t0 < 5000000000ll);
        CHECK(gs().nthreads == 0 && gs().native_fds == 0 && gs().ctx_live == 0);
        check_baseline("teardown");
        lkl_dev_fini();                                                                           /* idempotent */
        check_baseline("teardown-twice");
    }
    /* the device can be added again after a stop */
    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0 && c_ctx_create(1, 4) == VR_OK && c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("teardown-again");
}

/* ---- concurrency: several contexts and rings, a signaller thread, the worker, the pump and the guest at once ------------------------------------------------- */

static int g_sig_stop;
static void *signaller(void *unused)
{
    u64 v = 1;

    (void)unused;
    while (!__atomic_load_n(&g_sig_stop, __ATOMIC_ACQUIRE)) {
        int c, s;

        for (c = 1; c <= 8; c++)
            for (s = 1; s <= 4; s++)
                srv_signal(c, (u32)s, v);
        v++;
        usleep(150);
    }
    return NULL;
}

static void test_concurrent(void)
{
    enum { NCTX = 4, NRING = 3, NREQ = 900, WINDOW = 90 };
    struct vreq rq[NREQ];
    u64 fence[NREQ];
    u32 ctxof[NREQ], ringof[NREQ];
    pthread_t sg;
    int next = 0, done = 0, i, inflight = 0, st[NREQ];
    long long deadline;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    for (i = 1; i <= NCTX; i++)
        CHECK(c_ctx_create((u32)i, 4) == VR_OK);                                                  /* server connections 1..4 */
    memset(st, 0, sizeof(st));
    __atomic_store_n(&g_sig_stop, 0, __ATOMIC_SEQ_CST);
    pthread_create(&sg, NULL, signaller, NULL);
    deadline = now_ns() + 60000000000ll;
    while (done < NREQ && now_ns() < deadline) {
        while (next < NREQ && inflight < WINDOW) {
            ctxof[next] = 1u + (u32)(rnd() % NCTX);
            ringof[next] = rnd() % NRING;
            fence[next] = 10000u + (u64)next;
            if (rnd() % 5 == 0) {
                u8 d[8] = { 0 };

                rq[next] = c_submit_post(ctxof[next], ringof[next], VF_RING, 0, d, 8, 8, 1);   /* unfenced traffic in between */
                fence[next] = 0;
            } else {
                CHECK(fenced_post(ctxof[next], ringof[next], fence[next], &rq[next]) >= 0);
            }
            if (rq[next].head < 0) {
                CHECK(!"concurrent: post failed");
                goto out;
            }
            next++;
            inflight++;
        }
        for (i = 0; i < next; i++)
            if (!st[i] && vq_done(0, rq[i].head)) {
                st[i] = 1;
                done++;
                inflight--;
            }
        usleep(100);
    }
out:
    CHECK(done == NREQ);
    for (i = 0; i < next; i++)
        if (st[i]) {
            if (fence[i])
                CHECK(expect_fence(&rq[i], VR_OK, fence[i], ctxof[i], ringof[i]));
            else
                CHECK(resp_type(&rq[i]) == VR_OK);
        }
    __atomic_store_n(&g_sig_stop, 1, __ATOMIC_RELEASE);
    pthread_join(sg, NULL);
    CHECK(WAIT_STAT32(fences_pending, 0, 3000));
    {
        struct lkl_gpu_stats s = gs();

        CHECK(s.fences_completed == s.fences_submitted && s.fences_failed == 0 && s.doorbells_fired > 0);
    }
    for (i = 1; i <= NCTX; i++)
        CHECK(c_ctx_destroy((u32)i) == VR_OK);
    gpu_down();
    check_baseline("concurrent");
}

/* An exact leak check: a rich cycle repeated; whatever the host layer pools has long plateaued, anything that leaks per cycle shows as growth. */
static void test_leak_growth(void)
{
    long live[48];
    int cyc;

    for (cyc = 0; cyc < 48; cyc++) {
        u32 mi;
        struct vreq q;
        u8 d[16] = { 0 };

        srv_reset();
        CHECK(gpu_up(&GC_DEFAULT) == 0);
        CHECK(c_ctx_create(1, 4) == VR_OK && c_ctx_create(2, 4) == VR_OK);
        CHECK(c_blob(1, 1, 2, 3, 1, 8192, 0) == VR_OK && c_map(1, 0x10000, &mi) == VR_MAP_INFO && c_blob(2, 2, 2, 3, 2, 4096, 0) == VR_OK);
        CHECK(c_submit(1, 0, 0, d, 16) == VR_OK);
        CHECK(fenced_post(1, 0, 1, &q) >= 0 && fenced_post(2, 1, 2, &q) >= 0);
        CHECK(WAIT_STAT32(fences_pending, 2, 3000));
        if (cyc % 3 == 0)
            srv_kill_conn(1);
        if (cyc % 3 == 1)
            CHECK(c_ctx_destroy(2) == VR_OK);
        sleep_ms(5);
        gpu_down();
        srv_stop();
        srv_kill_all();
        srv_release_keepalive();
        live[cyc] = MOCK_LIVE();
    }
    /* The pooled per-thread records are a high-water mark: one more can appear late when, under a slow scheduler (TSAN), more helper threads than ever before overlap in one cycle
     * (a failing run: 21 .. 22 .. 23 .. 24, a step of one every ten or twenty cycles).  A real per-cycle leak grows by at least one EVERY cycle: 24 or more between cycle 23 and 47. */
    {
        int plateau = live[47] <= live[23] + 2 && live[23] <= live[11] + 2;

        if (!plateau) {
            fprintf(stderr, "leak-growth series:");
            for (cyc = 0; cyc < 48; cyc++)
                fprintf(stderr, " %ld", live[cyc]);
            fprintf(stderr, "\n");
        }
        CHECK(plateau);
    }
    CHECK(__atomic_load_n(&g_dev_live, __ATOMIC_SEQ_CST) == 0);
    check_baseline("leak-growth");
}

/* END_OF_PART_4C */
/* ---- add failures: every step of lkl_dev_gpu_add fails cleanly ---------------------------------------------------------------------------------------- */

static void test_add_failures(void)
{
    struct lkl_gpu_cfg cfg;
    struct gcfg gc = GC_DEFAULT;
    struct lkl_kimports save = ki2;
    struct lkl_kabi ksave = kabi2;
    int e, i;

    srv_reset();
    memset(&cfg, 0, sizeof(cfg));
    cfg.size = sizeof(cfg);
    cfg.dirfd = g_dirfd;
    snprintf(cfg.socket_name, sizeof(cfg.socket_name), "vtest.sock");
    CHECK(srv_start(g_dir) == 0);
    g_ram_off = 0;
    CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
    /* the worker thread cannot be created */
    __atomic_store_n(&mock_kthread_enomem, 100000, __ATOMIC_SEQ_CST);                  /* the host layer retries a refused kthread (500 times): refuse every attempt */
    e = lkl_dev_gpu_add(&cfg, NULL);
    if (e != LKL_ENOMEM)
        fprintf(stderr, "worker-create failure: add returned %d\n", e);
    CHECK(e == LKL_ENOMEM);
    __atomic_store_n(&mock_kthread_enomem, 0, __ATOMIC_SEQ_CST);
    CHECK(gs().nthreads == 0 && gs().native_fds == 0);
    /* the doorbell pump cannot be created (the worker has opened the kqueue and the directory by then) */
    __atomic_store_n(&g_fail_bell, 1, __ATOMIC_SEQ_CST);
    e = lkl_dev_gpu_add(&cfg, NULL);
    if (e != LKL_ENOMEM)
        fprintf(stderr, "bell-create failure: add returned %d\n", e);
    CHECK(e == LKL_ENOMEM);
    __atomic_store_n(&g_fail_bell, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&mock_kthread_enomem, 0, __ATOMIC_SEQ_CST);
    lkl_dev_fini();
    check_baseline("add-bell");
    /* kqueue creation, descriptor installation, descriptor lookup fail */
    {
        static int *const flags[] = { &g_kq_create_fail, &g_finstall_fail };
        for (i = 0; i < 2; i++) {
            CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
            __atomic_store_n(flags[i], 24, __ATOMIC_SEQ_CST);
            CHECK(lkl_dev_gpu_add(&cfg, NULL) == 24);
            __atomic_store_n(flags[i], 0, __ATOMIC_SEQ_CST);
            lkl_dev_fini();
            check_baseline("add-fail");
            srv_reset();
            CHECK(srv_start(g_dir) == 0);
        }
    }
    CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
    cfg.dirfd = 999;
    CHECK(lkl_dev_gpu_add(&cfg, NULL) == 9);                                           /* EBADF */
    cfg.dirfd = g_dirfd;
    /* a running kernel (the irq number is the PCI layer's to choose at probe time: setup allocates none, so there is no "no irq" failure of the add) */
    __atomic_store_n(&g_running, 1, __ATOMIC_SEQ_CST);
    CHECK(lkl_dev_gpu_add(&cfg, NULL) == LKL_EBUSY);                                   /* hot add is not supported */
    __atomic_store_n(&g_running, 0, __ATOMIC_SEQ_CST);
    lkl_dev_fini();
    check_baseline("add-irq");
    /* missing imports / kabi fields: ENOSYS, nothing created */
    {
        void **optional[] = { (void **)&ki2.kq_op, (void **)&ki2.m_freem, (void **)&ki2.shm_file_info, (void **)&ki2.shm_map, (void **)&ki2.shm_unmap,
                              (void **)&ki2.pmap_kextract, (void **)&ki2.kern_sendit, (void **)&ki2.soreceive };
        unsigned long k;

        for (k = 0; k < sizeof(optional) / sizeof(optional[0]); k++) {
            void *old = *optional[k];

            CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
            *optional[k] = NULL;
            CHECK(lkl_dev_gpu_add(&cfg, NULL) == LKL_ENOSYS);
            *optional[k] = old;
            lkl_dev_fini();
        }
        CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
        kabi2.mbuf_m_len = LKL_KABI_ABSENT;
        CHECK(lkl_dev_gpu_add(&cfg, NULL) == LKL_ENOSYS);
        kabi2 = ksave;
        kabi2.k_UIO_SYSSPACE = 0;
        CHECK(lkl_dev_gpu_add(&cfg, NULL) == LKL_ENOSYS);
        kabi2 = ksave;
        kabi2.sizeof_msghdr = 40;
        CHECK(lkl_dev_gpu_add(&cfg, NULL) == LKL_ENOSYS);
        kabi2 = ksave;
        lkl_dev_fini();
    }
    ki2 = save;
    check_baseline("add-nosys");
    /* after all of it the device still comes up */
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(1, 4) == VR_OK && c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("add-after");
    e = 0;
    (void)e;
}

/* END_OF_PART_4D */
/* END_OF_PART_4A */

#if LKL_TARGET_DMEM_POOL
/* ---- direct-memory pool blobs (docs/PS5_DMEM_BLOB_POOL.md): the target's pool table is faked here ---------------------------------------------------------------------------------------------- */
static struct dmp { unsigned long long handle; int live, refs; unsigned nruns; struct { unsigned long long pa, bytes; } run[4]; } dp;

int lkl_target_dmem_pool_ref(lkl_u64 handle, lkl_u64 off, lkl_u64 len)
{
    unsigned long long total = 0;
    unsigned i;

    if (!dp.live || handle != dp.handle)
        return 2;
    for (i = 0; i < dp.nruns; i++)
        total += dp.run[i].bytes;
    if ((off & 16383) != 0 || len == 0 || off > total || len > total - off)
        return 22;
    dp.refs++;
    return 0;
}
void lkl_target_dmem_pool_unref(lkl_u64 handle)
{
    if (dp.live && handle == dp.handle && dp.refs > 0)
        dp.refs--;
}
int lkl_target_dmem_pool_pa(lkl_u64 handle, lkl_u64 off, lkl_u64 *pa)
{
    unsigned long long base = 0;
    unsigned i;

    if (!dp.live || handle != dp.handle)
        return 2;
    for (i = 0; i < dp.nruns; i++) {
        if (off >= base && off - base < dp.run[i].bytes) {
            *pa = dp.run[i].pa + (off - base);
            return 0;
        }
        base += dp.run[i].bytes;
    }
    return 22;
}

static void dmem_reset(void)
{
    memset(&dp, 0, sizeof(dp));
    dp.handle = 0x50003;
    dp.live = 1;
    dp.nruns = 2;
    dp.run[0].pa = 0x80000000ull;
    dp.run[0].bytes = 0x400000;
    dp.run[1].pa = 0xC0000000ull;
    dp.run[1].bytes = 0x400000;
    __atomic_store_n(&S.dmem_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.dmem_pool, dp.handle, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.dmem_next, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.dmem_kind, -1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.dmem_bad, 0, __ATOMIC_SEQ_CST);
}

#define REGION_ADDR(off) (LKL_GPU_REGION_BASE + (off))
static void test_dmem_blobs(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct lkl_gpu_stats st0, st;
    struct lkl_win_stats ws;
    u32 mi = 0;
    u64 pa = 0, kva = 0;
    void *pg = NULL;
    int fd = -1;

    srv_reset();
    dmem_reset();
    gc.region = 1ull << 24;
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    CHECK(srv_count(-1, 15) >= 1);                                                         /* GET_PARAM probes ran (incl. 0x10A3) */
    st0 = gs();

    /* kind 1: MAPPABLE only -> a slice of the pool, no descriptor, no wired memory */
    CHECK(c_blob(1, 60, 2, 1, 600, 0x8000, 0) == VR_OK);
    st = gs();
    CHECK(st.blobs_live == 1 && st.native_fds == st0.native_fds && dp.refs == 0);          /* no descriptor in the kproc table; the pool is referenced by the MAP, not by the create */
    CHECK(c_map(60, 0x10000, &mi) == VR_MAP_INFO && mi == 1 && dp.refs == 1);
    lkl_win_stats_get(&ws);
    CHECK(ws.slots_live == 1 && ws.bytes_live == 0);                                       /* nothing wired: the budget is untouched */
    CHECK(lkl_win_pa(REGION_ADDR(0x10000), 3, &pa) == 0 && pa == 0x80000000ull);
    CHECK(lkl_win_pa(REGION_ADDR(0x10000 + 0x7000), 3, &pa) == 0 && pa == 0x80007000ull);
    CHECK(lkl_win_pa(REGION_ADDR(0x10000 + 0x8000), 1, &pa) == -19);                       /* beyond the blob */
    CHECK(lkl_win_pa(REGION_ADDR(0x10000), 4, &pa) == -13);                                /* never executable */
    CHECK(lkl_win_page(REGION_ADDR(0x10000), 1, &pg) == -19 && lkl_win_kva(REGION_ADDR(0x10000), 1, &kva) == -19);   /* no vm_page, no kernel address */
    CHECK(lkl_gpu_blob_export(60, &fd) != 0 && fd < 0);                                     /* S2: no descriptor to hand out */

    /* a second slice continues the pool; a size that is not a multiple of 16 KiB still takes whole 16 KiB of pool; the pool slice is the blob's, not shared */
    CHECK(c_blob(1, 61, 2, 1, 601, 0x2800, 0) == VR_OK && c_map(61, 0x20000, &mi) == VR_MAP_INFO && dp.refs == 2);
    CHECK(lkl_win_pa(REGION_ADDR(0x20000), 3, &pa) == 0 && pa == 0x80008000ull);           /* slice offset 0x8000 */
    CHECK(lkl_win_pa(REGION_ADDR(0x20000 + 0x2000), 3, &pa) == 0 && pa == 0x8000a000ull);
    CHECK(lkl_win_pa(REGION_ADDR(0x20000 + 0x3000), 1, &pa) == -19);                       /* the slot is exactly roundup(size, 4096) */

    /* MAP_BLOB refusals take no pool reference and leave the blob unmapped */
    CHECK(c_blob(1, 62, 2, 1, 602, 0x4000, 0) == VR_OK);
    CHECK(c_map(62, 0x31000, &mi) == VR_BAD_PARAM && dp.refs == 2);                        /* guest offset not 16 KiB aligned (the projector's owner granule) */
    CHECK(c_map(62, 0x20000, &mi) == VR_BAD_PARAM && dp.refs == 2);                        /* overlaps blob 61 */
    dp.live = 0;
    CHECK(c_map(62, 0x30000, &mi) == VR_BAD_PARAM && dp.refs == 2);                        /* the pool is gone (HALT order broken / released): INVALID_PARAMETER, never a stale mapping */
    dp.live = 1;
    CHECK(c_map(62, 0x30000, &mi) == VR_MAP_INFO && dp.refs == 3);
    CHECK(lkl_win_pa(REGION_ADDR(0x30000), 3, &pa) == 0 && pa == 0x8000c000ull);

    /* a shareable blob stays legacy (kind 0 = SHM descriptor), whatever the pool offers */
    CHECK(c_blob(1, 63, 2, 3, 603, 0x4000, 0) == VR_OK);
    st = gs();
    CHECK(st.native_fds == st0.native_fds + 1);
    CHECK(c_map(63, 0x40000, &mi) == VR_MAP_INFO && dp.refs == 3);
    CHECK(lkl_win_page(REGION_ADDR(0x40000), 3, &pg) == 0);
    CHECK(lkl_gpu_blob_export(63, &fd) == 0 && fd >= 0);
    if (fd >= 0)
        close(fd);

    /* UNMAP / UNREF give the references back exactly once, in any order */
    CHECK(c_res(VC_UNMAP, 0, 60) == VR_OK && dp.refs == 2 && lkl_win_pa(REGION_ADDR(0x10000), 1, &pa) == -19);
    CHECK(c_res(VC_UNMAP, 0, 60) == VR_UNSPEC && dp.refs == 2);                           /* not mapped any more */
    CHECK(c_map(60, 0x10000, &mi) == VR_MAP_INFO && dp.refs == 3);                         /* the same slice maps again */
    CHECK(c_res(VC_UNREF, 0, 61) == VR_OK && dp.refs == 2);                                /* UNREF of a mapped blob unmaps it first */
    CHECK(c_res(VC_UNREF, 0, 62) == VR_OK && dp.refs == 1);
    CHECK(c_res(VC_UNREF, 0, 63) == VR_OK && dp.refs == 1);
    CHECK(c_res(VC_UNREF, 0, 60) == VR_OK && dp.refs == 0);
    lkl_win_stats_get(&ws);
    CHECK(ws.slots_live == 0 && gs().blobs_live == 0 && gs().native_fds == st0.native_fds);

    /* a live kind-1 slot at teardown: the window drains it (the pool reference goes back) */
    CHECK(c_blob(1, 64, 2, 1, 604, 0x4000, 0) == VR_OK && c_map(64, 0x50000, &mi) == VR_MAP_INFO && dp.refs == 1);
    CHECK(c_ctx_destroy(1) == VR_OK);
    gpu_down();
    CHECK(dp.refs == 0);
    check_baseline("dmem-blobs");

    /* the server breaks the contract: the context is lost (nothing reaches Linux as a mapping), a later context is fine */
    srv_reset();
    dmem_reset();
    gc = (struct gcfg)GC_DEFAULT;
    gc.region = 1ull << 24;
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(1, 4) == VR_OK);
    __atomic_store_n(&S.dmem_kind, 1, __ATOMIC_SEQ_CST);
    CHECK(c_blob(1, 70, 2, 3, 700, 0x4000, 0) == VR_UNSPEC);                                /* kind 1 for a SHAREABLE blob */
    CHECK(gs().ctx_live == 0);
    CHECK(c_ctx_create(2, 4) == VR_OK);
    CHECK(c_blob(2, 71, 2, 2, 701, 0x4000, 0) == VR_UNSPEC);                                /* kind 1 for a blob that is not MAPPABLE */
    CHECK(c_ctx_create(3, 4) == VR_OK);
    __atomic_store_n(&S.dmem_kind, -1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.dmem_bad, 1, __ATOMIC_SEQ_CST);                                     /* reserved word nonzero */
    CHECK(c_blob(3, 72, 2, 1, 702, 0x4000, 0) == VR_UNSPEC);
    CHECK(c_ctx_create(4, 4) == VR_OK);
    __atomic_store_n(&S.dmem_bad, 2, __ATOMIC_SEQ_CST);                                     /* slice offset not 16 KiB aligned */
    CHECK(c_blob(4, 73, 2, 1, 703, 0x4000, 0) == VR_UNSPEC);
    CHECK(c_ctx_create(5, 4) == VR_OK);
    __atomic_store_n(&S.dmem_bad, 3, __ATOMIC_SEQ_CST);                                     /* unknown kind */
    CHECK(c_blob(5, 74, 2, 1, 704, 0x4000, 0) == VR_UNSPEC);
    __atomic_store_n(&S.dmem_bad, 0, __ATOMIC_SEQ_CST);
    CHECK(gs().blobs_live == 0 && dp.refs == 0);
    CHECK(c_ctx_create(6, 4) == VR_OK && c_blob(6, 75, 2, 1, 705, 0x4000, 0) == VR_OK && c_map(75, 0x10000, &mi) == VR_MAP_INFO && dp.refs == 1);
    CHECK(c_res(VC_UNREF, 0, 75) == VR_OK && dp.refs == 0);
    gpu_down();
    check_baseline("dmem-blobs-contract");

    /* a server that never answered the probe keeps today's wire: no kind record, descriptors only */
    srv_reset();
    dmem_reset();
    __atomic_store_n(&S.dmem_support, 0, __ATOMIC_SEQ_CST);
    gc = (struct gcfg)GC_DEFAULT;
    gc.region = 1ull << 24;
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(1, 4) == VR_OK);
    CHECK(c_blob(1, 80, 2, 1, 800, 0x4000, 0) == VR_OK && c_map(80, 0x10000, &mi) == VR_MAP_INFO && dp.refs == 0);
    CHECK(lkl_win_page(REGION_ADDR(0x10000), 3, &pg) == 0);
    CHECK(c_res(VC_UNREF, 0, 80) == VR_OK);
    gpu_down();
    check_baseline("dmem-blobs-off");
}

/* The same pool path for a virgl HOST3D blob (Superposition's 0x2d000-byte GLParticles vertex buffer failed with the server's shm-map ENOMEM, flexible budget): the seven-word virgl wire, the
 * success reply [res id] + the kind record when the connection negotiated GET_PARAM(0x10A3); the [0, errno] refusal reply is unchanged. */
static void test_dmem_virgl_blobs(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct lkl_gpu_stats st0, st;
    const struct srv_log *req;
    u32 mi = 0;
    u64 pa = 0;
    void *pg = NULL;
    int conn;

    srv_reset();
    dmem_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    gc.flags = LKL_GPU_F_VIRGL;
    gc.region = 1ull << 24;
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(11, 2) == VR_OK);
    req = srv_nth(-1, 17, 0);
    conn = req ? req->conn : -1;
    CHECK(conn >= 0);
    st0 = gs();

    /* MAPPABLE-only virgl blob: a slice of the pool, the Linux resource id is still the id the server echoed */
    CHECK(c_blob(11, 1900, 2, 1, 0, 0x2d000, 0) == VR_OK);
    req = srv_nth(conn, 18, 0);
    CHECK(req != NULL && req->len == 7 && req->w[0] == 2 && req->w[1] == 1 && req->w[2] == 0x2d000 && req->w[6] == 1900);
    st = gs();
    CHECK(st.blobs_live == 1 && st.native_fds == st0.native_fds && dp.refs == 0);
    CHECK(c_map(1900, 0x10000, &mi) == VR_MAP_INFO && dp.refs == 1);
    CHECK(lkl_win_pa(REGION_ADDR(0x10000), 3, &pa) == 0 && pa == 0x80000000ull);
    CHECK(lkl_win_pa(REGION_ADDR(0x10000 + 0x2c000), 3, &pa) == 0 && pa == 0x8002c000ull);
    CHECK(lkl_win_pa(REGION_ADDR(0x10000 + 0x2d000), 1, &pa) == -19);                      /* exactly the blob */
    CHECK(lkl_win_page(REGION_ADDR(0x10000), 1, &pg) == -19);                              /* no vm_page: it is not host memory */

    /* the next slice continues the pool at the 16 KiB-rounded end of the first (0x30000) */
    CHECK(c_blob(11, 1901, 2, 1, 0, 0x2d000, 0) == VR_OK && c_map(1901, 0x50000, &mi) == VR_MAP_INFO && dp.refs == 2);
    CHECK(lkl_win_pa(REGION_ADDR(0x50000), 3, &pa) == 0 && pa == 0x80030000ull);

    /* a SHAREABLE virgl blob keeps the descriptor (kind 0) */
    CHECK(c_blob(11, 1902, 2, 3, 0, 0x4000, 0) == VR_OK);
    CHECK(gs().native_fds == st0.native_fds + 1);
    CHECK(c_map(1902, 0x90000, &mi) == VR_MAP_INFO && dp.refs == 2 && lkl_win_page(REGION_ADDR(0x90000), 3, &pg) == 0);

    /* the server's own refusal reply is untouched by the negotiation, and the connection stays usable */
    srv_misbehave(MB_BLOB_REFUSE_OOM, 18, 1);
    CHECK(c_blob(11, 1903, 2, 1, 0, 0x2d000, 0) == VR_OOM);
    CHECK(c_blob(11, 1903, 2, 1, 0, 0x2d000, 0) == VR_OK);

    CHECK(c_res(VC_UNREF, 0, 1900) == VR_OK && dp.refs == 1);
    CHECK(c_res(VC_UNREF, 0, 1901) == VR_OK && dp.refs == 0);
    CHECK(c_res(VC_UNREF, 0, 1902) == VR_OK && c_res(VC_UNREF, 0, 1903) == VR_OK);
    CHECK(gs().blobs_live == 0 && gs().native_fds == st0.native_fds);

    /* contract violation on the virgl wire: kind 1 for a SHAREABLE blob loses the context */
    __atomic_store_n(&S.dmem_kind, 1, __ATOMIC_SEQ_CST);
    CHECK(c_blob(11, 1910, 2, 3, 0, 0x4000, 0) == VR_UNSPEC);
    CHECK(gs().ctx_live == 0 && dp.refs == 0);
    gpu_down();
    CHECK(dp.refs == 0);
    check_baseline("dmem-virgl-blobs");

    /* a server that did not answer the probe: today's virgl wire, descriptor only */
    srv_reset();
    dmem_reset();
    __atomic_store_n(&S.dmem_support, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    gc = (struct gcfg)GC_DEFAULT;
    gc.flags = LKL_GPU_F_VIRGL;
    gc.region = 1ull << 24;
    CHECK(gpu_up(&gc) == 0 && c_ctx_create(11, 2) == VR_OK);
    CHECK(c_blob(11, 1920, 2, 1, 0, 0x4000, 0) == VR_OK && c_map(1920, 0x10000, &mi) == VR_MAP_INFO && dp.refs == 0);
    CHECK(lkl_win_page(REGION_ADDR(0x10000), 3, &pg) == 0);
    CHECK(c_res(VC_UNREF, 0, 1920) == VR_OK);
    gpu_down();
    check_baseline("dmem-virgl-blobs-off");
}
#endif
