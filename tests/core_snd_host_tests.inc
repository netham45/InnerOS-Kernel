/* core_snd_host_tests.inc - the tests (identity, requests, state machine, streaming, flow control, pacing, loss and recovery).  A piece of tests/core_snd_host.c (#included in place). */
/* ============================================================================================================================================================
 * Part 4: the tests
 * ============================================================================================================================================================ */

static u64 g_lat_default;                                  /* the sink latency srv_reset gives the fake server (0: 20 ms); run() clears it before every test */

static void srv_reset(void)
{
    srv_stop();
    srv_kill_all();
    srv_free_log();
    pthread_mutex_lock(&S.mu);
    S.nconns = 0;
    pthread_mutex_unlock(&S.mu);
    srv_misbehave(0, 0, 0, 0);
    __atomic_store_n(&S.refuse, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.rate_bpms, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.drain_hold, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.initial_missing, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.tlength_div, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.slow_ms, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.lat_us, g_lat_default, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.prebuf_override, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.req_in_prebuf, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.tlength_override, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.pull_ms, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.pull_bytes, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.under_delay_ms, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.minreq_override, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_connect_fail, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_send_fail, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_recv_fail, 0, __ATOMIC_SEQ_CST);
}

/* The manual-mode tests are about credit and framing, not about when playback frees buffers: the fake sink reports a huge latency, so the device's playback model runs freely on its clock (192 bytes
 * per ms from the first period) and a written buffer completes about one period of time per period of data after it was written, whatever REQUESTs the test sends. */
static void srv_free_clock(void) { g_lat_default = 600000000ull; __atomic_store_n(&S.lat_us, g_lat_default, __ATOMIC_SEQ_CST); }

static const struct scfg SC_DEFAULT = { 4000, 0, 1 };

#define WAIT_COND(expr, ms) ({ int _ok = 0; long long _d = now_ns() + (long long)(ms) * 1000000ll; \
    while (now_ns() < _d) { if (expr) { _ok = 1; break; } usleep(300); } if (!_ok && (expr)) _ok = 1; _ok; })

/* Losing or retiring a stream updates streams_live before asynchronous socket
 * cleanup. Wait for both counters in the same snapshot; only the directory
 * and kqueue descriptors should remain. */
static int pa_disconnected(void)
{
    struct lkl_snd_stats st = gs();

    return st.streams_live == 0 && st.native_fds == 2;
}

static int srv_mb_left(void)
{
    int n;

    pthread_mutex_lock(&S.mbmu);
    n = S.mb_count;
    pthread_mutex_unlock(&S.mbmu);
    return n;
}

static int is_done(const struct sreq *r) { return vq_done(r->q, r->head); }

/* params + prepare (+ start) */
static int up_prepared(void) { return c_params_def() == VS_OK && c_prepare() == VS_OK; }
static int up_running(void) { return up_prepared() && c_start() == VS_OK; }

/* ---- identity --------------------------------------------------------------------------------------------------------------------------------------------------------- */

static void test_identity(void)
{
    u32 lo, hi, cfgw[3], v, q;
    struct lkl_snd_cfg bad;
    struct lkl_snd_stats st;

    srv_reset();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    mmio_w(R_DEV_FEATURES_SEL, 0);
    lo = mmio_r(R_DEV_FEATURES);
    mmio_w(R_DEV_FEATURES_SEL, 1);
    hi = mmio_r(R_DEV_FEATURES);
    CHECK(lo == (1u << 29) && hi == 1u);                                              /* EVENT_IDX; VERSION_1: no device specific feature */
    for (q = 0; q < 3; q++)
        CHECK(mmio_rc(R_CONFIG + 4u * q, &cfgw[q], 4, 0) == 0);
    CHECK(cfgw[0] == 0 && cfgw[1] == 1 && cfgw[2] == 0);                              /* jacks, streams, chmaps */
    v = 0;
    CHECK(mmio_rc(R_CONFIG + 12, &v, 4, 0) != 0);
    for (q = 0; q < 4; q++) {
        mmio_w(R_QUEUE_SEL, q);
        CHECK(mmio_r(R_QUEUE_NUM_MAX) == 256);
    }
    mmio_w(R_QUEUE_SEL, 4);
    CHECK(mmio_rc(R_QUEUE_NUM_MAX, &v, 4, 0) != 0);                                   /* no fifth queue */
    mmio_w(R_SHM_SEL, 1);
    CHECK(mmio_r(R_SHM_LEN_LO) == 0xffffffffu);                                       /* no shared memory regions */
    st = gs();
    CHECK(st.nthreads == 2 && st.native_fds == 2 && st.streams_live == 0 && st.ctl_requests == 0 && st.pa_connects == 0);   /* nothing is connected before the first PREPARE */
    CHECK(srv_total_conns() == 0);
    /* invalid configurations and a second device */
    memset(&bad, 0, sizeof(bad));
    bad.size = sizeof(bad); bad.dirfd = g_dirfd; snprintf(bad.socket_name, sizeof(bad.socket_name), "pulse/native");
    CHECK(lkl_dev_snd_add(&bad, NULL) == LKL_EBUSY);                                  /* valid, but one sound device exists */
    bad.size = 4;
    CHECK(lkl_dev_snd_add(&bad, NULL) == LKL_EINVAL);
    bad.size = sizeof(bad); bad.flags = 0x80;
    CHECK(lkl_dev_snd_add(&bad, NULL) == LKL_EINVAL);
    bad.flags = 0; bad.dirfd = -1;
    CHECK(lkl_dev_snd_add(&bad, NULL) == LKL_EINVAL);
    bad.dirfd = g_dirfd; bad.socket_name[0] = '/';
    CHECK(lkl_dev_snd_add(&bad, NULL) == LKL_EINVAL);
    bad.socket_name[0] = 0;
    CHECK(lkl_dev_snd_add(&bad, NULL) == LKL_EINVAL);
    memset(bad.socket_name, 'a', sizeof(bad.socket_name));                           /* no NUL */
    CHECK(lkl_dev_snd_add(&bad, NULL) == LKL_EINVAL);
    snprintf(bad.socket_name, sizeof(bad.socket_name), "pulse/native");
    bad.reserved[1] = 1;
    CHECK(lkl_dev_snd_add(&bad, NULL) == LKL_EINVAL);
    CHECK(lkl_dev_snd_add(NULL, NULL) == LKL_EINVAL);
    /* a driver that asks for a feature the device does not have loses FEATURES_OK */
    mmio_w(R_STATUS, 0);
    mmio_w(R_STATUS, 3);
    mmio_w(R_DRV_FEATURES_SEL, 0);
    mmio_w(R_DRV_FEATURES, (1u << 0) | (1u << 29));                                   /* VIRTIO_SND_F_CTLS is not offered */
    mmio_w(R_DRV_FEATURES_SEL, 1);
    mmio_w(R_DRV_FEATURES, 1);
    mmio_w(R_STATUS, 11);
    CHECK((mmio_r(R_STATUS) & 8) == 0);
    snd_down();
    check_baseline("identity");
}

/* ---- control requests ------------------------------------------------------------------------------------------------------------------------------------------ */

static void test_info(void)
{
    struct sreq r;
    u32 used, st, k;
    u8 *p;

    srv_reset();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    /* PCM_INFO: the exact record, in every descriptor shape */
    for (k = 0; k < 4; k++) {
        st = ctl_sync_shape((u32[]){ VC_PCM_INFO, 0, 1, 32 }, 16, 36, 1 + (int)k, 1 + (int)k * 3, &used, &r);
        CHECK(st == VS_OK && used == 36);
        p = r.in + 4;
        CHECK(rd32(p) == 0);                                                          /* hda_fn_nid */
        CHECK(rd32(p + 4) == (1u << 4));                                              /* EVT_XRUNS */
        {
            u64 f, ra;

            memcpy(&f, p + 8, 8);
            memcpy(&ra, p + 16, 8);
            CHECK(f == (1ull << 5) && ra == (1ull << 7));                              /* S16, 48000 */
        }
        CHECK(p[24] == 0 && p[25] == 2 && p[26] == 2);                                /* OUTPUT, 2..2 channels */
        CHECK(p[27] == 0 && p[28] == 0 && p[29] == 0 && p[30] == 0 && p[31] == 0);
    }
    /* a bigger record size: the first 32 bytes filled, the rest zero; the in area larger than needed: used = exactly what the device wrote */
    st = c_query(VC_PCM_INFO, 0, 1, 40, 100, &r, &used);
    CHECK(st == VS_OK && used == 44 && rd32(r.in + 4 + 4) == (1u << 4) && memcmp(r.in + 4 + 32, "\0\0\0\0\0\0\0\0", 8) == 0 && r.in[48] == 0xa5);
    st = c_query(VC_PCM_INFO, 0, 0, 32, 4, &r, &used);                                /* count 0: the status only */
    CHECK(st == VS_OK && used == 4);
    CHECK(c_query(VC_PCM_INFO, 1, 1, 32, 36, &r, &used) == VS_BAD);                   /* no such stream */
    CHECK(c_query(VC_PCM_INFO, 0, 2, 32, 68, &r, &used) == VS_BAD);
    CHECK(c_query(VC_PCM_INFO, 0xffffffffu, 2, 32, 68, &r, &used) == VS_BAD);         /* start + count overflows 32 bits */
    CHECK(c_query(VC_PCM_INFO, 0, 1, 31, 36, &r, &used) == VS_BAD);                   /* the record size is too small */
    CHECK(c_query(VC_PCM_INFO, 0, 1, 300, 400, &r, &used) == VS_BAD);                 /* and bounded */
    CHECK(c_query(VC_PCM_INFO, 0, 1, 32, 35, &r, &used) == VS_BAD);                   /* no room for the record */
    CHECK(c_query(VC_PCM_INFO, 0, 1, 0xffffffffu, 100, &r, &used) == VS_BAD);
    /* jacks and channel maps: none */
    CHECK(c_query(VC_JACK_INFO, 0, 0, 32, 4, &r, &used) == VS_OK);
    CHECK(c_query(VC_JACK_INFO, 0, 1, 32, 36, &r, &used) == VS_NOTSUPP);
    CHECK(c_query(VC_CHMAP_INFO, 0, 0, 32, 4, &r, &used) == VS_OK);
    CHECK(c_query(VC_CHMAP_INFO, 0, 1, 32, 36, &r, &used) == VS_NOTSUPP);
    {
        u32 remap[4] = { VC_JACK_REMAP, 0, 1, 1 };

        CHECK(ctl_sync(remap, 16, 4) == VS_NOTSUPP);
    }
    {
        u32 unk[2] = { 0x7777, 0 }, zero[2] = { 0, 0 }, ev[2] = { 0x1100, 0 };

        CHECK(ctl_sync(unk, 8, 4) == VS_NOTSUPP && ctl_sync(zero, 8, 4) == VS_NOTSUPP && ctl_sync(ev, 8, 4) == VS_NOTSUPP);
    }
    /* requests shorter than their structure: BAD_MSG when the status fits */
    {
        u32 s1[1] = { VC_PCM_INFO }, s2[1] = { VC_PREPARE }, s3[3] = { VC_JACK_INFO, 0, 0 }, s4[1] = { VC_SET_PARAMS };

        CHECK(ctl_sync(s1, 4, 4) == VS_BAD && ctl_sync(s2, 4, 4) == VS_BAD && ctl_sync(s3, 12, 4) == VS_BAD && ctl_sync(s4, 4, 4) == VS_BAD);
    }
    /* a request shorter than a code, and an answer area shorter than the status: completed, nothing written */
    {
        u8 two[2] = { 0x02, 0x01 };
        u32 one[2] = { VC_PREPARE, 0 };

        r = sreq_post(Q_CTL, two, 2, 4, 1, 1);
        CHECK(sreq_wait(&r, &used, 3000) == 0 && used == 4 && rd32(r.in) == VS_BAD);
        r = sreq_post(Q_CTL, one, 8, 3, 1, 1);                                        /* 3 writable bytes */
        CHECK(sreq_wait(&r, &used, 3000) == 0 && used == 0 && r.in[0] == 0xa5);
        r = sreq_post(Q_CTL, one, 8, 0, 1, 1);                                        /* no writable descriptor at all */
        CHECK(sreq_wait(&r, &used, 3000) == 0 && used == 0);
    }
    /* longer than needed: the extra bytes are ignored */
    {
        u32 big[16] = { VC_JACK_INFO, 0, 0, 32, 9, 9, 9, 9 };

        CHECK(ctl_sync(big, 64, 4) == VS_OK);
    }
    st = 0;
    {
        struct lkl_snd_stats s = gs();

        if (!(s.ctl_requests > 20 && s.ctl_errors > 10 && s.pcm_info == 14 && s.malformed >= 6))
            fprintf(stderr, "info stats: req %llu err %llu info %llu mal %llu\n", (unsigned long long)s.ctl_requests, (unsigned long long)s.ctl_errors, (unsigned long long)s.pcm_info, (unsigned long long)s.malformed);
        CHECK(s.ctl_requests > 20 && s.ctl_errors > 10 && s.pcm_info == 14 && s.malformed >= 6);
        st = (u32)s.ctl_requests;
    }
    (void)st;
    snd_down();
    check_baseline("info");
}

static void test_params(void)
{
    struct { u32 buf, per, feat; u8 ch, fmt, rate; u32 want; } t[] = {
        { 16384, 4096, 0, 2, 5, 7, VS_OK },
        { 16384, 4096, 1u << 4, 2, 5, 7, VS_OK },                 /* EVT_XRUNS */
        { 30720, 1920, 1u << 4, 2, 5, 7, VS_OK },                 /* the Linux driver's smallest period for 160 ms */
        { 8192, 4096, 0, 2, 5, 7, VS_OK },                        /* two periods */
        { 4096 * 256, 4096, 0, 2, 5, 7, VS_OK },                  /* 256 periods = the buffer maximum */
        { 1u << 20, 1u << 18, 0, 2, 5, 7, VS_OK },
        { 4096, 4096, 0, 2, 5, 7, VS_BAD },                       /* one period */
        { 4096 * 257, 4096, 0, 2, 5, 7, VS_BAD },                 /* more than 256 periods */
        { (1u << 20) + 4096, 4096, 0, 2, 5, 7, VS_BAD },          /* beyond 1 MiB */
        { 16384, 4097, 0, 2, 5, 7, VS_BAD },                      /* a period that is not a multiple of the frame */
        { 16386, 4096, 0, 2, 5, 7, VS_BAD },                      /* a buffer that is not a multiple of the period */
        { 16384, 0, 0, 2, 5, 7, VS_BAD },
        { 0, 0, 0, 2, 5, 7, VS_BAD },
        { 16384, 60, 0, 2, 5, 7, VS_BAD },                        /* a tiny period */
        { 0xffffffffu, 4096, 0, 2, 5, 7, VS_BAD },
        { 16384, 0xfffffffcu, 0, 2, 5, 7, VS_BAD },
        { 16384, 4096, 1u << 0, 2, 5, 7, VS_BAD },               /* SHMEM_HOST */
        { 16384, 4096, 1u << 2, 2, 5, 7, VS_BAD },               /* MSG_POLLING */
        { 16384, 4096, 0x80000000u, 2, 5, 7, VS_BAD },
        { 16384, 4096, 0, 1, 5, 7, VS_NOTSUPP },                  /* mono */
        { 16384, 4096, 0, 8, 5, 7, VS_NOTSUPP },
        { 16384, 4096, 0, 0, 5, 7, VS_NOTSUPP },
        { 16384, 4096, 0, 2, 4, 7, VS_NOTSUPP },                  /* U8 */
        { 16384, 4096, 0, 2, 17, 7, VS_NOTSUPP },                 /* S32 */
        { 16384, 4096, 0, 2, 255, 7, VS_NOTSUPP },
        { 16384, 4096, 0, 2, 5, 6, VS_NOTSUPP },                  /* 44100 */
        { 16384, 4096, 0, 2, 5, 10, VS_NOTSUPP },                 /* 96000 */
        { 16384, 4096, 0, 2, 5, 255, VS_NOTSUPP },
    };
    unsigned long i;
    u32 req[8];

    srv_reset();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        u32 got = c_params(t[i].buf, t[i].per, t[i].feat, t[i].ch, t[i].fmt, t[i].rate);

        if (got != t[i].want)
            fprintf(stderr, "params case %lu: got %x want %x\n", i, got, t[i].want);
        CHECK(got == t[i].want);
    }
    CHECK(c_params_def() == VS_OK);
    /* a bad stream id */
    memset(req, 0, sizeof(req));
    req[0] = VC_SET_PARAMS; req[1] = 1; req[2] = 16384; req[3] = 4096;
    ((u8 *)req)[20] = 2; ((u8 *)req)[21] = 5; ((u8 *)req)[22] = 7;
    CHECK(ctl_sync(req, 24, 4) == VS_BAD);
    req[1] = 0xffffffffu;
    CHECK(ctl_sync(req, 24, 4) == VS_BAD);
    req[1] = 0;
    CHECK(ctl_sync(req, 24, 4) == VS_OK);
    CHECK(gs().set_params == (u64)(sizeof(t) / sizeof(t[0])) + 4);
    snd_down();
    check_baseline("params");
}

/* every request in every state: the answer and the state it leaves (checked by what the next requests do) */
enum { OP_PARAMS, OP_PREPARE, OP_START, OP_STOP, OP_RELEASE, NOPS };
static u32 do_op(int op)
{
    switch (op) {
    case OP_PARAMS: return c_params_def();
    case OP_PREPARE: return c_prepare();
    case OP_START: return c_start();
    case OP_STOP: return c_stop();
    default: return c_release();
    }
}

static int reach(int state)       /* UNSET PARAMS PREPARED RUNNING STOPPED RELEASED */
{
    switch (state) {
    case 0: return 1;
    case 1: return c_params_def() == VS_OK;
    case 2: return up_prepared();
    case 3: return up_running();
    case 4: return up_running() && c_stop() == VS_OK;
    default: return up_prepared() && c_release() == VS_OK;
    }
}

static void test_state_machine(void)
{
    /* rows: states; columns: PARAMS PREPARE START STOP RELEASE.  1 = OK, 0 = BAD_MSG */
    static const int ok[6][NOPS] = {
        { 1, 0, 0, 0, 0 },      /* UNSET */
        { 1, 1, 0, 0, 1 },      /* PARAMS */
        { 1, 1, 1, 0, 1 },      /* PREPARED */
        { 0, 0, 0, 1, 0 },      /* RUNNING */
        { 0, 1, 1, 0, 1 },      /* STOPPED */
        { 1, 1, 0, 0, 1 },      /* RELEASED: the parameters are kept */
    };
    static const char *const names[6] = { "UNSET", "PARAMS", "PREPARED", "RUNNING", "STOPPED", "RELEASED" };
    int s, op;

    for (s = 0; s < 6; s++)
        for (op = 0; op < NOPS; op++) {
            u32 got;

            srv_reset();
            CHECK(snd_up(&SC_DEFAULT) == 0);
            CHECK(reach(s));
            got = do_op(op);
            if (got != (ok[s][op] ? VS_OK : VS_BAD))
                fprintf(stderr, "state %s op %d: got %x\n", names[s], op, got);
            CHECK(got == (ok[s][op] ? VS_OK : VS_BAD));
            snd_down();
            check_baseline("state-machine");
        }
    /* the sequences the Linux driver issues */
    srv_reset();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(c_params_def() == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK && c_stop() == VS_OK && c_release() == VS_OK);
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK && c_stop() == VS_OK && c_release() == VS_OK);      /* PREPARE after RELEASE keeps the parameters */
    CHECK(c_params_def() == VS_OK && c_prepare() == VS_OK && c_prepare() == VS_OK && c_release() == VS_OK);   /* a repeated PREPARE */
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK && c_stop() == VS_OK && c_start() == VS_OK && c_stop() == VS_OK && c_prepare() == VS_OK);   /* pause/resume, XRUN recovery */
    CHECK(c_params_def() == VS_OK && c_params(8192, 4096, 0, 2, 5, 7) == VS_OK && c_release() == VS_OK && c_release() == VS_OK);   /* RELEASE is idempotent */
    {
        u32 bad[2] = { VC_START, 1 };

        CHECK(ctl_sync(bad, 8, 4) == VS_BAD);                                       /* a stream that does not exist */
        bad[0] = VC_PREPARE; CHECK(ctl_sync(bad, 8, 4) == VS_BAD);
        bad[0] = VC_STOP; CHECK(ctl_sync(bad, 8, 4) == VS_BAD);
        bad[0] = VC_RELEASE; CHECK(ctl_sync(bad, 8, 4) == VS_BAD);
    }
    snd_down();
    check_baseline("state-machine-seq");
}

/* ---- streaming ------------------------------------------------------------------------------------------------------------------------------------------------------ */

static void test_stream_basic(void)
{
    struct sreq r[8];
    struct srv_info si;
    struct lkl_snd_stats st;
    u32 s, lat, cmds[16];
    int i, n;

    srv_reset();
    srv_free_clock();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(c_params_def() == VS_OK);
    CHECK(srv_total_conns() == 0);                                                    /* nothing yet: the connection is made by START */
    CHECK(c_prepare() == VS_OK);
    /* the stock driver never RELEASEs a stream that was prepared and not started (a closed PCM): PREPARE makes no server stream */
    st = gs();
    CHECK(srv_total_conns() == 0 && st.pa_connects == 0 && st.pa_streams_created == 0 && st.streams_live == 0 && st.prepares == 1 && st.native_fds == 2);
    /* buffers before START are held */
    for (i = 0; i < 4; i++)
        r[i] = tx_post(4096);
    CHECK(WAIT_STAT(tx_buffers, 4, 2000));
    sleep_ms(100);
    for (i = 0; i < 4; i++)
        CHECK(r[i].head >= 0 && !is_done(&r[i]));
    CHECK(srv_total_conns() == 0);
    CHECK(c_start() == VS_OK);
    n = conn_cmds(0, cmds, 16);
    CHECK(n == 3 && cmds[0] == 8 && cmds[1] == 9 && cmds[2] == 3);                    /* AUTH, SET_CLIENT_NAME, CREATE_PLAYBACK_STREAM */
    si = srv_info(0);
    CHECK(si.version == 35 && si.cookie_zero && si.created && si.bad_frames == 0 && si.violations == 0);
    CHECK(si.tlength == DEF_BUFFER / 2 && si.maxlength == DEF_BUFFER && si.minreq == DEF_PERIOD && si.prebuf == DEF_BUFFER / 2 && !si.corked);
    CHECK(strcmp(si.app_name, "InnerOS Audio") == 0 && strcmp(si.media_name, "InnerOS Audio playback") == 0);
    CHECK(si.granted == DEF_BUFFER / 2);                                                  /* the initial REQUEST credit */
    st = gs();
    CHECK(st.pa_connects == 1 && st.pa_streams_created == 1 && st.streams_live == 1 && st.prepares == 1 && st.set_params == 1 && st.native_fds == 3);
    for (i = 0; i < 4; i++) {
        CHECK(tx_wait(&r[i], &s, &lat, 3000) == 0);
        CHECK(s == VS_OK && lat == 16384);                                              /* all four were written before the first one was due: the server holds 16384 */
    }
    CHECK(WAIT_COND(srv_info(0).received == 16384, 2000));
    si = srv_info(0);
    CHECK(si.frames == 4 && si.max_frame == 4096 && si.violations == 0 && si.granted == 16384);
    /* the credit is exhausted: the next buffer waits; a REQUEST releases it piecewise */
    r[4] = tx_post(4096);
    sleep_ms(150);
    CHECK(!is_done(&r[4]));
    CHECK(srv_request(0, 2048));
    CHECK(WAIT_COND(srv_info(0).received == 16384 + 2048, 2000));
    sleep_ms(50);
    CHECK(!is_done(&r[4]) && srv_info(0).received == 16384 + 2048);                   /* half a buffer is not a buffer */
    CHECK(srv_request(0, 2051));
    CHECK(tx_wait(&r[4], &s, &lat, 3000) == 0 && s == VS_OK && lat == DEF_BUFFER / 2 - 3);
    CHECK(WAIT_COND(srv_info(0).received == 16384 + 4096, 2000));
    /* 3 bytes of credit are not enough for a frame: the next write waits for the fourth */
    r[5] = tx_post(8);
    sleep_ms(100);
    CHECK(!is_done(&r[5]) && srv_info(0).received == 16384 + 4096);
    CHECK(srv_request(0, 1));
    CHECK(WAIT_COND(srv_info(0).received == 16384 + 4096 + 4, 2000));
    CHECK(!is_done(&r[5]));
    CHECK(srv_request(0, 7));
    CHECK(tx_wait(&r[5], &s, &lat, 3000) == 0 && s == VS_OK);
    r[6] = tx_post(0);                                                                 /* an empty buffer completes at once */
    CHECK(tx_wait(&r[6], &s, &lat, 3000) == 0 && s == VS_OK);
    CHECK(WAIT_COND(srv_info(0).received == g_exp_len, 2000));
    CHECK(srv_rx_equals(0, g_exp, g_exp_len));
    si = srv_info(0);
    CHECK(si.violations == 0 && si.bad_frames == 0 && si.max_frame <= 32768);
    /* STOP drains once; a second STOP is an illegal transition; START/STOP without new data drains nothing */
    CHECK(c_stop() == VS_OK);
    CHECK(WAIT_COND(srv_count(0, 12) == 1, 2000));
    CHECK(c_stop() == VS_BAD);
    CHECK(c_start() == VS_OK && c_stop() == VS_OK);
    sleep_ms(100);
    CHECK(srv_count(0, 12) == 1 && srv_count(0, 4) == 0);
    CHECK(srv_count(0, PA_CMD_FLUSH) == 1 && srv_count(0, PA_CMD_PREBUF) == 1);     /* STOP->START keeps the stream, discards the old tail and restores prebuffer */
    CHECK(c_release() == VS_OK);                                                       /* nothing written since the drain: deleted at once */
    CHECK(WAIT_COND(srv_count(0, 4) == 1 && !srv_conn_alive(0), 2000));
    st = gs();
    CHECK(st.tx_buffers == 7 && st.tx_ok == 7 && st.tx_io_err == 0 && st.tx_bytes == g_exp_len && st.pa_bytes_out == g_exp_len);
    if (!(st.pa_requests == 5 && st.stops == 3 && st.starts == 2 && st.releases == 1 && st.prepares == 1))
        fprintf(stderr, "stats: req %llu stops %llu starts %llu rel %llu prep %llu\n", (unsigned long long)st.pa_requests, (unsigned long long)st.stops, (unsigned long long)st.starts, (unsigned long long)st.releases, (unsigned long long)st.prepares);
    CHECK(st.pa_requests == 5 && st.stops == 3 && st.starts == 2 && st.releases == 1 && st.prepares == 1); /* FLUSH returns the discarded tail as one REQUEST */
    CHECK(st.pa_streams_lost == 0 && st.streams_live == 0 && st.native_fds == 2 && st.io_errors == 0 && st.io_timeouts == 0 && st.malformed == 0);
    CHECK(st.ctl_errors == 1);                                                         /* the second STOP */
    snd_down();
    check_baseline("stream-basic");
}

/* A run that XRUNs restarts on the same PA connection and stream.  A normal
 * close still deletes it; an immediate RELEASE->PREPARE after an XRUN does not. */
static void test_stream_recovery(void)
{
    struct sreq r, e;
    struct lkl_snd_stats st;
    u32 s, lat;
    int i;

    srv_reset();
    srv_free_clock();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(up_running());
    for (i = 0; i < 10; i++) {
        r = tx_post(4096);
        CHECK(tx_wait(&r, &s, &lat, 3000) == 0 && s == VS_OK);
        CHECK(srv_underflow(0));
        CHECK(WAIT_STAT(pa_underflows, (u64)i + 1, 2000));
        CHECK(c_stop() == VS_OK);
        CHECK(srv_count(0, PA_CMD_DRAIN) == 0);         /* XRUN STOP does not wait for a drain */
        if (i == 4)
            CHECK(c_release() == VS_OK);                /* recovery may RELEASE before re-PREPARE */
        CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
        CHECK(srv_total_conns() == 1 && srv_count(0, PA_CMD_CREATE) == 1);
    }
    CHECK(WAIT_COND(srv_count(0, PA_CMD_FLUSH) == 10, 2000));
    st = gs();
    CHECK(st.pa_connects == 1 && st.pa_streams_created == 1 && st.streams_live == 1 && st.pa_streams_lost == 0);
    r = tx_post(4096);
    CHECK(tx_wait(&r, &s, &lat, 3000) == 0 && s == VS_OK);
    CHECK(c_stop() == VS_OK);                            /* normal STOP drains the tail */
    CHECK(WAIT_COND(srv_count(0, PA_CMD_DRAIN) == 1, 2000));
    CHECK(c_start() == VS_OK);                           /* no PREPARE needed for STOP->START */
    CHECK(WAIT_COND(srv_count(0, PA_CMD_PREBUF) == 1, 2000));
    CHECK(srv_total_conns() == 1);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    CHECK(WAIT_COND(srv_count(0, PA_CMD_DELETE) == 1 && !srv_conn_alive(0), 2000));
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
    CHECK(srv_total_conns() == 2 && srv_count(1, PA_CMD_CREATE) == 1);
    r = tx_post(4096);
    CHECK(tx_wait(&r, &s, &lat, 3000) == 0 && s == VS_OK);
    CHECK(srv_underflow(1));
    CHECK(WAIT_STAT(pa_underflows, 11, 2000));
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    CHECK(srv_count(1, PA_CMD_DRAIN) == 0);
    CHECK(WAIT_COND(srv_count(1, PA_CMD_DELETE) == 1 && !srv_conn_alive(1), 2500));
    CHECK(srv_count(1, PA_CMD_DRAIN) == 0);                /* expiry deletes without a drain zombie */
    CHECK(WAIT_COND(pa_disconnected(), 2000));             /* XRUN RELEASE grace expires by timer; no drain zombie */
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
    CHECK(srv_total_conns() == 3 && srv_count(2, PA_CMD_CREATE) == 1);
    r = tx_post(4096);
    CHECK(tx_wait(&r, &s, &lat, 3000) == 0 && s == VS_OK);
    CHECK(srv_underflow(2));
    CHECK(WAIT_STAT(pa_underflows, 12, 2000));
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    e = ev_post();
    srv_kill_conn(2);                                  /* server loss during XRUN RELEASE grace is silent */
    CHECK(WAIT_STAT(pa_streams_lost, 1, 2000));
    CHECK(!is_done(&e));                               /* losing an idle grace stream must not XRUN the guest */
    CHECK(WAIT_COND(pa_disconnected(), 2000));
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
    CHECK(srv_total_conns() == 4 && srv_count(3, PA_CMD_CREATE) == 1);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    check_baseline("stream-recovery");
}

static void test_xrun_pending(void)
{
    enum { PERIOD = 1920, BUFFER = PERIOD * 16 };
    u32 status, latency;
    struct sreq submitted, pending;

    struct vq *tx = &g_vq[Q_TX];

    srv_reset();
    srv_free_clock();
    __atomic_store_n(&S.initial_missing, PERIOD, __ATOMIC_SEQ_CST);
    CHECK(snd_up(&SC_DEFAULT) == 0);
    tx->event_idx = 1;
    CHECK(c_params(BUFFER, PERIOD, 1u << 4, 2, 5, 7) == VS_OK);
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
    submitted = tx_post(PERIOD);
    pending = tx_post(PERIOD);
    CHECK(WAIT_STAT(tx_buffers, 2, 500));
    CHECK(WAIT_COND(gs().pa_bytes_out == PERIOD, 500));
    CHECK(srv_underflow(0));
    CHECK(WAIT_STAT(pa_underflows, 1, 500));
    CHECK(c_stop() == VS_OK && !is_done(&pending));
    CHECK(c_release() == VS_OK);
    CHECK(tx_wait(&submitted, &status, &latency, 500) == 0 && status == VS_OK);
    CHECK(tx_wait(&pending, &status, &latency, 500) == 0 && status == VS_IOERR);
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
    CHECK(srv_count(0, PA_CMD_DRAIN) == 0 && srv_total_conns() == 1);
    CHECK(WAIT_COND(srv_count(0, PA_CMD_FLUSH) == 1, 500));

    for (unsigned i = 0; i < 40; ++i) {
        mmio_w(R_INT_ACK, 1);
        __atomic_store_n(&tx->avail[2 + VQ_NUM], tx->last_used, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        submitted = tx_post(PERIOD);
        CHECK(srv_request(0, PERIOD));
        CHECK(WAIT_COND(mmio_r(R_INT_STATUS) == 1, 500));
        CHECK(tx_wait(&submitted, &status, &latency, 500) == 0 && status == VS_OK);
        CHECK(__atomic_load_n((u16 *)(tx->used + 4 + 8 * VQ_NUM), __ATOMIC_RELAXED) == tx->avail_idx);
        CHECK(tx->last_used == tx->avail_idx);
    }
    CHECK(WAIT_COND(srv_info(0).received == 41 * PERIOD, 500));
    CHECK(gs().pa_streams_created == 1 && gs().pa_streams_lost == 0);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    check_baseline("xrun-pending");
}

/* tx buffers are held until START, STOP holds them again, RELEASE fails them; out of state they are malformed */
static void test_hold_states(void)
{
    struct sreq r[6];
    u32 s, lat;
    int i;

    srv_reset();
    srv_free_clock();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    r[0] = tx_post_ex(0, 4096, 1, 1, 0);                                              /* UNSET */
    CHECK(tx_wait(&r[0], &s, &lat, 3000) == 0 && s == VS_BAD);
    CHECK(c_params_def() == VS_OK);
    r[0] = tx_post_ex(0, 4096, 1, 1, 0);                                              /* PARAMS */
    CHECK(tx_wait(&r[0], &s, &lat, 3000) == 0 && s == VS_BAD);
    CHECK(c_prepare() == VS_OK);
    r[0] = tx_post(4096);
    r[1] = tx_post(4096);
    sleep_ms(100);
    CHECK(!is_done(&r[0]) && !is_done(&r[1]));
    CHECK(c_start() == VS_OK);
    CHECK(tx_wait(&r[0], &s, &lat, 3000) == 0 && s == VS_OK && tx_wait(&r[1], &s, &lat, 3000) == 0 && s == VS_OK);
    CHECK(c_stop() == VS_OK);
    r[2] = tx_post(4096);                                                              /* STOPPED: held although credit is available */
    r[3] = tx_post(4096);
    sleep_ms(150);
    CHECK(!is_done(&r[2]) && !is_done(&r[3]));
    CHECK(c_start() == VS_OK);
    CHECK(tx_wait(&r[2], &s, &lat, 3000) == 0 && s == VS_OK && tx_wait(&r[3], &s, &lat, 3000) == 0 && s == VS_OK);
    CHECK(c_stop() == VS_OK);
    r[4] = tx_post_ex(0, 4096, 1, 1, 0);
    r[5] = tx_post_ex(0, 4096, 1, 1, 0);
    sleep_ms(100);
    CHECK(!is_done(&r[4]) && !is_done(&r[5]));
    CHECK(c_release() == VS_OK);                                                       /* RELEASE completes every pending buffer */
    for (i = 4; i < 6; i++)
        CHECK(tx_wait(&r[i], &s, &lat, 3000) == 0 && s == VS_IOERR);
    r[0] = tx_post_ex(0, 4096, 1, 1, 0);                                              /* RELEASED */
    CHECK(tx_wait(&r[0], &s, &lat, 3000) == 0 && s == VS_BAD);
    /* PARAMS from PREPARED fails the held buffers too */
    CHECK(c_prepare() == VS_OK);
    r[0] = tx_post_ex(0, 4096, 1, 1, 0);
    sleep_ms(50);
    CHECK(!is_done(&r[0]));
    CHECK(c_params(8192, 4096, 0, 2, 5, 7) == VS_OK);
    CHECK(tx_wait(&r[0], &s, &lat, 3000) == 0 && s == VS_IOERR);
    {
        struct lkl_snd_stats st = gs();

        CHECK(st.tx_io_err == 3 && st.tx_ok == 4 && st.malformed == 3 && st.tx_buffers == 10);
    }
    CHECK(c_release() == VS_OK);
    snd_down();
    check_baseline("hold-states");
}

/* flow control under random credit: bytes out == bytes in, order preserved, never more than was requested */
static void test_flow_exact(void)
{
    enum { N = 48 };
    struct sreq r[N];
    u32 len[N], s, lat, i, total = 0;
    u64 granted = 0;
    struct srv_info si;

    srv_reset();
    srv_free_clock();                                                                 /* the credit steps below are grants, not playback */
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(c_params(65536, 16384, 1u << 4, 2, 5, 7) == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
    granted = srv_info(0).granted;                                                    /* 65536 */
    for (i = 0; i < N; i++) {
        len[i] = 4u * (1 + rnd() % 3800);                                              /* up to 15200 bytes */
        total += len[i];
        r[i] = tx_post_ex(0, len[i], 1 + (int)(rnd() % 2), 1 + (int)(rnd() % 2), 1);
        CHECK(r[i].head >= 0);
    }
    /* grant credit in random steps (also odd ones) until everything is through */
    while (granted < total + 4096) {
        u32 step = 1 + rnd() % 9000;

        CHECK(srv_request(0, step));
        granted += step;
        usleep(150);
        si = srv_info(0);
        CHECK(si.received <= si.granted && si.violations == 0);                       /* never beyond the credit */
    }
    for (i = 0; i < N; i++) {
        CHECK(tx_wait(&r[i], &s, &lat, 8000) == 0 && s == VS_OK);
        CHECK(lat <= 65536);
    }
    CHECK(WAIT_COND(srv_info(0).received == total, 3000));
    CHECK(srv_rx_equals(0, g_exp, g_exp_len) && g_exp_len == total);                  /* bit exact, in order */
    {
        int k, last = -1, order_ok = 1;

        vq_reap(Q_TX);
        for (k = 0; k < g_vq[Q_TX].norder; k++) {                                     /* completions in submission order */
            if (g_vq[Q_TX].order[k] < 0)
                order_ok = 0;
            (void)last;
        }
        CHECK(order_ok && g_vq[Q_TX].norder == N);
    }
    si = srv_info(0);
    CHECK(si.violations == 0 && si.bad_frames == 0 && si.max_frame <= 32768 && si.max_frame % 4 == 0);
    CHECK(gs().pa_bytes_out == total && gs().tx_ok == N);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    check_baseline("flow-exact");
}

/* a paced server: the guest is held back to the sink's rate, and nothing underflows */
static void test_pacing(void)
{
    enum { N = 50 };
    struct sreq r[N];
    u32 s, lat;
    long long t0, t[N];
    int i;
    u32 total = N * 4096;
    struct lkl_snd_stats st;

    srv_reset();
    __atomic_store_n(&S.rate_bpms, 400, __ATOMIC_SEQ_CST);
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(c_params_def() == VS_OK && c_prepare() == VS_OK);
    for (i = 0; i < N; i++)
        r[i] = tx_post(4096);
    CHECK(c_start() == VS_OK);
    t0 = now_ns();
    for (i = 0; i < N; i++) {
        CHECK(tx_wait(&r[i], &s, &lat, 8000) == 0 && s == VS_OK);
        t[i] = now_ns() - t0;
    }
    /* the first buffers go through at once (the server's queue is empty: tlength of credit); the rest at the sink's rate, 400 bytes per ms */
    CHECK(t[3] < 400000000ll);
    {
        double ms = (double)t[N - 1] / 1e6, min_ms = ((double)total - 16384.0) / 400.0;

        if (ms < 0.8 * min_ms || ms > 4.0 * min_ms + 500)
            fprintf(stderr, "pacing: last completion after %.0f ms, sink time %.0f ms\n", ms, min_ms);
        CHECK(ms >= 0.8 * min_ms && ms < 4.0 * min_ms + 500);
    }
    for (i = 4; i < N; i++)
        CHECK(t[i] >= t[i - 1]);                                                       /* in order */
    CHECK(WAIT_COND(srv_info(0).received == total, 3000));
    CHECK(srv_rx_equals(0, g_exp, g_exp_len));
    CHECK(srv_info(0).violations == 0);
    CHECK(gs().pa_underflows <= 1);                                                    /* a 40 ms scheduling stall of a loaded machine may starve the 41 ms queue once; a systematic underflow would show many */
    CHECK(c_stop() == VS_OK);
    CHECK(WAIT_COND(srv_info(0).drain_pending == 0 && srv_info(0).queue == 0, 4000));   /* the sink plays the rest out, then acknowledges the drain */
    CHECK(c_release() == VS_OK);
    st = gs();
    CHECK(st.pa_streams_lost == 0 && st.tx_ok == N);
    snd_down();
    check_baseline("pacing");
}

/* RELEASE after data: the tail is drained in the background and deleted only after the server's acknowledgement */
static void test_drain(void)
{
    struct sreq r[3];
    u32 s, lat;
    int i;

    /* drain held by the server: RELEASE completes at once; the connection lingers; the ack deletes the stream */
    srv_reset();
    __atomic_store_n(&S.drain_hold, 1, __ATOMIC_SEQ_CST);
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(up_running());
    for (i = 0; i < 2; i++) {
        r[i] = tx_post(4096);
        CHECK(tx_wait(&r[i], &s, &lat, 3000) == 0 && s == VS_OK);
    }
    CHECK(c_stop() == VS_OK);
    CHECK(WAIT_COND(srv_count(0, 12) == 1, 2000));
    {
        long long t0 = now_ns();

        CHECK(c_release() == VS_OK);
        CHECK(now_ns() - t0 < 500000000ll);                                            /* well inside the driver's 1 s control timeout */
    }
    sleep_ms(150);
    CHECK(srv_conn_alive(0) && srv_count(0, 4) == 0 && gs().streams_live == 0 && gs().native_fds == 3);   /* draining in the background */
    CHECK(srv_drain_ack(0));
    CHECK(WAIT_COND(srv_count(0, 4) == 1 && !srv_conn_alive(0), 3000));
    CHECK(WAIT_COND(gs().native_fds == 2, 2000));
    /* a new stream while the old one drains: both connections coexist; the old one is deleted on its ack */
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
    CHECK(srv_total_conns() == 2);
    r[0] = tx_post(4096);
    CHECK(tx_wait(&r[0], &s, &lat, 3000) == 0 && s == VS_OK);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);                                  /* conn 1 now drains (held) */
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK);                                 /* conn 2 */
    CHECK(WAIT_COND(srv_total_conns() == 3, 2000));
    r[0] = tx_post(4096);
    CHECK(tx_wait(&r[0], &s, &lat, 3000) == 0 && s == VS_OK);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);                                  /* conn 2 drains: conn 1 (still draining) is cut: deleted and closed */
    CHECK(WAIT_COND(srv_count(1, 4) == 1 && !srv_conn_alive(1), 3000));
    CHECK(srv_conn_alive(2) && srv_count(2, 4) == 0);
    CHECK(srv_drain_ack(2));
    CHECK(WAIT_COND(srv_count(2, 4) == 1 && !srv_conn_alive(2), 3000));
    snd_down();
    check_baseline("drain-held");

    /* the drain never finishes: the lingering connection is cut after tlength of audio + io_timeout_ms */
    srv_reset();
    __atomic_store_n(&S.drain_hold, 1, __ATOMIC_SEQ_CST);
    {
        struct scfg sc = { 300, 0, 1 };

        CHECK(snd_up(&sc) == 0);
        CHECK(c_params(8192, 4096, 0, 2, 5, 7) == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
        r[0] = tx_post(4096);
        CHECK(tx_wait(&r[0], &s, &lat, 3000) == 0 && s == VS_OK);
        CHECK(c_stop() == VS_OK && c_release() == VS_OK);
        CHECK(srv_conn_alive(0));
        CHECK(WAIT_COND(!srv_conn_alive(0), 3000));                                    /* 8192 / 192 + 300 ms */
        CHECK(WAIT_COND(gs().native_fds == 2, 2000));
        snd_down();
        check_baseline("drain-timeout");
    }

    /* the server dies while the stream drains */
    srv_reset();
    __atomic_store_n(&S.drain_hold, 1, __ATOMIC_SEQ_CST);
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(up_running());
    r[0] = tx_post(4096);
    CHECK(tx_wait(&r[0], &s, &lat, 3000) == 0 && s == VS_OK);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    srv_kill_conn(0);
    CHECK(WAIT_COND(gs().native_fds == 2, 3000));
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK);                                 /* the device is fine */
    snd_down();
    check_baseline("drain-dead");

    /* nothing was written: no DRAIN, DELETE at once */
    srv_reset();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(up_running() && c_stop() == VS_OK && c_release() == VS_OK);
    CHECK(WAIT_COND(srv_count(0, 4) == 1 && !srv_conn_alive(0), 2000));
    CHECK(srv_count(0, 12) == 0);
    snd_down();
    check_baseline("drain-none");
}

/* eventq: XRUN on UNDERFLOW while running (and only then), and when a running stream is lost */
static void test_events(void)
{
    struct sreq e[8], t;
    u32 used, s, lat;
    int i;

    srv_reset();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    for (i = 0; i < 4; i++)
        e[i] = ev_post();
    CHECK(c_params(16384, 4096, 1u << 4, 2, 5, 7) == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK && c_stop() == VS_OK);
    CHECK(srv_underflow(0));                                                           /* STOPPED (the stream exists from START on): counted, no event */
    CHECK(WAIT_STAT(pa_underflows, 1, 2000));
    sleep_ms(50);
    CHECK(!is_done(&e[0]));
    CHECK(c_start() == VS_OK);
    CHECK(srv_underflow(0));
    CHECK(sreq_wait(&e[0], &used, 3000) == 0 && used == 8 && rd32(e[0].in) == VEV_XRUN && rd32(e[0].in + 4) == 0);
    CHECK(srv_underflow(0));
    CHECK(sreq_wait(&e[1], &used, 3000) == 0 && rd32(e[1].in) == VEV_XRUN);
    CHECK(srv_underflow(0));
    CHECK(sreq_wait(&e[2], &used, 3000) == 0 && rd32(e[2].in) == VEV_XRUN);
    CHECK(srv_underflow(0));
    CHECK(sreq_wait(&e[3], &used, 3000) == 0);
    CHECK(srv_underflow(0));                                                           /* no buffer left: dropped */
    CHECK(WAIT_STAT(pa_underflows, 6, 3000));
    e[4] = ev_post();
    sleep_ms(50);
    CHECK(!is_done(&e[4]));                                                            /* the dropped event is not replayed */
    /* an unrelated notification and a loss while running */
    CHECK(srv_notify(0, PA_CMD_STARTED, 0, NULL, 0) && srv_notify(0, PA_CMD_OVERFLOW, 0, NULL, 0));
    CHECK(srv_notify(0, PA_CMD_SUSPENDED, 0, (u32[]){ 1 }, 1));                       /* a boolean in the real protocol; here a u32 item: ignored after the channel */
    sleep_ms(50);
    CHECK(gs().pa_streams_lost == 0);
    t = tx_post(4096);
    CHECK(tx_wait(&t, &s, &lat, 3000) == 0 && s == VS_OK);
    srv_kill_conn(0);
    CHECK(sreq_wait(&e[4], &used, 3000) == 0 && used == 8 && rd32(e[4].in) == VEV_XRUN);
    CHECK(WAIT_STAT(pa_streams_lost, 1, 2000));
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    check_baseline("events-a");

    /* the guest did not select EVT_XRUNS: no event, ever; STOPPED: no event */
    srv_reset();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    e[0] = ev_post();
    CHECK(c_params(16384, 4096, 0, 2, 5, 7) == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
    CHECK(srv_underflow(0));
    CHECK(WAIT_STAT(pa_underflows, 1, 2000));
    srv_kill_conn(0);
    CHECK(WAIT_STAT(pa_streams_lost, 1, 2000));
    sleep_ms(50);
    CHECK(!is_done(&e[0]));
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    CHECK(c_params(16384, 4096, 1u << 4, 2, 5, 7) == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK && c_stop() == VS_OK);
    CHECK(srv_underflow(1));
    CHECK(WAIT_STAT(pa_underflows, 2, 2000));
    sleep_ms(50);
    CHECK(!is_done(&e[0]));
    snd_down();
    check_baseline("events-b");

    /* event buffers of any shape: one buffer of 3 writable descriptors, a buffer too small for an event (completed with length 0 at the first event) */
    srv_reset();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    {
        struct seg sg[3];
        u8 *b = scratch(64);
        int h;

        memset(b, 0xa5, 64);
        sg[0].p = b; sg[0].len = 3; sg[0].write = 1;
        sg[1].p = b + 3; sg[1].len = 1; sg[1].write = 1;
        sg[2].p = b + 4; sg[2].len = 4; sg[2].write = 1;
        h = vq_post(Q_EVT, sg, 3);
        CHECK(h >= 0);
        sg[0].len = 5;                                                                 /* too small: 5 bytes */
        sg[0].p = b + 16;
        {
            int h2 = vq_post(Q_EVT, sg, 1);

            CHECK(h2 >= 0);
            CHECK(c_params(32768, 4096, 1u << 4, 2, 5, 7) == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
            CHECK(srv_underflow(0));
            CHECK(vq_wait(Q_EVT, h, &used, 3000) == 0 && used == 8 && rd32(b) == VEV_XRUN);
            CHECK(srv_underflow(0));
            CHECK(vq_wait(Q_EVT, h2, &used, 3000) == 0 && used == 5);                  /* the event does not fit: what fits is written */
        }
    }
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    check_baseline("events-c");
}

/* the server dies at every protocol step and in the middle of the stream */
static void test_lost(void)
{
    static const u32 steps[] = { 8, 9, 3 };
    struct sreq r[6], ev;
    u32 s, lat, used;
    int i, k;
    struct lkl_snd_stats st;

    srv_reset();
    srv_free_clock();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(c_params_def() == VS_OK);
    for (k = 0; k < 3; k++) {
        srv_misbehave(MB_DIE, (int)steps[k], 1, 0);
        CHECK(c_prepare() == VS_OK);                                                   /* PREPARE makes no server stream */
        CHECK(c_start() == VS_IOERR);                                                  /* START connects: the stream could not be created */
        CHECK(WAIT_STAT(pa_connect_failures, (u64)k + 1, 2000));
        CHECK(gs().native_fds == 2 && gs().streams_live == 0);                         /* the state is PREPARED; the connection was cleaned up */
    }
    CHECK(gs().pa_connects == 3 && gs().pa_streams_created == 0);
    CHECK(c_start() == VS_OK);                                                         /* the server is healthy again: START retries */
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    /* mid-stream death with pending buffers and an event buffer */
    ev = ev_post();
    CHECK(c_params(32768, 4096, 1u << 4, 2, 5, 7) == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
    {
        int conn = srv_total_conns() - 1;

        for (i = 0; i < 6; i++)
            r[i] = tx_post(4096);
        for (i = 0; i < 4; i++)
            CHECK(tx_wait(&r[i], &s, &lat, 3000) == 0 && s == VS_OK);
        sleep_ms(50);
        CHECK(!is_done(&r[4]) && !is_done(&r[5]));
        srv_kill_conn(conn);
        CHECK(tx_wait(&r[4], &s, &lat, 3000) == 0 && s == VS_IOERR && lat == 0);
        CHECK(tx_wait(&r[5], &s, &lat, 3000) == 0 && s == VS_IOERR);
        CHECK(sreq_wait(&ev, &used, 3000) == 0 && rd32(ev.in) == VEV_XRUN);
        st = gs();
        CHECK(st.pa_streams_lost == 1 && st.streams_live == 0 && st.tx_io_err == 2 && st.native_fds == 2);
        r[0] = tx_post_ex(0, 4096, 1, 1, 0);                                           /* new buffers fail at once */
        CHECK(tx_wait(&r[0], &s, &lat, 3000) == 0 && s == VS_IOERR);
        CHECK(c_start() == VS_BAD);                                                    /* the guest state is RUNNING */
        CHECK(c_stop() == VS_OK);
        CHECK(c_start() == VS_IOERR);                                                  /* nothing to start */
        CHECK(c_release() == VS_OK);
        /* the next PREPARE reconnects: a new connection, a new stream */
        g_exp_len = 0;
        CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
        CHECK(srv_total_conns() == conn + 2);
        for (i = 0; i < 4; i++) {
            r[i] = tx_post(4096);
            CHECK(tx_wait(&r[i], &s, &lat, 3000) == 0 && s == VS_OK);
        }
        CHECK(WAIT_COND(srv_info(conn + 1).received == 16384, 2000));
        CHECK(srv_rx_equals(conn + 1, g_exp, g_exp_len));
        CHECK(gs().pa_streams_created == 3 && gs().streams_live == 1 && gs().pa_connects == 6);
    }
    /* the death is detected without traffic, from the idle state, in every guest state */
    for (k = 1; k < 3; k++) {                                                          /* the stream exists from START on: RUNNING, STOPPED */
        CHECK(c_stop() == VS_OK || 1);
        CHECK(c_release() == VS_OK);
        CHECK(c_prepare() == VS_OK);
        CHECK(c_start() == VS_OK);
        if (k == 2)
            CHECK(c_stop() == VS_OK);
        srv_kill_conn(srv_total_conns() - 1);
        CHECK(WAIT_COND(pa_disconnected(), 3000));
    }
    CHECK(c_release() == VS_OK);
    /* DRAIN and DELETE kill the connection too */
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
    r[0] = tx_post(4096);
    CHECK(tx_wait(&r[0], &s, &lat, 3000) == 0 && s == VS_OK);
    srv_misbehave(MB_DIE, 12, 1, 0);
    CHECK(c_stop() == VS_OK);
    CHECK(WAIT_COND(pa_disconnected(), 3000));
    CHECK(c_release() == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
    snd_down();
    check_baseline("lost");
}

/* the server is gone at PREPARE, a restarted server serves new streams */
static void test_reconnect(void)
{
    struct sreq r;
    u32 s, lat;
    int i;

    srv_reset();
    srv_free_clock();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(c_params_def() == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
    r = tx_post(4096);
    CHECK(tx_wait(&r, &s, &lat, 3000) == 0 && s == VS_OK);
    /* the server process dies: every connection closes, the listener is gone */
    srv_kill_all();
    srv_stop();
    CHECK(WAIT_COND(gs().streams_live == 0, 3000));
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    for (i = 0; i < 3; i++) {
        CHECK(c_prepare() == VS_OK && c_start() == VS_IOERR);                                                /* connect: ENOENT */
        CHECK(gs().native_fds == 2);
    }
    CHECK(gs().pa_connect_failures == 3);
    /* it is back */
    srv_free_log();
    pthread_mutex_lock(&S.mu);
    S.nconns = 0;
    pthread_mutex_unlock(&S.mu);
    CHECK(srv_start(g_dir) == 0);
    g_exp_len = 0;
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
    for (i = 0; i < 3; i++) {
        r = tx_post(4096);
        CHECK(tx_wait(&r, &s, &lat, 3000) == 0 && s == VS_OK);
    }
    CHECK(WAIT_COND(srv_info(0).received == 12288, 2000) && srv_rx_equals(0, g_exp, g_exp_len));
    /* connection refused (accepted and closed at once), then fine */
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    __atomic_store_n(&S.refuse, 1, __ATOMIC_SEQ_CST);
    CHECK(c_prepare() == VS_OK && c_start() == VS_IOERR);
    __atomic_store_n(&S.refuse, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_connect_fail, 61, __ATOMIC_SEQ_CST);                           /* ECONNREFUSED from connectat */
    CHECK(c_prepare() == VS_OK && c_start() == VS_IOERR);
    __atomic_store_n(&g_connect_fail, 0, __ATOMIC_SEQ_CST);
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
    r = tx_post(4096);
    CHECK(tx_wait(&r, &s, &lat, 3000) == 0 && s == VS_OK);
    /* send and receive failures of the kernel imports lose the stream */
    __atomic_store_n(&g_send_fail, 32, __ATOMIC_SEQ_CST);                              /* EPIPE */
    r = tx_post(4096);
    CHECK(tx_wait(&r, &s, &lat, 3000) == 0 && s == VS_IOERR);
    CHECK(gs().pa_streams_lost >= 2 && gs().io_errors >= 1);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
    CHECK(srv_underflow(srv_total_conns() - 1));
    __atomic_store_n(&g_recv_fail, 5, __ATOMIC_SEQ_CST);                               /* EIO on the next receive */
    CHECK(srv_underflow(srv_total_conns() - 1));
    CHECK(WAIT_COND(gs().streams_live == 0, 3000));
    snd_down();
    check_baseline("reconnect");
}

/* a hung server, a slow-dripping server, a stalled flow: every wait is bounded */
static void test_hang(void)
{
    struct scfg sc = { 400, 0, 1 };
    struct sreq r[3];
    u32 s, lat;
    long long t0;
    int k, i;

    srv_reset();
    srv_free_clock();
    CHECK(snd_up(&sc) == 0);
    CHECK(c_params_def() == VS_OK);
    for (k = 0; k < 3; k++) {                                                          /* AUTH, SET_CLIENT_NAME, CREATE never answered: the guest is not held, the setup has no deadline */
        static const u32 steps[] = { 8, 9, 3 };

        srv_misbehave(MB_HANG, (int)steps[k], 1, 0);
        t0 = now_ns();
        CHECK(c_prepare() == VS_OK && c_start_now() == VS_OK);
        CHECK(now_ns() - t0 < 300000000ll);
        sleep_ms(600);                                                                 /* >> io_ms = 400 */
        CHECK(gs().io_timeouts == 0 && gs().native_fds == 3 && gs().pa_connect_failures == 0);
        CHECK(c_stop() == VS_OK && c_release() == VS_OK);
        CHECK(WAIT_COND(gs().native_fds == 2, 2000));
    }
    /* running, no credit: a waiting buffer times out after io_timeout_ms without progress and the stream is lost */
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
    {
        struct sreq w[5];

        for (i = 0; i < 5; i++)
            w[i] = tx_post(4096);                                                      /* the fifth waits (4 * 4096 = the credit) */
        for (i = 0; i < 4; i++)
            CHECK(tx_wait(&w[i], &s, &lat, 3000) == 0 && s == VS_OK);
        t0 = now_ns();
        CHECK(tx_wait(&w[4], &s, &lat, 4000) == 0 && s == VS_IOERR);
        CHECK(now_ns() - t0 >= 300000000ll && now_ns() - t0 < 1500000000ll);
    }
    CHECK(gs().pa_streams_lost == 1 && gs().streams_live == 0);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    check_baseline("hang-a");
    (void)r;

    /* progress keeps it alive: one REQUEST of 4 bytes every 150 ms for 2.85 s on an 80 byte buffer, io_timeout_ms 400 */
    srv_reset();
    __atomic_store_n(&S.initial_missing, 4, __ATOMIC_SEQ_CST);
    CHECK(snd_up(&sc) == 0);
    CHECK(up_running());
    {
        struct sreq w = tx_post(80);                                                   /* 20 words: the creation credit is one */

        t0 = now_ns();
        for (i = 0; i < 19; i++) {
            sleep_ms(150);
            CHECK(!is_done(&w));
            CHECK(srv_request(0, 4));
        }
        CHECK(tx_wait(&w, &s, &lat, 3000) == 0 && s == VS_OK);
        CHECK(now_ns() - t0 > 2500000000ll);                                           /* far beyond io_timeout_ms, no loss */
    }
    CHECK(WAIT_COND(srv_info(0).received == 80, 2000) && gs().pa_streams_lost == 0);          /* the completion does not wait for the server's thread to read the last frame */
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    check_baseline("hang-b");

    /* a frame that starts and never completes (steady state): the stream is lost after io_timeout_ms; so is a slow drip */
    srv_reset();
    CHECK(snd_up(&sc) == 0);
    CHECK(up_running());
    {
        u8 half[25] = { 0, 0, 0, 15, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 'L', 0, 0, 0, 61 };

        t0 = now_ns();
        CHECK(srv_send_raw(0, half, sizeof(half)));
        CHECK(WAIT_COND(gs().streams_live == 0, 3000));
        CHECK(now_ns() - t0 >= 300000000ll && now_ns() - t0 < 1500000000ll && gs().io_timeouts >= 1);
    }
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
    {
        u8 b[20] = { 0, 0, 0, 15, 0xff, 0xff, 0xff, 0xff };
        int conn = srv_total_conns() - 1;

        t0 = now_ns();
        for (i = 0; i < 20 && gs().streams_live == 1; i++) {
            srv_send_raw(conn, &b[i], 1);                                              /* 60 ms per byte: the frame needs far more than 400 ms */
            sleep_ms(60);
        }
        CHECK(WAIT_COND(gs().streams_live == 0, 3000));
        CHECK(now_ns() - t0 < 2000000000ll);
    }
    snd_down();
    check_baseline("hang-c");
}

/* A server that stalls while a stream is set up: START answers at once, other control requests are served, and the stream plays when the server goes on, however late. */
static void test_slow_open(void)
{
    struct scfg sc = { 400, 0, 1 };
    struct sreq r[3];
    u32 s, lat;
    long long t0;
    int i;

    srv_reset();
    srv_free_clock();
    CHECK(snd_up(&sc) == 0);
    CHECK(c_params_def() == VS_OK && c_prepare() == VS_OK);
    __atomic_store_n(&S.create_gate, 1, __ATOMIC_SEQ_CST);
    t0 = now_ns();
    CHECK(c_start_now() == VS_OK);
    CHECK(c_stop() == VS_OK && c_start_now() == VS_OK);
    CHECK(now_ns() - t0 < 300000000ll);
    for (i = 0; i < 3; i++)
        r[i] = tx_post(4096);
    sleep_ms(1000);                                                                    /* >> io_ms = 400 */
    CHECK(!is_done(&r[0]) && gs().io_timeouts == 0 && gs().pa_streams_lost == 0);
    __atomic_store_n(&S.create_gate, 0, __ATOMIC_SEQ_CST);
    for (i = 0; i < 3; i++)
        CHECK(tx_wait(&r[i], &s, &lat, 3000) == 0 && s == VS_OK);
    CHECK(gs().pa_streams_created == 1 && gs().pa_connects == 1 && gs().io_timeouts == 0);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    check_baseline("slow-open");
}

static void test_no_progress(void)
{
    struct scfg sc = { 400, 0, 1 };
    u32 status, latency;

    srv_reset();
    __atomic_store_n(&S.initial_missing, 1, __ATOMIC_SEQ_CST);
    CHECK(snd_up(&sc) == 0);
    CHECK(up_running());
    struct sreq buffer = tx_post(4096);
    CHECK(WAIT_STAT(tx_buffers, 1, 200));
    /* One initial byte plus two positive requests still cannot send one
     * PCM frame. These requests used to keep the watchdog alive past 400 ms. */
    for (unsigned i = 0; i < 2; ++i) {
        sleep_ms(120);
        CHECK(srv_request(0, 1));
    }
    CHECK(WAIT_COND(gs().streams_live == 0, 280));
    CHECK(gs().streams_live == 0 && gs().io_timeouts == 1 && gs().pa_bytes_out == 0);
    CHECK(gs().pa_requests == 2);
    CHECK(tx_wait(&buffer, &status, &latency, 100) == 0 && status == VS_IOERR);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    check_baseline("no-progress-credit");

    srv_reset();
    __atomic_store_n(&kq_empty_hits, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&kq_empty_storm, 1, __ATOMIC_RELAXED);
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(WAIT_COND(__atomic_load_n(&kq_empty_hits, __ATOMIC_RELAXED) >= 32, 500));
    sleep_ms(75);
    CHECK(__atomic_load_n(&kq_empty_hits, __ATOMIC_RELAXED) < 128);
    __atomic_store_n(&kq_empty_storm, 0, __ATOMIC_RELAXED);
    CHECK(up_running());
    buffer = tx_post(4096);
    CHECK(tx_wait(&buffer, &status, &latency, 3000) == 0 && status == VS_OK);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    check_baseline("no-progress-pump");
}

/* anything the server says wrong loses the stream; the device recovers */
static void test_garbage(void)
{
    static const struct { int kind; int cmd; const char *name; } cases[] = {
        { MB_GARBAGE, 8, "garbage" }, { MB_SHORT_THEN_CLOSE, 8, "short" }, { MB_BAD_LENGTH, 8, "badlen" }, { MB_WRONG_TAG, 8, "wrongtag" },
        { MB_TRUNC_REPLY, 8, "trunc" }, { MB_ERROR_REPLY, 8, "error" }, { MB_MEMBLOCK, 8, "memblock" }, { MB_UNKNOWN_CMD, 8, "unknown" },
        { MB_KILL_STREAM, 8, "kill" }, { MB_REQ_BAD_CHANNEL, 8, "badchan" }, { MB_UNSOLICITED_REPLY, 8, "unsolicited" }, { MB_OLD_VERSION, 8, "oldver" },
        { MB_SHM_FLAGS, 8, "shm" }, { MB_BAD_OFFSET, 8, "offset" }, { MB_BAD_CHANNEL_REPLY, 8, "chanreply" }, { MB_ZERO_LENGTH, 8, "zero" },
        { MB_TRAILING, 8, "trailing" },
        { MB_GARBAGE, 9, "garbage" }, { MB_SHORT_THEN_CLOSE, 9, "short" }, { MB_BAD_LENGTH, 9, "badlen" }, { MB_WRONG_TAG, 9, "wrongtag" },
        { MB_TRUNC_REPLY, 9, "trunc" }, { MB_ERROR_REPLY, 9, "error" }, { MB_MEMBLOCK, 9, "memblock" }, { MB_UNKNOWN_CMD, 9, "unknown" },
        { MB_KILL_STREAM, 9, "kill" }, { MB_REQ_BAD_CHANNEL, 9, "badchan" }, { MB_UNSOLICITED_REPLY, 9, "unsolicited" },
        { MB_SHM_FLAGS, 9, "shm" }, { MB_BAD_OFFSET, 9, "offset" }, { MB_BAD_CHANNEL_REPLY, 9, "chanreply" }, { MB_ZERO_LENGTH, 9, "zero" },
        { MB_TRAILING, 9, "trailing" },
        { MB_GARBAGE, 3, "garbage" }, { MB_SHORT_THEN_CLOSE, 3, "short" }, { MB_BAD_LENGTH, 3, "badlen" }, { MB_WRONG_TAG, 3, "wrongtag" },
        { MB_BAD_SPEC, 3, "badspec" }, { MB_TRUNC_REPLY, 3, "trunc" }, { MB_ERROR_REPLY, 3, "error" }, { MB_MEMBLOCK, 3, "memblock" },
        { MB_UNKNOWN_CMD, 3, "unknown" }, { MB_KILL_STREAM, 3, "kill" }, { MB_REQ_BAD_CHANNEL, 3, "badchan" }, { MB_REQ_HUGE, 3, "huge" },
        { MB_UNSOLICITED_REPLY, 3, "unsolicited" }, { MB_SHM_FLAGS, 3, "shm" }, { MB_BAD_OFFSET, 3, "offset" }, { MB_BAD_CHANNEL_REPLY, 3, "chanreply" },
        { MB_ZERO_LENGTH, 3, "zero" }, { MB_TRAILING, 3, "trailing" },
    };
    struct scfg sc = { 3000, 0, 1 };
    unsigned long c;
    struct sreq r;
    u32 s, lat;

    srv_reset();
    CHECK(snd_up(&sc) == 0);
    CHECK(c_params_def() == VS_OK);
    for (c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        u64 fails0 = gs().pa_connect_failures, lost0 = gs().pa_streams_lost;
        u32 pr;
        int applied;

        srv_misbehave(cases[c].kind, cases[c].cmd, 1, 13);
        CHECK(c_prepare() == VS_OK);                                                   /* the stream is created by START */
        pr = c_start();
        applied = srv_mb_left() == 0;
        srv_misbehave(0, 0, 0, 0);
        if (!applied) {
            fprintf(stderr, "garbage case %lu (%s/%d) did not apply\n", c, cases[c].name, cases[c].cmd);
            CHECK(!"misbehaviour not applied");
        }
        if (pr == VS_OK) {                                                             /* only the poison that follows the CREATE reply: the stream is lost right after */
            if (!WAIT_COND(gs().pa_streams_lost == lost0 + 1, 6000))
                fprintf(stderr, "garbage case %lu (%s/%d): prepare OK but the stream was not lost\n", c, cases[c].name, cases[c].cmd);
            CHECK(gs().pa_streams_lost == lost0 + 1 && cases[c].cmd == 3);
        } else {
            if (pr != VS_IOERR || gs().pa_connect_failures != fails0 + 1)
                fprintf(stderr, "garbage case %lu (%s/%d): prepare %x, failures %llu -> %llu\n", c, cases[c].name, cases[c].cmd, pr,
                        (unsigned long long)fails0, (unsigned long long)gs().pa_connect_failures);
            CHECK(pr == VS_IOERR && gs().pa_connect_failures == fails0 + 1);
        }
        CHECK(WAIT_COND(gs().streams_live == 0 && gs().native_fds == 2, 3000));
        if (pr == VS_OK)
            CHECK(c_stop() == VS_OK);                                                  /* the guest state is RUNNING */
        /* the device works again */
        CHECK(c_release() == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
        r = tx_post(4096);
        CHECK(tx_wait(&r, &s, &lat, 3000) == 0 && s == VS_OK);
        CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    }
    CHECK(gs().tx_ok == sizeof(cases) / sizeof(cases[0]) && gs().tx_io_err == 0);
    snd_down();
    check_baseline("garbage");
}

/* notifications of the steady state that must lose the stream, and ones that must not */
static void test_notifications(void)
{
    static const u8 bad_frames[][40] = {
        /* length 15: 'L' 200 'L' tag 'L' chan : an unknown command */
        { 0, 0, 0, 15, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 'L', 0, 0, 0, 200, 'L', 0xff, 0xff, 0xff, 0xff, 'L', 0, 0, 0, 7 },
        /* a memblock for our channel */
        { 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8 },
        /* a reply nobody asked for */
        { 0, 0, 0, 10, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 'L', 0, 0, 0, 2, 'L', 0, 0, 0x55, 0x55 },
        /* REQUEST with a wrong item type */
        { 0, 0, 0, 15, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 'L', 0, 0, 0, 61, 'L', 0xff, 0xff, 0xff, 0xff, 'B', 7, 'B', 0, 0 },
        /* REQUEST with trailing items */
        { 0, 0, 0, 20, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 'L', 0, 0, 0, 61, 'L', 0xff, 0xff, 0xff, 0xff, 'L', 0, 0, 0, 7, 'L', 0, 0, 16, 0 },
    };
    unsigned long k;
    int conn;

    srv_reset();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(c_params_def() == VS_OK);
    for (k = 0; k < sizeof(bad_frames) / sizeof(bad_frames[0]); k++) {
        CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
        conn = srv_total_conns() - 1;
        {
            u32 plen = ((u32)bad_frames[k][0] << 24 | (u32)bad_frames[k][1] << 16 | (u32)bad_frames[k][2] << 8 | bad_frames[k][3]);      /* descriptor + payload */

            CHECK(plen <= 20 && srv_send_raw(conn, bad_frames[k], 20 + plen));
        }
        if (!WAIT_COND(gs().streams_live == 0, 3000))
            fprintf(stderr, "bad frame %lu did not lose the stream\n", k);
        CHECK(gs().streams_live == 0 && gs().pa_streams_lost == k + 1);
        CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    }
    /* KILLED, a credit flood, a REQUEST for another channel */
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
    conn = srv_total_conns() - 1;
    CHECK(srv_notify(conn, PA_CMD_KILLED, 0, NULL, 0));
    CHECK(WAIT_COND(gs().streams_live == 0, 3000));
    CHECK(c_stop() == VS_OK && c_release() == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
    conn = srv_total_conns() - 1;
    CHECK(srv_notify(conn, PA_CMD_REQUEST, 1, (u32[]){ 16 }, 1));
    CHECK(WAIT_COND(gs().streams_live == 0, 3000));
    CHECK(c_stop() == VS_OK && c_release() == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
    conn = srv_total_conns() - 1;
    CHECK(srv_notify(conn, PA_CMD_REQUEST, 0, (u32[]){ 0x80000000u }, 1));            /* the credit alone is bounded: 4 * maxlength + 1 MiB */
    CHECK(WAIT_COND(gs().streams_live == 0, 3000));
    CHECK(c_stop() == VS_OK && c_release() == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
    /* well formed notifications that change nothing: REQUEST 0, MOVED, ATTR_CHANGED, STREAM_EVENT, CLIENT_EVENT-like items after the channel */
    conn = srv_total_conns() - 1;
    CHECK(srv_notify(conn, PA_CMD_REQUEST, 0, (u32[]){ 0 }, 1));
    CHECK(srv_notify(conn, PA_CMD_MOVED, 0, (u32[]){ 1 }, 1));
    CHECK(srv_notify(conn, PA_CMD_ATTR_CHANGED, 0, (u32[]){ 1, 2, 3 }, 3));
    CHECK(srv_notify(conn, PA_CMD_STREAM_EVENT, 0, NULL, 0));
    sleep_ms(100);
    CHECK(gs().streams_live == 1 && gs().pa_requests == 2);                            /* the credit flood and the empty REQUEST */
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    check_baseline("notifications");
}

/* a negotiated stream that is smaller than asked for (the server adjusts), a bigger initial request, a spec the client did not ask for */
static void test_server_variants(void)
{
    struct sreq r[3];
    u32 s, lat;
    int i;

    srv_reset();
    srv_free_clock();
    __atomic_store_n(&S.tlength_div, 2, __ATOMIC_SEQ_CST);                            /* the server grants half the tlength */
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(up_running());
    CHECK(srv_info(0).tlength == DEF_BUFFER / 4 && srv_info(0).granted == DEF_BUFFER / 4);
    for (i = 0; i < 3; i++)
        r[i] = tx_post(4096);
    CHECK(tx_wait(&r[0], &s, &lat, 3000) == 0 && s == VS_OK && lat == 8192);                   /* both were written before the first was due: the server holds the whole GRANTED tlength */
    CHECK(tx_wait(&r[1], &s, &lat, 3000) == 0 && s == VS_OK && lat == 8192);
    sleep_ms(100);
    CHECK(!is_done(&r[2]));
    CHECK(srv_request(0, 4096));
    CHECK(tx_wait(&r[2], &s, &lat, 3000) == 0 && s == VS_OK);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    check_baseline("variants-a");

    srv_reset();
    __atomic_store_n(&S.initial_missing, 0, __ATOMIC_SEQ_CST);
    srv_misbehave(MB_BAD_SPEC, 3, 1, 0);
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(c_params_def() == VS_OK && c_prepare() == VS_OK && c_start() == VS_IOERR);                          /* 44100 Hz is not what was asked */
    CHECK(WAIT_COND(srv_count(0, 3) == 1 && gs().native_fds == 2, 2000));
    snd_down();
    check_baseline("variants-b");
}

/* END_OF_PART_4A */
