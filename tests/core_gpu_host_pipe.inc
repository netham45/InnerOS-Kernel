/* core_gpu_host_pipe.inc - the display-pipeline instrumentation checks and the host measurements of docs/PS5_DISPLAY_PIPELINE.md.  A piece of tests/core_gpu_host.c (#included in place; not compiled on its own).
 *
 * pipe_*            checks of core/dev/dev_gpu_pipe.inc (only with -DLKL_GPU_PIPE=1) and of the fixes of the display pipeline (every build).
 * pipe_measure_*    PS5-calibrated scenarios that print one table per run (PDISP_MEASURE=1): the guest model (one thread, a discrete-event KWin + a heavy GL client + the cursor) drives the REAL core device against the
 *                   mock vtest server (SUBMIT_CMD2 CPU path, a modelled GPU that retires each fence after its GPU time) and the mock Wayland compositor (a 60 Hz vblank clock: a presented frame is answered at the first
 *                   vblank at least `lead` after it arrived, plus the flip completion).  The numbers are the core's own structure under those modelled latencies; they are NOT PS5 numbers.
 */

#if LKL_PDISP_TESTS

/* ---- the modelled GPU: one FIFO shared by every connection; a fence retires pd_gpu_us[conn] after the GPU is free ------------------------------------------------------------------------------------------ */
static struct {
    pthread_mutex_t mu;
    pthread_t th;
    int run, n;
    long long gpu_free_ns;
    struct { long long due; int conn; u32 sync; u64 val; } q[1024];
} PD = { .mu = PTHREAD_MUTEX_INITIALIZER };

static void pd_retire_later(int conn, u32 sync, u64 value)
{
    long long now = now_ns(), start, gus = __atomic_load_n(&S.pd_gpu_us[conn & 15], __ATOMIC_RELAXED);

    pthread_mutex_lock(&PD.mu);
    start = PD.gpu_free_ns > now ? PD.gpu_free_ns : now;
    PD.gpu_free_ns = start + gus * 1000ll;
    if (PD.n < 1024) {
        PD.q[PD.n].due = PD.gpu_free_ns;
        PD.q[PD.n].conn = conn;
        PD.q[PD.n].sync = sync;
        PD.q[PD.n].val = value;
        PD.n++;
    }
    pthread_mutex_unlock(&PD.mu);
}

static void *pd_main(void *unused)
{
    (void)unused;
    while (__atomic_load_n(&PD.run, __ATOMIC_ACQUIRE)) {
        long long now = now_ns();
        int i, k;

        for (;;) {
            int conn = 0;
            u32 sync = 0;
            u64 val = 0;
            int have = 0;

            pthread_mutex_lock(&PD.mu);
            for (i = 0, k = -1; i < PD.n; i++)
                if (PD.q[i].due <= now && (k < 0 || PD.q[i].due < PD.q[k].due))
                    k = i;
            if (k >= 0) {
                conn = PD.q[k].conn; sync = PD.q[k].sync; val = PD.q[k].val;
                PD.q[k] = PD.q[--PD.n];
                have = 1;
            }
            pthread_mutex_unlock(&PD.mu);
            if (!have)
                break;
            srv_signal(conn, sync, val);
        }
        usleep(30);
    }
    return NULL;
}

static void pd_gpu_start(void)
{
    pthread_mutex_lock(&PD.mu);
    PD.n = 0;
    PD.gpu_free_ns = 0;
    pthread_mutex_unlock(&PD.mu);
    __atomic_store_n(&PD.run, 1, __ATOMIC_RELEASE);
    pthread_create(&PD.th, NULL, pd_main, NULL);
}

static void pd_gpu_stop(void)
{
    __atomic_store_n(&PD.run, 0, __ATOMIC_RELEASE);
    pthread_join(PD.th, NULL);
}

/* ---- the scenario ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- */
enum { PDR_ZC3D = 0, PDR_ZCDUMB, PDR_RB3D, PDR_COPY2D };

struct pd_scn {
    const char *name;
    int route;
    int ms;                         /* run time */
    u32 w, h;
    int render_us;                  /* the guest compositor's CPU time per frame, before its submits and its flush */
    int gpu_us;                     /* its GPU time per frame (the fenced submit) */
    int nsubmit;                    /* SUBMIT_3D streams per frame (3D routes) */
    int pace_us;                    /* the guest's refresh: 0 = a frame starts when the previous flip event arrived; > 0 = KWin-style: the next frame is timed to finish one period after the event, minus its render time and 1 ms */
    int damage_pct;                 /* dumb routes: the damaged share of the frame height, transferred each frame */
    int load_gpu_us, load_nsubmit, load_cpu_us, load_inflight;   /* a heavy GL client (its own context): 0 = none */
    int cursor_hz;
    int srv_submit_us;              /* the server's CPU time per SUBMIT_CMD2 */
    int vb_period_us, vb_lead_us, vb_flip_us, vb_render_us;
    int warm_shm;                   /* ZC3D: this many frames go through the shm copy route first (the local frame counter runs ahead of the zero-copy wire sequence) */
};

struct pd_out {
    int frames, load_frames, cursor_n;
    double fps, load_fps;
    double flush_avg_us, flush_p50_us, flush_p99_us, iv_avg_us, iv_sd_us, iv_max_us, iv_gt25_pct, iv_gt40_pct;
    double load_fence_p50_us, load_fence_p99_us, cur_p50_us, cur_p99_us, cur_max_us;
    long long srv_puts, srv_gets, srv_put_bytes_kb;
    u64 ws_busy_pct;
};

static int pd_cmp_ll(const void *a, const void *b) { long long x = *(const long long *)a, y = *(const long long *)b; return x < y ? -1 : x > y; }
static double pd_pct(long long *v, int n, int pct) { if (n == 0) return 0; qsort(v, (size_t)n, sizeof(*v), pd_cmp_ll); return (double)v[(long long)(n - 1) * pct / 100]; }

static void pd_srv_bytes(long long *puts, long long *gets, long long *kb)
{
    int i;

    *puts = *gets = *kb = 0;
    pthread_mutex_lock(&S.mu);
    for (i = 0; i < S.nlog; i++) {
        if (S.log[i].cmd == 5) {
            (*puts)++;
            *kb += (long long)S.log[i].len * 4 / 1024;
        } else if (S.log[i].cmd == 4) {
            (*gets)++;
        }
    }
    pthread_mutex_unlock(&S.mu);
}

#define PD_MAXF 20000
static u32 pd_zc_seq[64];                                      /* the wire sequence of the first presents the mock compositor saw (captured before its teardown) */
static long long pd_t_post[PD_MAXF], pd_t_done[PD_MAXF], pd_lat[PD_MAXF], pd_iv[PD_MAXF], pd_ltmp[PD_MAXF], pd_cl[PD_MAXF];

static void pd_cursor_post(u32 x, u32 y, struct vreq *q)
{
    struct { struct vh hd; u32 scanout, x, y, pad, res, hx, hy, pad2; } c;

    mkh(&c.hd, 0x0301 /* MOVE_CURSOR */, 0, 0, 0, 0);
    c.scanout = 0; c.x = x; c.y = y; c.pad = 0; c.res = 0; c.hx = c.hy = c.pad2 = 0;
    *q = vg_post_q(1, &c, sizeof(c), NULL, 0, 0, 1, 0);
}

/* Bring the device and the models up for a scenario, run it, tear down.  Returns the guest-visible summary; the core's own pipe statistics stay in gpu_pipe (LKL_GPU_PIPE builds). */
static int pd_run(const struct pd_scn *sc, struct pd_out *out)
{
    struct gcfg gc = GC_DEFAULT;
    struct srect full = { 0, 0, sc->w, sc->h };
    struct vreq kflush = { -1, NULL, 0, 0 }, lq[16];
    struct vreq cur[64];
    long long t0, t_end, now, next_start = 0, t_ready = 0, frame_start = 0, t_cur_next = 0, t_load_next = 0, cur_post[64];
    long long load_post[16];
    int nl = 0, ncur = 0, state = 0, nf = 0, i, kw_conn = -1, ld_conn = -1, ok = 1;
    u64 ff = 1000, lf = 1, cfid = 7000;
    u32 nop = 0, W = sc->w, H = sc->h, bytes = W * H * 4;
    u8 *img = NULL;
    int zc = sc->route == PDR_ZC3D || sc->route == PDR_ZCDUMB, three_d = sc->route == PDR_ZC3D || sc->route == PDR_RB3D;
    long long load_lat[PD_MAXF];
    int load_n = 0, load_frames = 0;
    struct lkl_gpu_stats st0;

    memset(out, 0, sizeof(*out));
    gc.flags = LKL_GPU_F_VIRGL;
    gc.sc_w = 640; gc.sc_h = 480;
    srv_reset();
    __atomic_store_n(&gpu_zc_present, zc, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.scanout_support, sc->route == PDR_ZCDUMB ? 2 : 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.submit_status_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.pd_on, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.pd_submit_us, sc->srv_submit_us, __ATOMIC_SEQ_CST);
    CHECK(wm_start() == 0);
    pthread_mutex_lock(&WM.mu);
    WM.conf_w = W;
    WM.conf_h = H;
    WM.zc_global = zc;
    __atomic_store_n(&WM.vb_period_us, sc->vb_period_us, __ATOMIC_RELAXED);
    WM.vb_lead_us = sc->vb_lead_us;
    WM.vb_flip_us = sc->vb_flip_us;
    WM.vb_render_us = sc->vb_render_us;
    WM.vb_t0_ns = now_ns();
    pthread_mutex_unlock(&WM.mu);
    CHECK(wl_up(&gc) == 0);
    CHECK(WM_WAIT(wl_connected(W, H), 5000));
    pd_gpu_start();
    if (sc->warm_shm > 0 && sc->route == PDR_ZC3D) {
        struct srect wfull = { 0, 0, W, H };
        u8 *wimg = ram_alloc(bytes, 16384);
        int k;

        __atomic_store_n(&gpu_zc_present, 0, __ATOMIC_SEQ_CST);
        memset(wimg, 0x22, bytes);
        CHECK(sc_create(2, SF_XRGB, W, H) == VR_OK && sc_attach(2, wimg, bytes, NULL, 0) == VR_OK && sc_set_scanout(0, 2, wfull) == VR_OK);
        for (k = 0; k < sc->warm_shm; k++) {
            struct vreq wq = sc_flush_post(2, wfull, VF_FENCE | VF_RING, 50 + (u64)k);
            struct vh wh;

            CHECK(sc_wait(&wq, &wh, NULL, 8000) == VR_OK);
        }
        CHECK(sc_set_scanout(0, 0, wfull) == VR_OK);
        __atomic_store_n(&gpu_zc_present, 1, __ATOMIC_SEQ_CST);
    }
    if (three_d) {
        CHECK(c_ctx_create(11, 2) == VR_OK);
        kw_conn = srv_nth_wait(-1, 17, 0) ? srv_nth_wait(-1, 17, 0)->conn : -1;
        CHECK(virgl_create_flags(210, SF_XRGB, W, H, 0) == VR_OK && c_res(VC_ATTACH, 11, 210) == VR_OK);
        CHECK(sc_set_scanout(0, 210, full) == VR_OK);
    } else {
        img = ram_alloc(bytes, 16384);
        memset(img, 0x55, bytes);
        CHECK(sc_create(1, SF_XRGB, W, H) == VR_OK);
        CHECK(sc_attach(1, img, bytes, NULL, 0) == VR_OK);
        if (sc->route == PDR_COPY2D || sc->route == PDR_ZCDUMB) {
            CHECK(c_ctx_create(11, 2) == VR_OK);        /* a virgl context exists (the GL clients of the desktop) and has made a texture: the renderer anchor is open */
            CHECK(virgl_create_flags(300, SF_XRGB, 64, 64, 0) == VR_OK && c_res(VC_ATTACH, 11, 300) == VR_OK);
        }
        CHECK(sc_set_scanout(0, 1, full) == VR_OK);
    }
    if (sc->load_gpu_us != 0) {
        CHECK(c_ctx_create(12, 2) == VR_OK);
        ld_conn = srv_nth_wait(-1, 17, three_d || sc->route == PDR_COPY2D || sc->route == PDR_ZCDUMB ? 1 : 0) ? srv_nth_wait(-1, 17, three_d || sc->route == PDR_COPY2D || sc->route == PDR_ZCDUMB ? 1 : 0)->conn : -1;
    }
    if (kw_conn >= 0)
        __atomic_store_n(&S.pd_gpu_us[kw_conn & 15], sc->gpu_us, __ATOMIC_SEQ_CST);
    if (ld_conn >= 0)
        __atomic_store_n(&S.pd_gpu_us[ld_conn & 15], sc->load_gpu_us, __ATOMIC_SEQ_CST);
    /* one warm frame (the first present creates the image / mirror) outside the measured window */
    {
        struct vreq q = sc_flush_post(three_d ? 210 : 1, full, VF_FENCE | VF_RING, 1);
        struct vh h;

        CHECK(sc_wait(&q, &h, NULL, 8000) == VR_OK);
    }
    st0 = gs();
    (void)st0;
#if LKL_TARGET_GPU_PIPE
    gpu_pipe_clear();
#endif
    t0 = now_ns();
    t_end = t0 + (long long)sc->ms * 1000000ll;
    next_start = t0;
    t_cur_next = sc->cursor_hz ? t0 : 0;
    t_load_next = t0;
    while ((now = now_ns()) < t_end && ok) {
        vq_reap(0);
        vq_reap(1);
        /* the guest compositor: wait for the previous flip event -> render (CPU) -> submit + flush -> wait for the flush answer */
        if (state == 0 && now >= next_start) {
            state = 1;
            frame_start = now;
            t_ready = now + sc->render_us * 1000ll;
        }
        if (state == 1 && now >= t_ready) {
            if (three_d) {
                int k;

                for (k = 0; k < (sc->nsubmit > 0 ? sc->nsubmit : 1); k++) {
                    int last = k == (sc->nsubmit > 0 ? sc->nsubmit : 1) - 1;
                    struct vreq r = c_submit_post(11, 0, last ? (VF_FENCE | VF_RING) : 0, ff++, &nop, 4, 4, 1);

                    if (r.head < 0) { ok = 0; break; }
                }
            } else {
                struct srect dr = { 0, 0, W, H * (u32)(sc->damage_pct > 0 ? sc->damage_pct : 100) / 100u };
                struct vreq r;

                if (dr.h == 0)
                    dr.h = 1;
                r = sc_xfer_post(1, dr, 0, 0, 0);
                if (r.head < 0) ok = 0;
                full.h = H;
                kflush = sc_flush_post(1, dr, VF_FENCE | VF_RING, ff++);
            }
            if (three_d)
                kflush = sc_flush_post(210, full, VF_FENCE | VF_RING, ff++);
            if (kflush.head < 0)
                ok = 0;
            pd_t_post[nf < PD_MAXF ? nf : PD_MAXF - 1] = now;
            state = 2;
        }
        if (state == 2 && vq_done(0, kflush.head)) {
            if (nf < PD_MAXF) {
                pd_t_done[nf] = now;
                pd_lat[nf] = now - pd_t_post[nf];
                nf++;
            }
            state = 0;
            if (sc->pace_us > 0) {
                long long t = now + (long long)sc->pace_us * 1000ll - (long long)sc->render_us * 1000ll - 1000000ll;

                next_start = t > now ? t : now;
            } else {
                next_start = now;
            }
        }
        /* the heavy GL client */
        if (sc->load_gpu_us != 0) {
            int j, w2 = 0;

            for (j = 0; j < nl; j++) {
                if (vq_done(0, lq[j].head)) {
                    if (load_n < PD_MAXF)
                        load_lat[load_n++] = now - load_post[j];
                    load_frames++;
                } else {
                    lq[w2] = lq[j];
                    load_post[w2] = load_post[j];
                    w2++;
                }
            }
            nl = w2;
            if (now >= t_load_next && nl < sc->load_inflight && nl < 16) {
                int k;
                struct vreq r = { -1, NULL, 0, 0 };

                for (k = 0; k < sc->load_nsubmit; k++) {
                    int last = k == sc->load_nsubmit - 1;

                    r = c_submit_post(12, 0, last ? (VF_FENCE | VF_RING) : 0, lf++, &nop, 4, 4, 1);
                    if (r.head < 0) { ok = 0; break; }
                }
                lq[nl] = r;
                load_post[nl] = now;
                nl++;
                t_load_next = now + (long long)sc->load_cpu_us * 1000ll;
            }
        }
        /* the cursor */
        if (sc->cursor_hz != 0) {
            int j, w2 = 0;

            for (j = 0; j < ncur; j++) {
                if (vq_done(1, cur[j].head)) {
                    if (out->cursor_n < PD_MAXF)
                        pd_cl[out->cursor_n++] = now - cur_post[j];
                } else {
                    cur[w2] = cur[j];
                    cur_post[w2] = cur_post[j];
                    w2++;
                }
            }
            ncur = w2;
            if (now >= t_cur_next && ncur < 64) {
                pd_cursor_post((u32)(cfid++ % 1000), 100, &cur[ncur]);
                cur_post[ncur] = now;
                if (cur[ncur].head >= 0)
                    ncur++;
                t_cur_next += 1000000000ll / sc->cursor_hz;
            }
        }
        usleep(30);
    }
    {
        long long span = now_ns() - t0;
        int n2 = 0;
        long long sum = 0;
        double mean, var = 0;

        out->frames = nf;
        out->fps = span > 0 ? nf * 1e9 / (double)span : 0;
        out->load_frames = load_frames;
        out->load_fps = span > 0 ? load_frames * 1e9 / (double)span : 0;
        for (i = 0; i < nf; i++)
            pd_ltmp[i] = pd_lat[i];
        out->flush_p50_us = pd_pct(pd_ltmp, nf, 50) / 1000.0;
        out->flush_p99_us = pd_pct(pd_ltmp, nf, 99) / 1000.0;
        for (i = 0; i < nf; i++)
            sum += pd_lat[i];
        out->flush_avg_us = nf ? (double)sum / nf / 1000.0 : 0;
        for (i = 1; i < nf; i++) {
            pd_iv[n2++] = pd_t_done[i] - pd_t_done[i - 1];
        }
        sum = 0;
        for (i = 0; i < n2; i++)
            sum += pd_iv[i];
        mean = n2 ? (double)sum / n2 : 0;
        for (i = 0; i < n2; i++)
            var += ((double)pd_iv[i] - mean) * ((double)pd_iv[i] - mean);
        out->iv_avg_us = mean / 1000.0;
        out->iv_sd_us = n2 ? __builtin_sqrt(var / n2) / 1000.0 : 0;
        {
            int g25 = 0, g40 = 0;
            long long mx = 0;

            for (i = 0; i < n2; i++) {
                if (pd_iv[i] > 25000000ll) g25++;
                if (pd_iv[i] > 40000000ll) g40++;
                if (pd_iv[i] > mx) mx = pd_iv[i];
            }
            out->iv_gt25_pct = n2 ? 100.0 * g25 / n2 : 0;
            out->iv_gt40_pct = n2 ? 100.0 * g40 / n2 : 0;
            out->iv_max_us = (double)mx / 1000.0;
        }
        for (i = 0; i < load_n; i++)
            pd_ltmp[i] = load_lat[i];
        out->load_fence_p50_us = pd_pct(pd_ltmp, load_n, 50) / 1000.0;
        out->load_fence_p99_us = pd_pct(pd_ltmp, load_n, 99) / 1000.0;
        for (i = 0; i < out->cursor_n; i++)
            pd_ltmp[i] = pd_cl[i];
        out->cur_p50_us = pd_pct(pd_ltmp, out->cursor_n, 50) / 1000.0;
        out->cur_p99_us = pd_pct(pd_ltmp, out->cursor_n, 99) / 1000.0;
        out->cur_max_us = out->cursor_n ? (double)pd_ltmp[out->cursor_n - 1] / 1000.0 : 0;
    }
    pd_srv_bytes(&out->srv_puts, &out->srv_gets, &out->srv_put_bytes_kb);
    {
        struct wm_req wr;
        int k;

        memset(pd_zc_seq, 0, sizeof(pd_zc_seq));
        for (k = 0; k < 64; k++)
            if (wm_get(WMK_ZCIMG, 0, k, &wr))
                pd_zc_seq[k] = wr.a[0];
    }
    /* drain: every posted request answers before the device goes down */
    {
        long long dl = now_ns() + 3000000000ll;

        while (now_ns() < dl && (state == 2 || nl != 0)) {
            vq_reap(0);
            if (state == 2 && vq_done(0, kflush.head)) state = 0;
            if (nl != 0 && vq_done(0, lq[nl - 1].head)) nl = 0;
            usleep(500);
        }
    }
    sleep_ms(30);
    pd_gpu_stop();
    wl_down_all();
    wm_stop();
    __atomic_store_n(&S.pd_on, 0, __ATOMIC_SEQ_CST);
    check_baseline("pipe-scenario");
    return ok ? 0 : -1;
}

static void pd_print(const struct pd_scn *sc, const struct pd_out *o)
{
    printf("PDISP %-34s route=%d %ux%u guest: frames=%d fps=%.1f flush_us avg=%.0f p50=%.0f p99=%.0f | iv_us avg=%.0f sd=%.0f max=%.0f >25ms=%.1f%% >40ms=%.1f%% | load fps=%.1f fence p50=%.0f p99=%.0f | cursor n=%d p50=%.0f p99=%.0f max=%.0f | server PUT=%lld (%lld KiB) GET=%lld\n",
           sc->name, sc->route, sc->w, sc->h, o->frames, o->fps, o->flush_avg_us, o->flush_p50_us, o->flush_p99_us, o->iv_avg_us, o->iv_sd_us, o->iv_max_us, o->iv_gt25_pct, o->iv_gt40_pct,
           o->load_fps, o->load_fence_p50_us, o->load_fence_p99_us, o->cursor_n, o->cur_p50_us, o->cur_p99_us, o->cur_max_us, o->srv_puts, o->srv_put_bytes_kb, o->srv_gets);
#if LKL_TARGET_GPU_PIPE
    {
        const struct gpipe *p = &gpu_pipe;
        static const char *const stn[GPS_N] = { "fl_queue", "fl_total", "hold", "gate_free", "gate_rb", "gate_infl", "gate_writ", "gate_nobuf", "gate_img", "rb_wake", "rb_xfer", "rb_pick", "copy", "present", "answer", "frame_iv", "guest_gap", "cur_send" };
        static const char *const rtn[GPR_N] = { "none", "copy2d", "blob", "rb3d", "zc3d", "zcdumb" };
        lkl_u32 i;
        lkl_u64 busy = 0, wall = 0;

        for (i = 0; i < GPW_N; i++)
            busy += p->busy_ns[i];
        wall = busy + p->idle_ns;
        printf("PDISP   core worker busy=%.1f%% (job=%.1f ev=%.1f rb=%.1f tick=%.1f) jobs=%llu events=%llu inbox avg=%.2f max=%llu longest_occ_us=%llu type=0x%x merged_flushes/frame=%.2f\n",
               wall ? 100.0 * busy / wall : 0.0, wall ? 100.0 * p->busy_ns[GPW_JOB] / wall : 0.0, wall ? 100.0 * p->busy_ns[GPW_EVENT] / wall : 0.0, wall ? 100.0 * p->busy_ns[GPW_RB] / wall : 0.0,
               wall ? 100.0 * p->busy_ns[GPW_TICK] / wall : 0.0, (unsigned long long)p->n_job, (unsigned long long)p->n_ev, p->inq.n ? (double)p->inq.sum / p->inq.n : 0.0,
               (unsigned long long)p->inq.max, (unsigned long long)(p->occ_max_ns / 1000), p->occ_max_type, p->arr.n ? (double)p->arr.sum / p->arr.n : 0.0);
        for (i = 0; i < GPS_N; i++)
            if (p->st[i].n)
                printf("PDISP   stage %-11s n=%-6llu avg=%-7llu p50<=%-7llu p99<=%-7llu us\n", stn[i], (unsigned long long)p->st[i].n, (unsigned long long)gpu_pipe_h_avg_us(&p->st[i]),
                       (unsigned long long)gpu_pipe_h_pct_us(&p->st[i], 50), (unsigned long long)gpu_pipe_h_pct_us(&p->st[i], 99));
        for (i = 1; i < GPR_N; i++)
            if (p->flip[i].n)
                printf("PDISP   route %-7s frames=%-6llu present->done avg=%-7llu p50<=%-7llu p99<=%-7llu | first-flush->done avg=%-7llu p50<=%-7llu p99<=%-7llu us\n", rtn[i], (unsigned long long)p->frames[i],
                       (unsigned long long)gpu_pipe_h_avg_us(&p->flip[i]), (unsigned long long)gpu_pipe_h_pct_us(&p->flip[i], 50), (unsigned long long)gpu_pipe_h_pct_us(&p->flip[i], 99),
                       (unsigned long long)gpu_pipe_h_avg_us(&p->e2e[i]), (unsigned long long)gpu_pipe_h_pct_us(&p->e2e[i], 50), (unsigned long long)gpu_pipe_h_pct_us(&p->e2e[i], 99));
        for (i = 0; i < GPT_N; i++)
            if (p->cmd[i].tot.n)
                printf("PDISP   cmd 0x%03x n=%-6llu queue avg=%-6llu p99<=%-6llu occupancy avg=%-6llu p99<=%-6llu max=%-6llu us\n", i < 16 ? 0x100 + i : i < 32 ? 0x200 + (i - 16) : i < 34 ? 0x300 + (i - 32) : 0,
                       (unsigned long long)p->cmd[i].tot.n, (unsigned long long)gpu_pipe_h_avg_us(&p->cmd[i].q), (unsigned long long)gpu_pipe_h_pct_us(&p->cmd[i].q, 99),
                       (unsigned long long)gpu_pipe_h_avg_us(&p->cmd[i].occ), (unsigned long long)gpu_pipe_h_pct_us(&p->cmd[i].occ, 99), (unsigned long long)(p->cmd[i].occ.max / 1000));
        for (i = 0; i < GPP_CTX; i++)
            if (p->ctx[i].used && p->ctx[i].submits)
                printf("PDISP   ctx slot=%u id=%u submits=%llu fence avg=%llu p50<=%llu p99<=%llu us status avg=%llu p99<=%llu us queue avg=%llu us\n", i, p->ctx[i].id, (unsigned long long)p->ctx[i].submits,
                       (unsigned long long)gpu_pipe_h_avg_us(&p->ctx[i].fence), (unsigned long long)gpu_pipe_h_pct_us(&p->ctx[i].fence, 50), (unsigned long long)gpu_pipe_h_pct_us(&p->ctx[i].fence, 99),
                       (unsigned long long)gpu_pipe_h_avg_us(&p->ctx[i].status), (unsigned long long)gpu_pipe_h_pct_us(&p->ctx[i].status, 99), (unsigned long long)gpu_pipe_h_avg_us(&p->ctx[i].q));
        printf("PDISP   pump refused rb=%llu infl=%llu writ=%llu nobuf=%llu img=%llu | frame_timeout=%llu zc_timeout=%llu rb_fail=%llu dropped=%llu\n", (unsigned long long)p->blk[0], (unsigned long long)p->blk[1],
               (unsigned long long)p->blk[2], (unsigned long long)p->blk[3], (unsigned long long)p->blk[4], (unsigned long long)p->notes[GPN_FRAME_TIMEOUT], (unsigned long long)p->notes[GPN_ZC_TIMEOUT],
               (unsigned long long)p->notes[GPN_RB_FAIL], (unsigned long long)p->notes[GPN_DROPPED]);
    }
#endif
    fflush(stdout);
}

/* PS5-calibrated scenarios (the PS5 values come from the R43t / R29 / R27 ring and flip-timing lines: 60 Hz output, lead 4 ms, flush->answered ~10 ms, a submit costs the server ~1.3 ms of CPU, ~870 flushes per 15 s in a
 * Superposition window, 2D transfers 6.5 ms) */
static const struct pd_scn pd_scns[] = {
    /* desktop-like, calibrated to the PS5 zero-copy trace (R31/R32 zc-trace: present -> done 7-8 ms, done -> next present p50 8-9 ms): the guest renders 6 ms after its flip event and presents; 125 Hz cursor; no client */
    { "desktop zc3d",                        PDR_ZC3D,   4000, 1920, 1080, 6000, 1500, 3,     0,  0,    0,  0,    0, 0, 125, 1300, 16683, 4000, 300, 3500, 0 },
    { "desktop zcdumb 25% damage",           PDR_ZCDUMB, 4000, 1920, 1080, 6000, 0,    0,     0, 25,    0,  0,    0, 0, 125, 1300, 16683, 4000, 300, 3500, 0 },
    /* heavy GL client beside KWin (Superposition-like: 21 submits a frame, 14 ms of GPU each frame, two frames in flight) */
    { "heavy GL zc3d (client 21 sub/frame)", PDR_ZC3D,   4000, 1920, 1080, 6000, 1500, 3,     0,  0,    14000, 21, 2000, 2, 125, 1300, 16683, 4000, 300, 3500, 0 },
    /* the non-zero-copy routes (the FreeBSD tier, the 2D-mirror presenter) */
    { "desktop rb3d (readback)",             PDR_RB3D,   4000, 1920, 1080, 6000, 1500, 3,     0,  0,    0,  0,    0, 0, 125, 1300, 16683, 4000, 300, 3500, 0 },
    { "desktop copy2d (non-zc dumb)",        PDR_COPY2D, 4000, 1920, 1080, 6000, 0,    0,     0, 25,    0,  0,    0, 0, 125, 1300, 16683, 4000, 300, 3500, 0 },
    /* a guest that times its commit one refresh after its flip event (KWin's render loop, minus its render time and 1 ms): the commit lands inside the compositor's idle-flip lead (4 ms before the vblank)
     * and misses that vblank, so the loop settles at two vblanks per frame (a model of the phase interaction, NOT a measurement of KWin) */
    { "desktop zc3d kwin-timer pacing",      PDR_ZC3D,   4000, 1920, 1080, 3000, 1500, 3, 16667,  0,    0,  0,    0, 0, 125, 1300, 16683, 4000, 300, 3500, 0 },
};

static void test_pipe_measure(void)
{
    size_t i;

    if (getenv("PDISP_MEASURE") == NULL)
        return;
    for (i = 0; i < sizeof(pd_scns) / sizeof(pd_scns[0]); i++) {
        struct pd_out o;
        const char *only = getenv("PDISP_SCN");

        if (only != NULL && strstr(pd_scns[i].name, only) == NULL)
            continue;
        CHECK(pd_run(&pd_scns[i], &o) == 0);
        pd_print(&pd_scns[i], &o);
    }
}


/* F1 (docs/PS5_DISPLAY_PIPELINE.md): a dumb framebuffer no guest GL context imported has NO renderer mirror: its flushes need no CREATE_GLOBAL, its transfers no vtest PUT (the old rule created the mirror at the
 * first flush and uploaded every transfer's rectangle on the serial worker), and the shm route reads the guest's pages instead of a readback GET.  A resource a context imports gets its mirror at the attach and
 * its transfers are uploaded again (a GL client may sample it). */
static void test_pipe_dumb_mirror(void)
{
    enum { W = 256, H = 64, BYTES = W * H * 4 };
    int round;

    for (round = 0; round < 2; round++) {                       /* 0: zero-copy presenter, 1: shm presenter */
        struct gcfg gc = GC_DEFAULT;
        struct srect full = { 0, 0, W, H }, part = { 0, 8, W, 16 };
        u8 *img;
        struct vreq q;
        struct vh h;
        int i, creates0, puts0;

        gc.flags = LKL_GPU_F_VIRGL;
        gc.sc_w = 640; gc.sc_h = 480;
        srv_reset();
        __atomic_store_n(&gpu_zc_present, round == 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&S.scanout_support, 2, __ATOMIC_SEQ_CST);
        CHECK(wm_start() == 0);
        pthread_mutex_lock(&WM.mu);
        WM.conf_w = W;
        WM.conf_h = H;
        WM.zc_global = round == 0;
        WM.zc_delay_ms = 5;
        WM.frame_delay_ms = 5;
        pthread_mutex_unlock(&WM.mu);
        CHECK(wl_up(&gc) == 0);
        CHECK(WM_WAIT(wl_connected(W, H), 5000));
        CHECK(c_ctx_create(11, 2) == VR_OK);
        CHECK(virgl_create_flags(300, SF_XRGB, 64, 64, 0) == VR_OK && c_res(VC_ATTACH, 11, 300) == VR_OK);      /* a GL client's texture: the renderer anchor is open */
        img = ram_alloc(BYTES, 16384);
        memset(img, 0x33, BYTES);
        CHECK(sc_create(1, SF_XRGB, W, H) == VR_OK && sc_attach(1, img, BYTES, NULL, 0) == VR_OK);
        CHECK(sc_set_scanout(0, 1, full) == VR_OK);
        creates0 = srv_count(-1, 0x102);
        puts0 = srv_count(-1, 5);
        for (i = 0; i < 6; i++) {
            q = sc_xfer_post(1, part, (u64)part.y * W * 4, 0, 0);
            CHECK(sc_wait(&q, &h, NULL, 4000) == VR_OK);
            q = sc_flush_post(1, i == 0 ? full : part, VF_FENCE | VF_RING, 100 + i);
            CHECK(sc_wait(&q, &h, NULL, 4000) == VR_OK && h.fence == 100u + (u32)i);
        }
        CHECK(srv_count(-1, 0x102) == creates0);                /* no mirror was created at the first flush */
        CHECK(srv_count(-1, 5) == puts0);                       /* and no transfer was uploaded */
        CHECK(round == 0 || srv_count(-1, 4) == 0);             /* shm route: the frames came from the guest's pages, no readback GET */
        CHECK(gs().sc_flushes >= 6);
        /* a guest GL context imports the framebuffer: the mirror exists from then on and transfers upload */
        render_once(11);
        CHECK(c_res(VC_ATTACH, 11, 1) == VR_OK);
        CHECK(srv_count(-1, 0x102) == creates0 + 1);
        puts0 = srv_count(-1, 5);
        q = sc_xfer_post(1, part, (u64)part.y * W * 4, 0, 0);
        CHECK(sc_wait(&q, &h, NULL, 4000) == VR_OK);
        CHECK(srv_count(-1, 5) > puts0);
        CHECK(c_ctx_destroy(11) == VR_OK);
        wl_down_all();
        wm_stop();
        check_baseline("pipe-dumb-mirror");
    }
}

#if LKL_TARGET_GPU_PIPE
/* Inspect the real ring: every completed submit contributes to three stages,
 * only retired fences contribute to the fourth, and a subsequent dump is empty. */
static void test_pipe_cmd_rows(unsigned min_submits, unsigned min_fences)
{
    static const char *const names[] = {"queue", "exec", "notify", "fence"};
    unsigned count[4] = {0}, bins[4] = {0}, top = 0;
    unsigned long long prev = ~0ull;
    lkl_u64 cur = 0;
    lkl_u32 got, lost;
    char buf[32768], *line, *save;

    do {
        got = lkl_host_log_read(&cur, buf, sizeof(buf) - 1, &lost);
    } while (got != 0);
    lkl_dev_gpu_pipe_dump(1600000);                    /* fixed scale for this test */
    got = lkl_host_log_read(&cur, buf, sizeof(buf) - 1, &lost);
    CHECK(got > 0 && lost == 0);
    buf[got] = '\0';
    for (line = strtok_r(buf, "\n", &save); line != NULL; line = strtok_r(NULL, "\n", &save)) {
        unsigned i, n, b, c[8], rank, type, ctx, bytes;
        unsigned long long av, p50, p99, max, fence, tsc, total, q, ex, notify, wait;
        char stage[16];

        if (sscanf(line, "ps5: gpipe cmd-phase type=0x207 stage=%15s n=%u avg_us=%llu p50_us<=%llu p99_us<=%llu max_us=%llu",
                   stage, &n, &av, &p50, &p99, &max) == 6) {
            for (i = 0; i < 4 && strcmp(stage, names[i]) != 0; i++)
                ;
            CHECK(i < 4 && count[i] == 0 && av <= max && p50 <= p99);
            if (i < 4)
                count[i] = n;
            if (strcmp(stage, "exec") == 0)
                puts(line);
        } else if (sscanf(line, "ps5: gpipe cmd-hist type=0x207 stage=%15s b=%u counts=%u,%u,%u,%u,%u,%u,%u,%u",
                          stage, &b, &c[0], &c[1], &c[2], &c[3], &c[4], &c[5], &c[6], &c[7]) == 10) {
            for (i = 0; i < 4 && strcmp(stage, names[i]) != 0; i++)
                ;
            CHECK(i < 4 && b % 8 == 0 && b <= 32);
            if (i < 4)
                for (unsigned k = 0; k < 8; k++)
                    bins[i] += c[k];
        } else if (sscanf(line, "ps5: gpipe cmd-slow rank=%u type=0x%x ctx=%u bytes=%u fence=%llu tsc=%llu us=%llu/%llu/%llu/%llu/%llu",
                          &rank, &type, &ctx, &bytes, &fence, &tsc, &total, &q, &ex, &notify, &wait) == 11) {
            CHECK(rank == ++top && total <= prev && q + ex + notify <= total && total - q - ex - notify <= 2 && wait <= ex);
            prev = total;
            if (type == 0x207)
                CHECK(ctx == 11 && bytes == sizeof(struct vgpu_cmd_submit) + 4);
            if (rank == 1)
                puts(line);
        }
    }
    CHECK(count[0] >= min_submits && count[0] == count[1] && count[1] == count[2]);
    CHECK(count[3] >= min_fences && count[3] < count[2]);
    for (unsigned i = 0; i < 4; i++)
        CHECK(count[i] == bins[i]);
    CHECK(top == 8);
    lkl_dev_gpu_pipe_dump(1600000);
    got = lkl_host_log_read(&cur, buf, sizeof(buf) - 1, &lost);
    buf[got] = '\0';
    CHECK(strstr(buf, "gpipe cmd-") == NULL);
}
#endif

/* The instrumentation records what happens: one zero-copy frame per flush, the id is the wire sequence, the stages add up, the worker's occupancy and the per-context fence latency are there. */
static void test_pipe_selftest(void)
{
#if LKL_TARGET_GPU_PIPE
    struct pd_scn sc = { "selftest zc3d", PDR_ZC3D, 700, 640, 480, 2000, 1000, 2, 0, 0, 0, 0, 0, 0, 100, 500, 16683, 4000, 300, 3500, 3 };
    struct pd_out o;
    const struct gpipe *p = &gpu_pipe;
    lkl_u32 i, n;
    lkl_u64 prev_id = 0;

    CHECK(pd_run(&sc, &o) == 0);
    n = p->ring_n;
    CHECK(o.frames >= 10 && n >= 8);                                              /* the model ran: frames were presented and recorded */
    CHECK(p->frames[GPR_ZC3D] == n && p->flip[GPR_ZC3D].n == n && p->e2e[GPR_ZC3D].n == n);
    CHECK(p->st[GPS_PRESENT].n == n && p->arr.n == n);
    for (i = (n > GPP_RING ? n - GPP_RING : 0); i < n; i++) {
        const struct gpipe_frec *f = &p->ring[i % GPP_RING];

        CHECK(f->route == GPR_ZC3D);
        CHECK(f->id > prev_id || prev_id == 0);                                   /* the zero-copy frame id is the wire sequence: it only grows */
        CHECK(f->e2e >= f->flip);                                                 /* the first flush's whole path includes the compositor's share */
        if (i + 1u < 64u)
            CHECK(f->id == pd_zc_seq[i + 1u]);                                    /* the id IS the wire sequence the compositor saw in present(seq) (index 0 is the warm frame outside the window) */
        prev_id = f->id;
    }
    CHECK(p->frames[GPR_NONE] == 0 && p->st[GPS_RB].n == 0 && p->st[GPS_COPY].n == 0);   /* no readback and no copy on the zero-copy route */
    CHECK(p->st[GPS_FL_TOTAL].n >= n && p->st[GPS_FL_QUEUE].n >= n);
    CHECK(p->busy_ns[GPW_JOB] > 0 && p->n_job > 0 && p->inq.n > 0 && p->idle_ns > 0);
    CHECK(p->cmd[0x104u - 0x100u].tot.n >= n);                                     /* RESOURCE_FLUSH answered */
    CHECK(p->cmd[16u + (0x207u - 0x200u)].tot.n >= n * 2u);                        /* SUBMIT_3D: nsubmit per frame */
    {
        lkl_u32 r;
        int seen = 0;

        for (r = 0; r < GPP_CTX; r++)
            if (p->ctx[r].used && p->ctx[r].id == 11) {
                seen = 1;
                CHECK(p->ctx[r].submits >= n * 2u && p->ctx[r].fence.n >= n && p->ctx[r].fence.sum / p->ctx[r].fence.n >= 1000ull * 1000u);   /* fence latency >= the modelled 1 ms of GPU */
            }
        CHECK(seen);
    }
    CHECK(gpu_pipe_h_pct_us(&p->flip[GPR_ZC3D], 50) >= 1000);                      /* present -> done includes the vblank wait of the mock compositor */
    CHECK(gpu_pipe_h_avg_us(&p->e2e[GPR_ZC3D]) >= gpu_pipe_h_avg_us(&p->flip[GPR_ZC3D]) + 500);   /* the first flush -> done adds the writer gate (GPU time + submit path) to the compositor's share: the stages are not the same interval */
    {
        lkl_u64 c0 = p->st[GPS_CUR_SEND].n;

        (void)c0;
    }
    test_pipe_cmd_rows(n * 2u, n);
#endif
}

#endif /* LKL_PDISP_TESTS */
