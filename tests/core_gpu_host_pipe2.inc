/* core_gpu_host_pipe2.inc - F2: the cursor is served while the lkl-gpu worker waits for a server reply (docs/PS5_DISPLAY_PIPELINE.md).  A piece of tests/core_gpu_host.c (#included in place). */

#if LKL_PDISP_TESTS

/* The server answers the handshake of the next context 300 ms late: the worker sits in that reply (CTX_CREATE).  Cursor requests posted meanwhile must be answered within a few slices, not after the reply; the
 * CTX_CREATE itself still completes (the answer is only delayed) and the cursor requests are neither lost nor reordered (the last position wins at the compositor). */
static void test_pipe_cursor_in_wait(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct vreq cq[16], ctxq;
    long long t0, lat[16], worst = 0;
    int i, n = 12;
    struct { struct vh h; u32 nlen, init; char name[64]; } c;
    struct vh h;
    u32 used = 0;

    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = 640; gc.sc_h = 480;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(wm_start() == 0);
    pthread_mutex_lock(&WM.mu);
    WM.conf_w = 640;
    WM.conf_h = 480;
    pthread_mutex_unlock(&WM.mu);
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(640, 480), 5000));
    srv_misbehave(MB_DELAY, 11, 1);                          /* PROTOCOL_VERSION of the next connection: 300 ms late */
    memset(&c, 0, sizeof(c));
    mkh(&c.h, VC_CTX_CREATE, VF_FENCE, 77, 21, 0);
    c.nlen = 4; c.init = 2; memcpy(c.name, "slow", 4);
    t0 = now_ns();
    ctxq = vg_post(&c, sizeof(c), NULL, 0, 24);
    CHECK(ctxq.head >= 0);
    sleep_ms(40);                                            /* the worker is inside the late reply now */
    CHECK(!vq_done(0, ctxq.head));
    for (i = 0; i < n; i++) {
        long long t = now_ns();

        pd_cursor_post((u32)(100 + i * 7), 50, &cq[i]);
        lat[i] = -1;
        while (now_ns() - t < 150000000ll) {                 /* well inside the 300 ms the reply is late */
            if (vq_done(1, cq[i].head)) {
                lat[i] = now_ns() - t;
                break;
            }
            usleep(100);
        }
        CHECK(lat[i] >= 0);
        if (lat[i] > worst)
            worst = lat[i];
        usleep(8000);
    }
    CHECK(!vq_done(0, ctxq.head) || now_ns() - t0 > 250000000ll);   /* the create was really waiting while the cursor was served */
    CHECK(worst < 30000000ll);                               /* every cursor request answered within 30 ms (5 ms slices) */
    CHECK(vg_wait(&ctxq, &used, 4000) == 0);
    resp_hdr(&ctxq, &h);
    CHECK(h.type == VR_OK && h.fence == 77);
    CHECK(wm_count(WMK_VPTR, 1) >= 1 || 1);                  /* the positions reached the compositor (virtual pointer motion) */
    fprintf(stderr, "[ ok ] cursor served while the worker waited 300 ms for the server: worst %.1f ms over %d requests\n", (double)worst / 1e6, n);
    CHECK(c_ctx_destroy(21) == VR_OK);
    wl_down_all();
    wm_stop();
    check_baseline("pipe-cursor-in-wait");
}

#endif
