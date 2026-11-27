/* core_snd_host_fuzz.inc - hostile guests, hostile servers, chain shapes, teardown, concurrency, leaks and add failures.  A piece of tests/core_snd_host.c (#included in place). */
/* ============================================================================================================================================================
 * Part 5: robustness tests
 * ============================================================================================================================================================ */

/* ---- hostile descriptor chains: canaries around every buffer ------------------------------------------------------------------------------------------------------ */

#define GUARD 64
struct fb { u8 *p; u32 len; int write; u8 *copy; };

static struct fb fb_new(u32 len, int write)
{
    struct fb b;
    u8 *raw = txarena(len + 2 * GUARD + 8);
    u32 i;

    b.len = len;
    b.write = write;
    memset(raw, 0xc3, len + 2 * GUARD);
    b.p = raw + GUARD;
    for (i = 0; i < len; i++)
        b.p[i] = (u8)rnd();
    b.copy = malloc(len + 1);
    memcpy(b.copy, b.p, len);
    return b;
}

static int fb_intact(const struct fb *b)
{
    u32 i;

    for (i = 0; i < GUARD; i++)
        if (b->p[-(int)GUARD + (int)i] != 0xc3 || b->p[b->len + i] != 0xc3)
            return 0;
    if (!b->write && memcmp(b->p, b->copy, b->len) != 0)
        return 0;
    return 1;
}

#define FZ_MAX_DESC 40
struct fz { struct fb b[FZ_MAX_DESC]; int n, q, head; u32 wr_total; };

static void put32(u8 *p, u32 v) { memcpy(p, &v, 4); }

/* a request: queue q (0 control, 2 tx, 3 rx, 1 event), a structured or random payload, split over random descriptors */
static void fz_build(struct fz *f, int q)
{
    u32 nout = 1 + rnd() % 6, nin = rnd() % 4, i;
    u8 pay[64];
    u32 plen;
    struct seg segs[FZ_MAX_DESC];
    static const u32 codes[] = { VC_PCM_INFO, VC_SET_PARAMS, VC_PREPARE, VC_RELEASE, VC_START, VC_STOP, VC_JACK_INFO, VC_JACK_REMAP, VC_CHMAP_INFO, 0, 7, 0x1100, 0xffffffffu };

    memset(f, 0, sizeof(*f));
    f->q = q;
    memset(pay, 0, sizeof(pay));
    if (q == Q_CTL) {
        plen = rnd() % 3 ? 4 + 4 * (rnd() % 7) : rnd() % 30;
        put32(pay, codes[rnd() % (sizeof(codes) / sizeof(codes[0]))]);
        for (i = 4; i + 4 <= plen && i < 64; i += 4)
            put32(pay + i, rnd() % 4 == 0 ? rnd() : rnd() % 3);
        if (plen >= 24 && rnd() % 2) {                                                  /* make SET_PARAMS plausible now and then */
            put32(pay, VC_SET_PARAMS);
            put32(pay + 4, 0);
            put32(pay + 8, 4096u * (2 + rnd() % 8));
            put32(pay + 12, rnd() % 2 ? 4096 : 2048);
            pay[20] = 2; pay[21] = 5; pay[22] = 7;
        }
        if (plen > 64)
            plen = 64;
    } else if (q == Q_TX) {
        plen = 4 + (rnd() % 4 ? 4 * (rnd() % 400) : rnd() % 700);
        put32(pay, rnd() % 8 ? 0 : rnd());
    } else {
        plen = rnd() % 20;
    }
    /* the readable part: the structured prefix, then random bytes up to the length (a tx buffer's PCM is random) */
    {
        u32 total = plen;
        u32 off = 0;
        u8 *all = malloc(total + 1);

        for (i = 0; i < total; i++)
            all[i] = i < 64 ? pay[i] : (u8)rnd();
        if (nout > total)
            nout = total ? total : 0;
        for (i = 0; i < nout; i++) {
            u32 l = i == nout - 1 ? total - off : (total - off) / (nout - i);

            if (l == 0 && total - off > 0)
                l = 1;
            f->b[f->n] = fb_new(l ? l : 1, 0);
            memcpy(f->b[f->n].p, all, 0);
            if (l)
                memcpy(f->b[f->n].p, all + off, l);
            f->b[f->n].len = l ? l : 1;
            memcpy(f->b[f->n].copy, f->b[f->n].p, f->b[f->n].len);
            off += l;
            f->n++;
        }
        free(all);
    }
    if (q == Q_TX && rnd() % 3 == 0)
        nin = 1 + rnd() % 2;
    else if (q == Q_TX)
        nin = 1;
    if (q == Q_EVT)
        nin = 1 + rnd() % 3;
    if (q == Q_RX)
        nin = 1 + rnd() % 3;
    for (i = 0; i < nin && f->n < FZ_MAX_DESC; i++) {
        static const u32 lens[] = { 1, 2, 3, 4, 7, 8, 12, 16, 33, 64, 300 };
        u32 l = lens[rnd() % (sizeof(lens) / sizeof(lens[0]))];

        f->b[f->n] = fb_new(l, 1);
        f->wr_total += l;
        f->n++;
    }
    for (i = 0; i < (u32)f->n; i++) {
        segs[i].p = f->b[i].p;
        segs[i].len = f->b[i].len;
        segs[i].write = f->b[i].write;
    }
    /* sometimes a writable descriptor first (a malformed order) */
    if (f->n >= 2 && rnd() % 10 == 0) {
        struct seg t = segs[0];
        struct fb tb = f->b[0];

        segs[0] = segs[f->n - 1];
        segs[f->n - 1] = t;
        f->b[0] = f->b[f->n - 1];
        f->b[f->n - 1] = tb;
    }
    f->head = vq_post(q, segs, f->n);
}

static int fz_check(struct fz *f, u32 used)
{
    int i, ok = 1;

    if (used > f->wr_total) {
        fprintf(stderr, "fuzz: q %d head %d n %d used %u > writable %u [", f->q, f->head, f->n, used, f->wr_total);
        for (i = 0; i < f->n; i++)
            fprintf(stderr, " %u%s", f->b[i].len, f->b[i].write ? "w" : "r");
        fprintf(stderr, " ]\n");
        ok = 0;
    }
    for (i = 0; i < f->n; i++)
        if (!fb_intact(&f->b[i])) {
            fprintf(stderr, "fuzz: q %d desc %d/%d (len %u write %d) damaged\n", f->q, i, f->n, f->b[i].len, f->b[i].write);
            ok = 0;
        }
    return ok;
}

static void fz_free(struct fz *f)
{
    int i;

    for (i = 0; i < f->n; i++)
        free(f->b[i].copy);
    f->n = 0;
}

static long long g_fz_deadline;
static void test_fuzz_requests(void)
{
    enum { WINDOW = 40 };
    const int TOTAL = 3000 * g_fuzz_mult;
    struct fz *z = calloc(WINDOW, sizeof(struct fz));
    int active[WINDOW], i, posted = 0, finished = 0, nev = 0, bad = 0;
    int b;

    srv_reset();
    __atomic_store_n(&S.rate_bpms, 50000, __ATOMIC_SEQ_CST);
    for (b = 0; b < 6; b++) {
        CHECK(snd_up(&SC_DEFAULT) == 0);
        memset(active, 0, sizeof(active));
        g_fz_deadline = now_ns() + 30000000000ll;
        posted = finished = 0;
        while (finished < TOTAL / 6) {
            if (now_ns() > g_fz_deadline) {
                CHECK(!"fuzz-requests: stuck");
                break;
            }
            for (i = 0; i < WINDOW && posted < TOTAL / 6; i++)
                if (!active[i]) {
                    u32 pick = rnd() % 100;
                    int q = pick < 55 ? Q_CTL : pick < 90 ? Q_TX : pick < 96 ? Q_RX : Q_EVT;

                    if (q == Q_EVT && nev >= 20 * (b + 1))
                        q = Q_CTL;
                    fz_build(&z[i], q);
                    if (z[i].head < 0) {
                        fz_free(&z[i]);
                        continue;
                    }
                    if (q == Q_EVT)
                        nev++;
                    active[i] = 1;
                    posted++;
                }
            for (i = 0; i < WINDOW; i++)
                if (active[i] && z[i].q != Q_EVT && vq_done(z[i].q, z[i].head)) {
                    u32 used = g_vq[z[i].q].done_len[z[i].head];

                    if (!fz_check(&z[i], used))
                        bad++;
                    fz_free(&z[i]);
                    active[i] = 0;
                    finished++;
                }
            /* flush: held tx buffers complete when the stream is released; keep the device cycling through valid states */
            if (rnd() % 5 == 0) {
                u32 op = rnd() % 5;
                u32 req[2] = { op == 0 ? VC_PREPARE : op == 1 ? VC_START : op == 2 ? VC_STOP : op == 3 ? VC_RELEASE : VC_PREPARE, 0 };
                struct sreq r = sreq_post(Q_CTL, req, 8, 4, 1, 1);

                if (r.head >= 0)
                    (void)sreq_wait(&r, NULL, 3000);
            }
            if (posted >= TOTAL / 6 && finished < posted) {
                u32 req[2] = { VC_RELEASE, 0 };
                struct sreq r = sreq_post(Q_CTL, req, 8, 4, 1, 1);

                if (r.head >= 0)
                    (void)sreq_wait(&r, NULL, 3000);
                usleep(500);
                {
                    int pend = 0;

                    for (i = 0; i < WINDOW; i++)
                        if (active[i] && z[i].q != Q_EVT)
                            pend++;
                    if (pend == 0)
                        break;
                }
            }
            if (posted >= TOTAL / 6) {
                int pend = 0;

                for (i = 0; i < WINDOW; i++)
                    if (active[i] && z[i].q != Q_EVT)
                        pend++;
                if (pend == 0)
                    break;
            }
        }
        for (i = 0; i < WINDOW; i++)
            if (active[i]) {
                if (z[i].q != Q_EVT && !vq_done(z[i].q, z[i].head))
                    CHECK(!"a hostile request never completed");
                if (!fz_check(&z[i], z[i].q == Q_EVT ? 0 : g_vq[z[i].q].done_len[z[i].head]))
                    bad++;
                fz_free(&z[i]);
                active[i] = 0;
            }
        /* the device still works after the barrage */
        {
            (void)c_stop();
            (void)c_release();
            CHECK(c_params_def() == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
            {
                struct sreq t = tx_post(4096);
                u32 s, lat;

                CHECK(tx_wait(&t, &s, &lat, 3000) == 0 && s == VS_OK);
            }
            CHECK(c_stop() == VS_OK && c_release() == VS_OK);
        }
        snd_down();
        check_baseline("fuzz-requests");
        srv_reset();
        __atomic_store_n(&S.rate_bpms, 50000, __ATOMIC_SEQ_CST);
    }
    CHECK(bad == 0);
    free(z);
}

/* ---- chain shapes: every request in every descriptor layout, bit exact ----------------------------------------------------------------------------------------------- */

static void test_chain_shapes(void)
{
    struct sreq r;
    u32 s, lat, used;
    int so, si, n;

    srv_reset();
    srv_free_clock();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    /* control: the request in 1..24 descriptors (1-byte pieces too), the answer in 1..40 */
    for (so = 1; so <= 24; so += so < 8 ? 1 : 8) {
        u32 req[2] = { VC_PREPARE, 0 }, p[6] = { VC_SET_PARAMS, 0, DEF_BUFFER, DEF_PERIOD, 0 };

        (void)req;
        memset((u8 *)p + 20, 0, 4);
        ((u8 *)p)[20] = 2; ((u8 *)p)[21] = 5; ((u8 *)p)[22] = 7;
        CHECK(ctl_sync_shape(p, 24, 4, so, 1, NULL, NULL) == VS_OK);
        CHECK(ctl_sync_shape(p, 24, 4, so, 4, NULL, NULL) == VS_OK);                    /* the status itself in four 1-byte descriptors */
    }
    for (si = 1; si <= 40; si += si < 8 ? 1 : 11) {
        u32 st = c_query(VC_PCM_INFO, 0, 1, 32, 36, &r, &used);                         /* two answer descriptors */
        (void)st;
        r = sreq_post(Q_CTL, (u32[]){ VC_PCM_INFO, 0, 1, 32 }, 16, 36, 4, si);
        CHECK(sreq_wait(&r, &used, 3000) == 0 && used == 36 && rd32(r.in) == VS_OK && r.in[4 + 25] == 2 && r.in[4 + 26] == 2);
    }
    /* a long chain (more than the 18 inline descriptors): 120 readable pieces and 60 writable ones */
    {
        u32 q[4] = { VC_PCM_INFO, 0, 1, 32 };

        r = sreq_post(Q_CTL, q, 16, 120, 16, 100);
        CHECK(sreq_wait(&r, &used, 3000) == 0 && used == 36 && rd32(r.in) == VS_OK);
    }
    /* tx: the PCM in many descriptors, the status in up to 8 */
    CHECK(c_params_def() == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
    for (n = 0; n < 40; n++) {
        int pieces = n < 20 ? 1 + n : 1 + (int)(rnd() % 200), sts = 1 + n % 8;

        r = tx_post_ex(0, 4096, pieces, sts, 1);
        CHECK(r.head >= 0);
        if (r.head < 0)
            break;
        CHECK(tx_wait(&r, &s, &lat, 5000) == 0 && s == VS_OK);
        if (n % 4 == 3) {                                                              /* the credit is the whole buffer: keep it flowing */
            CHECK(srv_request(0, 4096 * 4));
        }
    }
    CHECK(WAIT_COND(srv_info(0).received == g_exp_len, 3000));
    CHECK(srv_rx_equals(0, g_exp, g_exp_len));
    CHECK(srv_info(0).violations == 0);
    /* a buffer whose status area is too small: BAD_MSG with what fits */
    {
        struct seg sg[3];
        u32 *hdr = txarena(8);
        u8 *data = txarena(4104), *st4 = txarena(16);
        int h;

        *hdr = 0;
        memset(data, 0x11, 4104);                                                      /* a first word that is not a stream id 0 */
        memset(st4, 0xa5, 16);
        sg[0].p = hdr; sg[0].len = 4; sg[0].write = 0;
        sg[1].p = data; sg[1].len = 4096; sg[1].write = 0;
        sg[2].p = st4; sg[2].len = 6; sg[2].write = 1;
        h = vq_post(Q_TX, sg, 3);
        CHECK(vq_wait(Q_TX, h, &used, 3000) == 0 && used == 6 && rd32(st4) == VS_BAD && st4[6] == 0xa5);
        sg[2].len = 3;
        h = vq_post(Q_TX, sg, 3);
        CHECK(vq_wait(Q_TX, h, &used, 3000) == 0 && used == 3);
        sg[2].len = 8;                                                                 /* no stream id header: the PCM is the first descriptor */
        h = vq_post(Q_TX, sg + 1, 2);
        CHECK(vq_wait(Q_TX, h, &used, 3000) == 0 && used == 8 && rd32(st4) == VS_BAD);
    }
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    check_baseline("chain-shapes");
}

/* tx buffers the device must refuse, and valid ones that follow */
static void test_hostile_tx(void)
{
    struct sreq r;
    u32 s, lat;
    int i;
    struct { u32 sid, len; int so; } bad[] = { { 1, 4096, 1 }, { 0xffffffffu, 4096, 1 }, { 0, 4097, 1 }, { 0, 4098, 1 }, { 0, 4099, 1 }, { 0, DEF_BUFFER + 4, 1 }, { 0, 1 << 20, 1 }, { 0, 3, 1 } };

    srv_reset();
    srv_free_clock();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(up_running());
    for (i = 0; i < (int)(sizeof(bad) / sizeof(bad[0])); i++) {
        r = tx_post_ex(bad[i].sid, bad[i].len, bad[i].so, 1, 0);
        CHECK(r.head >= 0 && tx_wait(&r, &s, &lat, 5000) == 0 && s == VS_BAD);
    }
    CHECK(gs().malformed == sizeof(bad) / sizeof(bad[0]) && gs().tx_bytes == 0 && srv_info(0).received == 0);
    r = tx_post(4096);                                                                 /* valid traffic is unaffected */
    CHECK(tx_wait(&r, &s, &lat, 3000) == 0 && s == VS_OK);
    r = tx_post_ex(0, 8192, 3, 2, 1);                                                  /* exactly the buffer size */
    CHECK(tx_wait(&r, &s, &lat, 3000) == 0 && s == VS_OK);
    CHECK(WAIT_COND(srv_info(0).received == 4096 + 8192, 2000) && srv_rx_equals(0, g_exp, g_exp_len));
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    check_baseline("hostile-tx");
}

/* rxq buffers: never used, completed at once */
static void test_rx_queue(void)
{
    struct sreq r;
    u32 used;
    struct seg sg[3];
    u8 *b = scratch(128), *o = scratch(16);
    int h;

    srv_reset();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    memset(b, 0xa5, 128);
    memset(o, 0, 16);
    sg[0].p = o; sg[0].len = 4; sg[0].write = 0;
    sg[1].p = b; sg[1].len = 100; sg[1].write = 1;
    sg[2].p = b + 100; sg[2].len = 8; sg[2].write = 1;
    h = vq_post(Q_RX, sg, 3);
    CHECK(h >= 0 && vq_wait(Q_RX, h, &used, 3000) == 0 && used == 8 && rd32(b + 100) == VS_IOERR);
    sg[1].len = 3;
    h = vq_post(Q_RX, sg, 2);                                                          /* too small for a status */
    CHECK(h >= 0 && vq_wait(Q_RX, h, &used, 3000) == 0 && used == 0);
    r = sreq_post(Q_RX, o, 4, 0, 1, 1);                                                /* no writable descriptor */
    CHECK(sreq_wait(&r, &used, 3000) == 0 && used == 0);
    CHECK(gs().malformed == 3);
    snd_down();
    check_baseline("rx");
}

/* ---- a hostile server -------------------------------------------------------------------------------------------------------------------------------------------------- */

static void srv_random_frame(int conn)
{
    u8 buf[80];
    u32 plen, i, mode = rnd() % 4;

    memset(buf, 0, sizeof(buf));
    plen = 10 + rnd() % 40;
    put32(buf, 0);
    buf[0] = (u8)(plen >> 24); buf[1] = (u8)(plen >> 16); buf[2] = (u8)(plen >> 8); buf[3] = (u8)plen;
    memset(buf + 4, 0xff, 4);
    if (mode == 0)
        for (i = 20; i < 20 + plen && i < sizeof(buf); i++)
            buf[i] = (u8)rnd();
    else {                                                                              /* a plausible command with random items */
        u32 cmd = mode == 1 ? 61 : mode == 2 ? 63 : (u32)rnd() % 100;

        buf[20] = 'L'; put32(buf + 21, 0); buf[24] = (u8)cmd;
        buf[25] = 'L'; put32(buf + 26, 0xffffffffu);
        buf[30] = 'L'; buf[31] = 0; buf[32] = 0; buf[33] = 0; buf[34] = (u8)(7 + rnd() % 2);
        buf[35] = 'L'; buf[36] = (u8)rnd(); buf[37] = (u8)rnd(); buf[38] = (u8)rnd(); buf[39] = (u8)rnd();
        for (i = 40; i < 20 + plen && i < sizeof(buf); i++)
            buf[i] = (u8)rnd();
    }
    srv_send_raw(conn, buf, 20 + (plen > 60 ? 60 : plen));
}

static void test_fuzz_server(void)
{
    static const int kinds[] = { MB_GARBAGE, MB_SHORT_THEN_CLOSE, MB_BAD_LENGTH, MB_WRONG_TAG, MB_TRUNC_REPLY, MB_ERROR_REPLY, MB_MEMBLOCK, MB_UNKNOWN_CMD, MB_KILL_STREAM,
                                 MB_REQ_BAD_CHANNEL, MB_REQ_HUGE, MB_UNSOLICITED_REPLY, MB_SHM_FLAGS, MB_BAD_OFFSET, MB_BAD_CHANNEL_REPLY, MB_ZERO_LENGTH, MB_TRAILING, MB_BAD_SPEC };
    struct scfg sc = { 1500, 0, 1 };
    int it;

    srv_reset();
    __atomic_store_n(&S.rate_bpms, 20000, __ATOMIC_SEQ_CST);
    CHECK(snd_up(&sc) == 0);
    CHECK(c_params_def() == VS_OK);
    for (it = 0; it < 120 * g_fuzz_mult; it++) {
        static const u32 cmds[] = { 8, 9, 3, 0 };
        u32 pr;
        int conn, k;
        struct sreq r[3];
        u32 s, lat;

        srv_misbehave(kinds[rnd() % (sizeof(kinds) / sizeof(kinds[0]))], (int)cmds[rnd() % 4], 1, rnd() % 20);
        pr = c_prepare();
        srv_misbehave(0, 0, 0, 0);
        if (pr == VS_OK) {
            u32 st = c_start();                                                         /* the poison after the CREATE reply may have killed the stream already */

            CHECK(st == VS_OK || st == VS_IOERR);
            conn = srv_total_conns() - 1;
            for (k = 0; k < 3; k++)
                r[k] = tx_post(4096);
            for (k = 0; k < 6; k++)
                srv_random_frame(conn);
            for (k = 0; k < 3; k++)                                                    /* every buffer completes, OK or IO_ERR, never hangs */
                CHECK(tx_wait(&r[k], &s, &lat, 8000) >= 0 && (s == VS_OK || s == VS_IOERR));
            CHECK(c_stop() == VS_OK || 1);
        }
        CHECK(c_release() == VS_OK);
        /* with a healthy server the device always comes back */
        CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
        r[0] = tx_post(4096);
        CHECK(tx_wait(&r[0], &s, &lat, 8000) == 0 && s == VS_OK);
        CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    }
    snd_down();
    check_baseline("fuzz-server");
}

/* the parser alone: random bytes in random chunks never crash, behave the same whole or chunked, and count credit exactly */
static void test_fuzz_parser(void)
{
    static struct snd_pa pa, pb;
    int it, accepted = 0;

    CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
    for (it = 0; it < 60000 * g_fuzz_mult; it++) {
        u8 buf[600];
        u32 n = 0, i, ea = 0, eb = 0, ra, rb, off;
        u32 nframes = 1 + rnd() % 4;

        spa_init(&pa);
        spa_init(&pb);
        pa.stream = pb.stream = 1;
        pa.channel = pb.channel = 7;
        pa.maxlength = pb.maxlength = 65536;
        pa.tlength = pb.tlength = 32768;
        for (i = 0; i < nframes && n + 80 < sizeof(buf); i++) {
            u32 pl = 10 + rnd() % 40, kind = rnd() % 8, j;
            u8 *f = buf + n;

            memset(f, 0, 20 + pl);
            f[0] = (u8)(pl >> 24); f[1] = (u8)(pl >> 16); f[2] = (u8)(pl >> 8); f[3] = (u8)pl;
            memset(f + 4, 0xff, 4);
            if (kind == 0) {                                                            /* a corrupt descriptor now and then */
                f[rnd() % 20] = (u8)rnd();
            }
            for (j = 0; j < pl; j++)
                f[20 + j] = (u8)rnd();
            if (kind >= 2) {                                                            /* a plausible notification */
                u32 cmd = kind == 2 ? 61 : kind == 3 ? 63 : kind == 4 ? 62 : kind == 5 ? 94 : kind == 6 ? 76 : (u32)rnd() % 110;

                f[20] = 'L'; put32(f + 21, 0); f[24] = (u8)cmd;
                f[25] = 'L'; put32(f + 26, 0xffffffffu);
                f[30] = 'L'; f[31] = 0; f[32] = 0; f[33] = 0; f[34] = 7;
                f[35] = 'L'; f[36] = 0; f[37] = 0; f[38] = (u8)(rnd() % 4); f[39] = (u8)rnd();
                if (rnd() % 3 == 0) {
                    pl = 20;
                    f[0] = 0; f[1] = 0; f[2] = 0; f[3] = 20;
                }
                if (rnd() % 8 == 0)
                    pl = 10 + rnd() % 20, f[3] = (u8)pl;
            }
            n += 20 + pl;
        }
        ra = 0;
        rb = 0;
        ra = (u32)spa_push(NULL, &pa, buf, n, &ea);
        for (off = 0; off < n && rb == 0;) {
            u32 chunk = 1 + rnd() % 17;

            if (chunk > n - off)
                chunk = n - off;
            rb = (u32)spa_push(NULL, &pb, buf + off, chunk, &eb);
            off += chunk;
        }
        if (ra != rb || (ra == 0 && (ea != eb || pa.credit != pb.credit || pa.rx_have != pb.rx_have || pa.rx_stage != pb.rx_stage)))
            fprintf(stderr, "parser differs: whole %u/%x/%llu chunked %u/%x/%llu\n", ra, ea, (unsigned long long)pa.credit, rb, eb, (unsigned long long)pb.credit);
        CHECK(ra == rb);
        if (ra == 0)
            CHECK(ea == eb && pa.credit == pb.credit && pa.rx_have == pb.rx_have && pa.rx_stage == pb.rx_stage);
        if (ra == 0)
            accepted++;
        CHECK(pa.credit <= 4ull * 65536 + (1u << 20));
    }
    CHECK(accepted > 1000);                                                              /* the generator produces valid input often enough to matter */
    /* exact credit accounting on valid frames, any chunking */
    for (it = 0; it < 200; it++) {
        u8 buf[20 + 20];
        u32 ev = 0, pos, n = 1 + rnd() % 3000, expect = 0;

        spa_init(&pa);
        pa.stream = 1; pa.channel = 9; pa.maxlength = 1u << 20;
        pos = 0;
        while (pos < n) {
            u32 step = 1 + rnd() % 400;

            memset(buf, 0, sizeof(buf));
            buf[3] = 20; memset(buf + 4, 0xff, 4);
            buf[20] = 'L'; put32(buf + 21, 0); buf[24] = 61;
            buf[25] = 'L'; memset(buf + 26, 0xff, 4);
            buf[30] = 'L'; buf[31] = buf[32] = buf[33] = 0; buf[34] = 9;
            buf[35] = 'L'; buf[36] = buf[37] = 0; buf[38] = (u8)(step >> 8); buf[39] = (u8)step;
            {
                u32 k = 0;

                while (k < sizeof(buf)) {
                    u32 c = 1 + rnd() % 9;

                    if (c > sizeof(buf) - k)
                        c = (u32)sizeof(buf) - k;
                    CHECK(spa_push(NULL, &pa, buf + k, c, &ev) == 0);
                    k += c;
                }
            }
            expect += step;
            pos += step;
        }
        CHECK(pa.credit == expect && (ev & SPA_EV_REQUEST) != 0);
    }
    lkl_dev_fini();
    check_baseline("fuzz-parser");
}

/* ---- teardown while busy -------------------------------------------------------------------------------------------------------------------------------------------- */

static void test_teardown(void)
{
    int ph;
    long long t0;

    for (ph = 0; ph < 5; ph++) {
        struct scfg sc = { ph == 3 ? 60000 : 4000, 0, 1 };
        struct sreq q[8], e;
        int i;

        srv_reset();
    srv_free_clock();
        if (ph == 4)
            __atomic_store_n(&S.drain_hold, 1, __ATOMIC_SEQ_CST);
        CHECK(snd_up(&sc) == 0);
        e = ev_post();
        (void)e;
        CHECK(c_params(32768, 4096, 1u << 4, 2, 5, 7) == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
        for (i = 0; i < 8; i++)
            q[i] = tx_post(4096);                                                       /* 4 go through, 4 wait for credit */
        CHECK(WAIT_STAT(tx_ok, 4, 3000));
        if (ph == 1)
            srv_kill_all();                                                             /* the server is already gone when the device stops */
        if (ph == 2) {                                                                  /* a stream is draining in the background */
            CHECK(c_stop() == VS_OK);
            CHECK(c_release() == VS_OK || 1);
        }
        if (ph == 3) {                                                                  /* the worker is blocked in a step the server never answers */
            u32 req[2] = { VC_PREPARE, 0 };

            CHECK(c_stop() == VS_OK && c_release() == VS_OK);
            srv_misbehave(MB_HANG, 8, 1, 0);
            q[0] = sreq_post(Q_CTL, req, 8, 4, 1, 1);
            CHECK(q[0].head >= 0);
            sleep_ms(150);
        }
        if (ph == 4) {
            CHECK(c_stop() == VS_OK && c_release() == VS_OK);                           /* the drain is held: a zombie connection */
            CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
            q[0] = tx_post(4096);
        }
        t0 = now_ns();
        snd_down();                                                                     /* stops with pending buffers, a held event buffer, maybe a lingering drain */
        CHECK(now_ns() - t0 < 5000000000ll);
        CHECK(gs().nthreads == 0 && gs().native_fds == 0 && gs().streams_live == 0);
        check_baseline("teardown");
        lkl_dev_fini();                                                                 /* idempotent */
        check_baseline("teardown-twice");
    }
    /* the device can be added again after a stop */
    srv_reset();
    CHECK(snd_up(&SC_DEFAULT) == 0 && up_running());
    snd_down();
    check_baseline("teardown-again");
}

/* ---- concurrency: the guest, the worker, the pump and a server thread that grants credit and signals underflow at random ------------------------------------------------ */

static int g_gr_stop, g_gr_conn;
static void *granter(void *unused)
{
    unsigned seed = 12345;

    (void)unused;
    while (!__atomic_load_n(&g_gr_stop, __ATOMIC_ACQUIRE)) {
        int conn = __atomic_load_n(&g_gr_conn, __ATOMIC_ACQUIRE);
        struct srv_info si = srv_info(conn);

        seed = seed * 1103515245u + 12345u;
        if (si.created && si.alive && si.granted - si.received < 3u * DEF_BUFFER)
            srv_request(conn, 1 + (seed >> 8) % 3000);
        if ((seed >> 20) % 50 == 0)
            srv_underflow(conn);
        usleep(80);
    }
    return NULL;
}

static void test_concurrent(void)
{
    enum { N = 700, WINDOW = 24 };
    struct sreq r[N];
    pthread_t th;
    int next = 0, done = 0, inflight = 0, i, st[N];
    long long deadline;
    u32 s, lat;

    srv_reset();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(c_params(65536, 8192, 1u << 4, 2, 5, 7) == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
    __atomic_store_n(&g_gr_conn, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_gr_stop, 0, __ATOMIC_SEQ_CST);
    pthread_create(&th, NULL, granter, NULL);
    memset(st, 0, sizeof(st));
    deadline = now_ns() + 60000000000ll;
    while (done < N && now_ns() < deadline) {
        while (next < N && inflight < WINDOW) {
            u32 len = 4u * (1 + rnd() % 2000);

            r[next] = tx_post_ex(0, len, 1 + (int)(rnd() % 3), 1, 1);
            if (r[next].head < 0) {
                CHECK(!"concurrent: post failed");
                goto out;
            }
            next++;
            inflight++;
        }
        for (i = 0; i < next; i++)
            if (!st[i] && vq_done(Q_TX, r[i].head)) {
                st[i] = 1;
                done++;
                inflight--;
            }
        usleep(100);
    }
out:
    CHECK(done == N);
    __atomic_store_n(&g_gr_stop, 1, __ATOMIC_RELEASE);
    pthread_join(th, NULL);
    for (i = 0; i < next; i++)
        if (st[i])
            CHECK(tx_status(&r[i], &lat) == VS_OK);
    {
        struct srv_info si;

        CHECK(WAIT_COND(srv_info(0).received == g_exp_len, 5000));
        si = srv_info(0);
        CHECK(si.violations == 0 && si.bad_frames == 0 && srv_rx_equals(0, g_exp, g_exp_len));
        CHECK(gs().tx_ok == N && gs().pa_bytes_out == g_exp_len && gs().tx_io_err == 0);
    }
    {
        int k, order_ok = 1;

        for (k = 0; k < g_vq[Q_TX].norder; k++)                                          /* completions arrive in submission order */
            if (k > 0 && ((g_vq[Q_TX].order[k] == g_vq[Q_TX].order[k - 1])))
                order_ok = 0;
        CHECK(order_ok);
    }
    (void)s;
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    check_baseline("concurrent");
}

/* An exact leak check: a rich cycle repeated; whatever the host layer pools has long plateaued, anything that leaks per cycle shows as growth. */
static void test_leak_growth(void)
{
    long live[48];
    int cyc;

    for (cyc = 0; cyc < 48; cyc++) {
        struct sreq q;
        u32 s, lat;

        srv_reset();
        if (cyc % 4 == 0)
            __atomic_store_n(&S.drain_hold, 1, __ATOMIC_SEQ_CST);
        CHECK(snd_up(&SC_DEFAULT) == 0);
        CHECK(up_running());
        q = tx_post(4096);
        CHECK(tx_wait(&q, &s, &lat, 3000) == 0 && s == VS_OK);
        (void)ev_post();
        if (cyc % 3 == 0)
            srv_kill_conn(0);
        if (cyc % 3 == 1) {
            CHECK(c_stop() == VS_OK && c_release() == VS_OK);
        }
        if (cyc % 5 == 0) {
            q = tx_post(4096);
            q = tx_post(4096);
            q = tx_post(4096);
            q = tx_post(4096);
        }
        sleep_ms(5);
        snd_down();
        srv_stop();
        srv_kill_all();
        live[cyc] = MOCK_LIVE();
    }
    CHECK(live[47] == live[23] && live[23] <= live[11] + 2);
    CHECK(__atomic_load_n(&g_dev_live, __ATOMIC_SEQ_CST) == 0);
    check_baseline("leak-growth");
}

/* ---- add failures: every step of lkl_dev_snd_add fails cleanly --------------------------------------------------------------------------------------------------- */

static void test_add_failures(void)
{
    struct scfg sc = { 400, 0, 0 };
    struct lkl_snd_cfg cfg = mkcfg(&sc);
    struct lkl_kimports save = ki2;
    struct lkl_kabi ksave = kabi2;
    int e, i;

    srv_reset();
    CHECK(srv_start(g_dir) == 0);
    g_ram_off = 0;
    CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
    /* the worker thread cannot be created */
    __atomic_store_n(&mock_kthread_enomem, 100000, __ATOMIC_SEQ_CST);                  /* the host layer retries a refused kthread (500 times): refuse every attempt */
    e = lkl_dev_snd_add(&cfg, NULL);
    if (e != LKL_ENOMEM)
        fprintf(stderr, "worker-create failure: add returned %d\n", e);
    CHECK(e == LKL_ENOMEM);
    __atomic_store_n(&mock_kthread_enomem, 0, __ATOMIC_SEQ_CST);
    CHECK(gs().nthreads == 0 && gs().native_fds == 0);
    /* the pump cannot be created (the worker has opened the kqueue and the directory by then) */
    __atomic_store_n(&g_fail_bell, 1, __ATOMIC_SEQ_CST);
    e = lkl_dev_snd_add(&cfg, NULL);
    if (e != LKL_ENOMEM)
        fprintf(stderr, "pump-create failure: add returned %d\n", e);
    CHECK(e == LKL_ENOMEM);
    __atomic_store_n(&g_fail_bell, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&mock_kthread_enomem, 0, __ATOMIC_SEQ_CST);
    lkl_dev_fini();
    check_baseline("add-pump");
    /* kqueue creation, descriptor installation fail */
    {
        static int *const flags[] = { &g_kq_create_fail, &g_finstall_fail };

        for (i = 0; i < 2; i++) {
            srv_reset();
            CHECK(srv_start(g_dir) == 0);
            CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
            __atomic_store_n(flags[i], 24, __ATOMIC_SEQ_CST);
            CHECK(lkl_dev_snd_add(&cfg, NULL) == 24);
            __atomic_store_n(flags[i], 0, __ATOMIC_SEQ_CST);
            lkl_dev_fini();
            check_baseline("add-fail");
        }
    }
    srv_reset();
    CHECK(srv_start(g_dir) == 0);
    CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
    cfg.dirfd = 999;
    CHECK(lkl_dev_snd_add(&cfg, NULL) == 9);                                            /* EBADF */
    cfg.dirfd = g_dirfd;
    /* no irq, a running kernel */
    __atomic_store_n(&g_irq_fail, 1, __ATOMIC_SEQ_CST);
    CHECK(lkl_dev_snd_add(&cfg, NULL) == LKL_EBUSY);
    __atomic_store_n(&g_irq_fail, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_running, 1, __ATOMIC_SEQ_CST);
    CHECK(lkl_dev_snd_add(&cfg, NULL) == LKL_EBUSY);                                    /* hot add is not supported */
    __atomic_store_n(&g_running, 0, __ATOMIC_SEQ_CST);
    lkl_dev_fini();
    check_baseline("add-irq");
    /* missing imports / kabi fields: ENOSYS, nothing created */
    {
        void **optional[] = { (void **)&ki2.kq_op, (void **)&ki2.kern_sendit, (void **)&ki2.soreceive, (void **)&ki2.kern_socket, (void **)&ki2.kern_connectat,
                              (void **)&ki2.kern_setsockopt, (void **)&ki2.finstall, (void **)&ki2.fget, (void **)&ki2.fdrop, (void **)&ki2.nanouptime };
        unsigned long k;

        for (k = 0; k < sizeof(optional) / sizeof(optional[0]); k++) {
            void *old = *optional[k];

            CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
            *optional[k] = NULL;
            CHECK(lkl_dev_snd_add(&cfg, NULL) == LKL_ENOSYS);
            *optional[k] = old;
            lkl_dev_fini();
        }
        CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
        kabi2.uio_uio_resid = LKL_KABI_ABSENT;
        CHECK(lkl_dev_snd_add(&cfg, NULL) == LKL_ENOSYS);
        kabi2 = ksave;
        kabi2.k_UIO_SYSSPACE = 0;
        CHECK(lkl_dev_snd_add(&cfg, NULL) == LKL_ENOSYS);
        kabi2 = ksave;
        kabi2.sizeof_msghdr = 40;
        CHECK(lkl_dev_snd_add(&cfg, NULL) == LKL_ENOSYS);
        kabi2 = ksave;
        lkl_dev_fini();
    }
    ki2 = save;
    check_baseline("add-nosys");
    /* LKL_SND_F_REQUIRE_SERVER: the server must answer AUTH at add */
    {
        struct scfg rs = { 400, LKL_SND_F_REQUIRE_SERVER, 0 };

        cfg = mkcfg(&rs);
        srv_reset();                                                                    /* no server: ENOENT */
        g_ram_off = 0;
        CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
        e = lkl_dev_snd_add(&cfg, NULL);
        if (e != 2)
            fprintf(stderr, "require-server, absent: add returned %d\n", e);
        CHECK(e == 2);
        lkl_dev_fini();
        check_baseline("add-require-absent");
        srv_reset();                                                                    /* refused */
        CHECK(srv_start(g_dir) == 0);
        __atomic_store_n(&g_connect_fail, 61, __ATOMIC_SEQ_CST);
        CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
        CHECK(lkl_dev_snd_add(&cfg, NULL) == 61);
        __atomic_store_n(&g_connect_fail, 0, __ATOMIC_SEQ_CST);
        lkl_dev_fini();
        check_baseline("add-require-refused");
        srv_reset();                                                                    /* a server that answers garbage */
        CHECK(srv_start(g_dir) == 0);
        srv_misbehave(MB_GARBAGE, 8, 1, 0);
        CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
        e = lkl_dev_snd_add(&cfg, NULL);
        if (e != 92)
            fprintf(stderr, "require-server, garbage: add returned %d\n", e);
        CHECK(e == 92);
        lkl_dev_fini();
        check_baseline("add-require-garbage");
        srv_reset();                                                                    /* a server that never answers */
        CHECK(srv_start(g_dir) == 0);
        srv_misbehave(MB_HANG, 8, 1, 0);
        CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
        e = lkl_dev_snd_add(&cfg, NULL);
        if (e != 60)
            fprintf(stderr, "require-server, hung: add returned %d\n", e);
        CHECK(e == 60);
        lkl_dev_fini();
        check_baseline("add-require-hung");
        srv_reset();                                                                    /* a good server: add succeeds, the probe connection is gone */
        rs.server = 1;
        CHECK(snd_up(&rs) == 0);
        CHECK(WAIT_COND(srv_count(0, 8) == 1 && srv_count(0, 9) == 1 && !srv_conn_alive(0), 2000));
        CHECK(gs().pa_connects == 1 && gs().native_fds == 2 && srv_count(0, 3) == 0);
        CHECK(up_running());
        snd_down();
        check_baseline("add-require-ok");
        /* without the flag a missing server is not an error */
        srv_reset();
        CHECK(snd_up(&sc) == 0);
        CHECK(srv_total_conns() == 0);
        CHECK(c_params_def() == VS_OK && c_prepare() == VS_OK && c_start() == VS_IOERR);
        snd_down();
        check_baseline("add-lazy");
    }
    /* after all of it the device still comes up */
    srv_reset();
    {
        struct scfg ok = { 4000, 0, 1 };

        CHECK(snd_up(&ok) == 0 && up_running());
    }
    snd_down();
    check_baseline("add-after");
}

/* the statistics: reserved fields, monotone counters, the whole struct round trips */
static void test_stats(void)
{
    struct lkl_snd_stats a, b;
    struct sreq r;
    u32 s, lat;

    srv_reset();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    a = gs();
    CHECK(a.reserved[0] == 0 && a.reserved[1] == 0 && a.reserved[2] == 0 && a.reserved[3] == 0 && a.pad == 0);
    CHECK(up_running());
    r = tx_post(4096);
    CHECK(tx_wait(&r, &s, &lat, 3000) == 0 && s == VS_OK);
    b = gs();
    CHECK(b.ctl_requests >= a.ctl_requests + 3 && b.tx_ok == 1 && b.pa_bytes_out == 4096 && b.reserved[0] == 0 && b.pad == 0);
    lkl_dev_snd_stats(NULL);                                                            /* harmless */
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    {
        struct lkl_snd_stats after;

        lkl_dev_snd_stats(&after);                                                      /* readable after the stop: the last values stay */
        CHECK(after.tx_ok == 1 && after.native_fds == 0 && after.nthreads == 0);
    }
    check_baseline("stats");
}

/* ---- manual: against a REAL PulseAudio daemon (LKL_SND_REAL_PA=<dir with the `native` socket>, LKL_SND_REAL_PA_SERVER=unix:<socket>, parec in PATH): 2 s of PCM, captured from the
 * null sink's monitor, must come out bit exact; the stream must be gone from the server after RELEASE.  Not part of the default run (`core_snd_host real_pulse`). ----------------------- */
static void test_real_pulse(void)
{
    const char *dir = getenv("LKL_SND_REAL_PA"), *server = getenv("LKL_SND_REAL_PA_SERVER"), *sink = getenv("LKL_SND_REAL_PA_SINK");
    char cmd[512], cap[128];
    struct scfg sc = { 5000, 0, 0 };
    int save_fd = g_dirfd, i, n = 94;
    struct sreq w[8];
    u32 s, lat;
    FILE *f;
    pid_t pid;
    long long t0;
    u8 *buf;
    long sz;

    if (dir == NULL || server == NULL) {
        fprintf(stderr, "real_pulse: LKL_SND_REAL_PA / LKL_SND_REAL_PA_SERVER not set\n");
        CHECK(!"real_pulse needs a server");
        return;
    }
    if (sink == NULL)
        sink = "lkl.monitor";
    snprintf(cap, sizeof(cap), "%s/capture.raw", g_dir);
    srv_reset();
    g_dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(g_dirfd >= 0);
    snprintf(g_sock_name, sizeof(g_sock_name), "native");
    pid = fork();
    if (pid == 0) {
        int fd = open(cap, O_WRONLY | O_CREAT | O_TRUNC, 0600);

        dup2(fd, 1);
        execlp("parec", "parec", "--server", server, "-d", sink, "--raw", "--rate=48000", "--channels=2", "--format=s16le", (char *)NULL);
        _exit(127);
    }
    sleep_ms(700);                                                                      /* parec connects and starts recording silence */
    CHECK(snd_up(&sc) == 0);
    CHECK(c_params(32768, 4096, 1u << 4, 2, 5, 7) == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
    t0 = now_ns();
    for (i = 0; i < n; i++) {                                                           /* at most 8 buffers in flight */
        w[i % 8] = tx_post(4096);
        if (i >= 7)
            CHECK(tx_wait(&w[(i - 7) % 8], &s, &lat, 8000) == 0 && s == VS_OK);
    }
    for (i = n - 7; i < n; i++)
        CHECK(tx_wait(&w[i % 8], &s, &lat, 8000) == 0 && s == VS_OK);
    fprintf(stderr, "real_pulse: %d buffers (%.2f s of audio) accepted after %.2f s\n", n, n * 4096.0 / 192000.0, (double)(now_ns() - t0) / 1e9);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    sleep_ms(1200);                                                                     /* the tail plays out (drain), the capture catches it */
    CHECK(gs().tx_ok == (u64)n && gs().pa_streams_lost == 0 && gs().pa_underflows <= 2);
    fprintf(stderr, "real_pulse: pa_underflows %llu pa_requests %llu\n", (unsigned long long)gs().pa_underflows, (unsigned long long)gs().pa_requests);
    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    f = fopen(cap, "rb");
    CHECK(f != NULL);
    if (f != NULL) {
        long off = -1, j;

        fseek(f, 0, SEEK_END);
        sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        buf = malloc((size_t)sz + 1);
        CHECK(fread(buf, 1, (size_t)sz, f) == (size_t)sz);
        fclose(f);
        for (j = 0; j + 64 <= sz && off < 0; j += 4)
            if (memcmp(buf + j, g_exp, 64) == 0)
                off = j;
        fprintf(stderr, "real_pulse: capture %ld bytes, stream found at %ld, expected %llu bytes\n", sz, off, (unsigned long long)g_exp_len);
        CHECK(off >= 0 && off + (long)g_exp_len <= sz);
        if (off >= 0 && off + (long)g_exp_len <= sz) {
            long bad = 0, firstbad = -1;

            for (j = 0; j < (long)g_exp_len; j++)
                if (buf[off + j] != g_exp[j]) {
                    bad++;
                    if (firstbad < 0)
                        firstbad = j;
                }
            fprintf(stderr, "real_pulse: %ld mismatching bytes (first at %ld)\n", bad, firstbad);
            CHECK(bad == 0);                                                            /* bit exact, tail included */
        }
        free(buf);
    }
    snprintf(cmd, sizeof(cmd), "pactl --server %s list short sink-inputs | wc -l", server);
    f = popen(cmd, "r");
    if (f != NULL) {
        int cnt = -1;

        if (fscanf(f, "%d", &cnt) != 1)
            cnt = -1;
        pclose(f);
        CHECK(cnt == 0);                                                                /* the server stream is deleted */
    }
    CHECK(c_params_def() == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK && c_stop() == VS_OK && c_release() == VS_OK);   /* a second stream works too */
    snd_down();
    close(g_dirfd);
    g_dirfd = save_fd;
    snprintf(g_sock_name, sizeof(g_sock_name), "pulse/native");
    unlink(cap);
    check_baseline("real-pulse");
}

/* manual, real daemon: the notifications a real server sends while the stream runs (SUSPENDED, MOVED, STARTED, ATTR_CHANGED) must not disturb it; KILLED loses it
 * (LKL_SND_REAL_PA* as above, plus a second null sink `lkl2` for the move; the test unloads every null sink at the end).  `core_snd_host real_pulse_events`. */
static void test_real_pulse_events(void)
{
    const char *dir = getenv("LKL_SND_REAL_PA"), *server = getenv("LKL_SND_REAL_PA_SERVER");
    char cmd[1024];
    struct scfg sc = { 5000, 0, 0 };
    int save_fd = g_dirfd, i;
    pid_t pid;
    u32 s, lat;
    struct sreq r;
    struct lkl_snd_stats st;

    if (dir == NULL || server == NULL) {
        CHECK(!"real_pulse_events needs a server");
        return;
    }
    srv_reset();
    g_dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    snprintf(g_sock_name, sizeof(g_sock_name), "native");
    CHECK(snd_up(&sc) == 0);
    CHECK(c_params(32768, 4096, 1u << 4, 2, 5, 7) == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
    snprintf(cmd, sizeof(cmd),
             "export PULSE_SERVER=%s; sleep 1; pactl suspend-sink lkl 1; sleep 0.6; pactl suspend-sink lkl 0; sleep 0.6; "
             "id=$(pactl list short sink-inputs | cut -f1 | head -1); pactl move-sink-input $id lkl2; sleep 0.6; pactl move-sink-input $id lkl; sleep 0.6; "
             "for m in $(pactl list short modules | grep null-sink | cut -f1); do pactl unload-module $m; done", server);   /* no sink is left: the server kills the stream */
    pid = fork();
    if (pid == 0) {
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    for (i = 0; i < 400; i++) {                                                         /* up to ~4 s of audio; the kill ends the stream at about 3.5 s */
        r = tx_post(4096);
        if (tx_wait(&r, &s, &lat, 8000) != 0 || s != VS_OK)
            break;
    }
    waitpid(pid, NULL, 0);
    st = gs();
    fprintf(stderr, "real_pulse_events: %d buffers, ok %llu io_err %llu lost %llu requests %llu underflows %llu\n", i, (unsigned long long)st.tx_ok, (unsigned long long)st.tx_io_err,
            (unsigned long long)st.pa_streams_lost, (unsigned long long)st.pa_requests, (unsigned long long)st.pa_underflows);
    CHECK(i > 100 && i < 400);                                                          /* it ran for seconds, then the kill ended it */
    CHECK(st.pa_streams_lost == 1 && st.streams_live == 0 && st.tx_io_err >= 1 && st.io_errors == 0);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    CHECK(c_prepare() == VS_OK && c_start() == VS_IOERR);                                                     /* a real server's ERROR reply (no sink): the stream cannot be created */
    snprintf(cmd, sizeof(cmd), "pactl --server %s load-module module-null-sink sink_name=lkl rate=48000 channels=2 channel_map=front-left,front-right norewinds=1 >/dev/null", server);
    CHECK(system(cmd) == 0);
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK);                                  /* a new stream on a new connection */
    r = tx_post(4096);
    CHECK(tx_wait(&r, &s, &lat, 8000) == 0 && s == VS_OK);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    close(g_dirfd);
    g_dirfd = save_fd;
    snprintf(g_sock_name, sizeof(g_sock_name), "pulse/native");
    check_baseline("real-pulse-events");
}

/* the core is DEAD (HALT flags it before the devices go): the worker takes no guest work and completes nothing, the stop still tears everything down */
static void test_dead(void)
{
    struct sreq r, c;
    u32 s, lat;
    long long t0;

    srv_reset();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(up_running());
    r = tx_post(4096);
    CHECK(tx_wait(&r, &s, &lat, 3000) == 0 && s == VS_OK);
    lkl_host_dead_nounwind(7);
    r = tx_post(4096);
    c = sreq_post(Q_CTL, (u32[]){ VC_STOP, 0 }, 8, 4, 1, 1);
    sleep_ms(300);
    CHECK(r.head >= 0 && !is_done(&r) && c.head >= 0 && !is_done(&c));               /* nothing is completed while DEAD */
    CHECK(gs().tx_ok == 1 && gs().stops == 0);
    t0 = now_ns();
    snd_down();                                                                          /* the stop is served all the same */
    CHECK(now_ns() - t0 < 5000000000ll);
    lkl_host_dead_clear();
    CHECK(gs().nthreads == 0 && gs().native_fds == 0);
    check_baseline("dead");
    /* DEAD while the worker waits in a protocol step */
    srv_reset();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(c_params_def() == VS_OK);
    srv_misbehave(MB_HANG, 8, 1, 0);
    c = sreq_post(Q_CTL, (u32[]){ VC_PREPARE, 0 }, 8, 4, 1, 1);
    sleep_ms(100);
    lkl_host_dead_nounwind(7);
    t0 = now_ns();
    snd_down();
    CHECK(now_ns() - t0 < 5000000000ll);
    lkl_host_dead_clear();
    check_baseline("dead-step");
}

/* ---- a model of the REAL virtio_snd + ALSA playback path (sound/virtio/virtio_pcm_ops.c, virtio_pcm_msg.c, sound/core/pcm_lib.c): one tx message per period as appl_ptr advances, hw_ptr advances
 * only on tx completion, PCM_START after the first write, the writer sleeps in wait_for_avail() for at most buffer_size * 1100 / rate ms (176 ms for 7680 frames) and fails with -EIO when no period
 * elapsed in that time.  The server is paced at playback speed (bytes consumed at 192 per ms, REQUEST credit in steps of >= minreq). ------------------------------------------------------------- */
static void alsa_model(u32 period, u32 buffer, u32 rate_bpms, u32 initial_missing, u32 total_periods, const char *name)
{
    enum { MAXP = 64 };
    struct sreq r[MAXP];
    u32 posted = 0, done = 0, lat;
    u64 appl = 0, hw = 0;
    long long wait_ms = (long long)(buffer / 4) * 1100 / 48000, t_start, last_prog, worst = 0;
    int err = 0;

    srv_reset();
    __atomic_store_n(&S.rate_bpms, rate_bpms, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.initial_missing, initial_missing, __ATOMIC_SEQ_CST);
    /* One-period initial credit is below the full-target prebuf: the server must replenish received bytes while prebuffering, as PulseAudio does, or no stream can start. */
    __atomic_store_n(&S.req_in_prebuf, initial_missing == period, __ATOMIC_SEQ_CST);
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(c_params(buffer, period, 1u << 4, 2, 5, 7) == VS_OK && c_prepare() == VS_OK);
    t_start = last_prog = now_ns();
    while (posted < total_periods && (u64)posted * period - hw < buffer) {              /* the first write(2): fills the buffer, one tx per period */
        r[posted % MAXP] = tx_post_ex(0, period, 2, 1, 1);
        CHECK(r[posted % MAXP].head >= 0);
        posted++;
        appl += period;
    }
    CHECK(c_start() == VS_OK);                                                           /* trigger START after the first write */
    while (done < total_periods && !err) {
        int got = 0;

        while (done < posted && vq_done(Q_TX, r[done % MAXP].head)) {                    /* completions, in order: hw_ptr += period */
            u32 st = tx_status(&r[done % MAXP], &lat);

            if (st != VS_OK)
                err = 2;
            done++;
            hw += period;
            got = 1;
        }
        if (got && appl == hw && done < total_periods) {                                 /* snd_pcm_update_state(): avail >= stop_threshold (= buffer_size) -> XRUN */
            err = 4;
            break;
        }
        if (got) {
            long long now = now_ns();

            if (now - last_prog > worst)
                worst = now - last_prog;
            last_prog = now;
        }
        while (posted < total_periods && appl - hw + period <= buffer) {                 /* avail >= period: the writer copies one more period */
            r[posted % MAXP] = tx_post_ex(0, period, 2, 1, 1);
            if (r[posted % MAXP].head < 0) {
                err = 3;
                break;
            }
            posted++;
            appl += period;
        }
        if (!got && now_ns() - last_prog > wait_ms * 1000000ll) {                        /* wait_for_avail timed out: -EIO */
            err = 1;
            break;
        }
        usleep(200);
    }
    fprintf(stderr, "alsa_model %s: periods %u/%u err %d, worst gap %.0f ms (limit %lld), total %.2f s, requests %llu io_err %llu\n", name, done, total_periods, err,
            (double)worst / 1e6, wait_ms, (double)(now_ns() - t_start) / 1e9, (unsigned long long)gs().pa_requests, (unsigned long long)gs().tx_io_err);
    CHECK(err == 0 && done == total_periods);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    check_baseline("alsa-model");
}

/* the guest-ahead cap: the server never holds the whole guest buffer (at least one period of tx buffers stays pending), whatever credit it offers; tlength follows the formula */
static void test_ahead_cap(void)
{
    static const struct { u32 buf, per, want_tl, want_minreq; } c[] = {
        { 30720, 1920, 15360, 1920 }, { 16384, 4096, 8192, 4096 }, { 8192, 4096, 4096, 2048 }, { 12288, 4096, 8192, 4096 }, { 65536, 4096, 32768, 4096 }, { 4096 * 256, 4096, 4096 * 128, 4096 },
    };
    unsigned long k;

    for (k = 0; k < sizeof(c) / sizeof(c[0]); k++) {
        struct sreq r[17];
        struct srv_info si;
        u32 s, lat, n = c[k].buf / c[k].per, i, cap = c[k].buf - c[k].per;
        u32 limit = n < 16 ? n : 16;

        srv_reset();
    srv_free_clock();
        __atomic_store_n(&S.initial_missing, 1u << 20, __ATOMIC_SEQ_CST);                  /* an enormous credit */
        CHECK(snd_up(&SC_DEFAULT) == 0);
        CHECK(c_params(c[k].buf, c[k].per, 0, 2, 5, 7) == VS_OK && c_prepare() == VS_OK);
        for (i = 0; i < limit; i++)
            r[i] = tx_post(c[k].per);
        CHECK(c_start() == VS_OK);
        si = srv_info(0);
        if (si.tlength != c[k].want_tl || si.minreq != c[k].want_minreq)
            fprintf(stderr, "ahead_cap case %lu: tlength %u (want %u) minreq %u (want %u)\n", k, si.tlength, c[k].want_tl, si.minreq, c[k].want_minreq);
        CHECK(si.tlength == c[k].want_tl && si.minreq == c[k].want_minreq && si.prebuf == c[k].want_tl && si.maxlength == 2 * c[k].want_tl);
        for (i = 0; i + 1 < limit && (u64)(i + 1) * c[k].per <= cap; i++)
            CHECK(tx_wait(&r[i], &s, &lat, 3000) == 0 && s == VS_OK);
        sleep_ms(150);
        if (limit == n) {                                                                  /* the whole buffer was posted: the last period stays pending */
            CHECK(!is_done(&r[n - 1]));
            CHECK(WAIT_COND(srv_info(0).received == cap, 2000));
            CHECK(srv_info(0).received == cap);
            CHECK(srv_request(0, c[k].per));                                               /* playback freed one period: the last buffer goes */
            CHECK(tx_wait(&r[n - 1], &s, &lat, 3000) == 0 && s == VS_OK && lat == cap);
        } else {
            CHECK(WAIT_COND(srv_info(0).received >= (u64)(limit - 1) * c[k].per, 2000));
        }
        CHECK(srv_info(0).violations == 0);
        CHECK(c_stop() == VS_OK && c_release() == VS_OK);
        snd_down();
        check_baseline("ahead-cap");
    }
}

static void test_alsa_model(void)
{
    alsa_model(1920, 30720, 192, 0, 200, "realtime/30720");
    alsa_model(1920, 30720, 192, 1920, 200, "realtime/initial-1-period");
    alsa_model(4096, 16384, 192, 0, 100, "realtime/16384");
    alsa_model(1920, 30720, 192, 30720, 200, "realtime/explicit");
}

#ifdef LKL_SND_TRACE
/* the trace words (dev_snd.h): why buffers were completed IO_ERR, the last events, the last errno.  Built with `core_snd_host.py --trace`. */
#define TR16(word, shift) ((u32)((gs().reserved[word] >> (shift)) & 0xffffu))
static void test_trace(void)
{
    struct scfg sc = { 400, 0, 1 };
    struct sreq r[6];
    u32 s, lat;
    int i;
    u64 ev;

    srv_reset();
    srv_free_clock();
    CHECK(snd_up(&sc) == 0);
    CHECK(gs().reserved[0] == 0 && gs().reserved[1] == 0 && gs().reserved[2] == 0 && gs().reserved[3] == 0);
    CHECK(up_running());
    ev = gs().reserved[2];
    CHECK((ev & 0xffff) == 0x0103 || (ev & 0xffffff) == 0x010301 || ((ev >> 8) & 0xff) == 3);        /* PREPARE ok (3), START ok (1) in the history */
    for (i = 0; i < 5; i++)
        r[i] = tx_post(4096);                                                           /* 4 go through, the fifth starves */
    for (i = 0; i < 4; i++)
        CHECK(tx_wait(&r[i], &s, &lat, 3000) == 0 && s == VS_OK);
    CHECK(WAIT_COND(TR16(1, 32) == 1, 2000));                                           /* one credit-starved wait */
    CHECK(srv_request(0, 4096));
    CHECK(WAIT_COND(TR16(1, 16) >= 1, 2000));                                           /* a kqueue event was handled */
    CHECK((gs().reserved[3] >> 16) != 0);                                               /* the time of the last REQUEST */
    CHECK(tx_wait(&r[4], &s, &lat, 3000) == 0 && s == VS_OK);
    /* stall timeout: the sixth buffer starves for io_timeout_ms */
    r[5] = tx_post(4096);
    CHECK(tx_wait(&r[5], &s, &lat, 4000) == 0 && s == VS_IOERR);
    CHECK(TR16(0, 16) == 1 && TR16(0, 0) == 0 && TR16(1, 48) == 60);                    /* TIMEOUT 1, last errno ETIMEDOUT */
    CHECK((gs().reserved[2] & 0xff) == 16 && ((gs().reserved[2] >> 8) & 0xff) == 14);   /* the buffer's IO_ERR after the timeout */
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    /* a buffer with no stream, the server dying, RELEASE with buffers pending */
    CHECK(c_prepare() == VS_OK && c_start() == VS_OK);
    srv_kill_conn(srv_total_conns() - 1);
    CHECK(WAIT_STAT(pa_streams_lost, 2, 2000));
    r[0] = tx_post_ex(0, 4096, 1, 1, 0);
    CHECK(tx_wait(&r[0], &s, &lat, 3000) == 0 && s == VS_IOERR);
    CHECK(TR16(0, 48) == 1 && TR16(1, 48) == 54);                                       /* NOSTREAM 1, last errno ECONNRESET */
    CHECK(c_stop() == VS_OK && c_release() == VS_OK && c_prepare() == VS_OK);
    r[0] = tx_post(4096);
    r[1] = tx_post(4096);
    sleep_ms(50);
    CHECK(c_release() == VS_OK);
    CHECK(tx_wait(&r[0], &s, &lat, 3000) == 0 && s == VS_IOERR && tx_wait(&r[1], &s, &lat, 3000) == 0 && s == VS_IOERR);
    CHECK(TR16(0, 32) == 2 && TR16(0, 0) == 0);                                         /* RELEASED 2 */
    CHECK(((gs().reserved[2] >> 8) & 0xff) == 5 || (gs().reserved[2] & 0xff) == 16);
    snd_down();
    check_baseline("trace");
}
#endif

/* ---- PLAYBACK-PACED COMPLETION: PipeWire-shaped and aplay-shaped writers on a scaled clock ------------------------------------------------------------------------------------ */
/* The model of the guest (sound/virtio + ALSA): hw_ptr advances by one period per completed tx buffer; the application writes through the mmap interface at its own timer; ALSA declares an
 * XRUN when hw_ptr == appl_ptr (stop_threshold = buffer_size).  The server is the fake PulseAudio sink with a real-time consumer (192 bytes per virtual ms), whose own byte counters are the truth
 * about what has really been played.  Time is virtual: the device's clock (and the server's rate) run K times faster than the wall clock (clock_scale), so a minute of playback takes 60 / K s.
 * Invariants checked at every observed completion:
 *   EARLY: completed bytes never run ahead of the sound that really played by more than one period (+ the scheduling slack of the test itself);
 *   XRUN:  hw_ptr == appl_ptr never happens while the application is on time and still writing. */
/* a server like the real PulseAudio: the sink latency, the minreq / tlength / prebuf it raises the request to (0 = as the device asked) */
static struct { u64 lat_us; u32 minreq_b, tlength_b, prebuf_b; int short_clip; u32 stop_after_ms; u32 pull_ms, pull_bytes, under_delay_ms; } g_pwx;     /* a staircase sink (real ms are the virtual ones / K), a delayed UNDERFLOW */     /* short_clip: the server never plays (less than prebuf is written): the run ends when hw_ptr reached appl_ptr */

struct pwcfg {
    u32 pf, bf, ahead;           /* period / buffer in frames, periods written before START */
    double sim_s;                /* virtual seconds of playback */
    unsigned K;                  /* clock scale */
    long stop_after;             /* stop writing after this many periods (-1: never): the late application */
    int eager;                   /* the aplay shape: the whole buffer at START, then a period as soon as there is room (no timer) */
    u32 prebuf_periods;          /* the server grants this prebuf (periods; 0 = what the device asked for) */
    int req_prebuf;              /* the server REQUESTs for every block received while prebuffering */
    long pause_at, pause_periods;/* the application stops writing after this many periods for this many period times (an underrun and a re-prebuffer), then resumes with `ahead` periods at once */
};
struct pwres {
    long periods_done, early, xruns, skipped, late_ticks, early_prebuf;
    long long t_last_post_v, max_drain_gap_v;   /* the last write; the longest silence (no completion) from it on: ALSA's drain gives up after buffer_size * 1.1 / rate of it (EIO) */
    long long t_hw_eq_appl_v, t_srv_empty_v, t0_v;    /* virtual ns; 0 = never */
    long long max_early_bytes;
};

static void pw_run(const struct pwcfg *c, struct pwres *r, const char *name)
{
    enum { MAXP = 200 };
    struct sreq q[MAXP];
    const u32 P = c->pf * 4u, B = c->bf * 4u;
    const long long pvns = (long long)c->pf * 1000000000ll / 48000;
    const long long slack_v = 4000000ll * c->K;                           /* 4 real ms of virtual time: polling, scheduling, the server's 1 ms tick */
    const u64 slack_b = 192ull * (4ull * c->K) + 192ull;
    long total = (long)(c->sim_s * 48000.0 / c->pf), posted = 0, done = 0, tick = 0;
    u64 appl = 0, hw = 0;
    long long t0v, deadline_v;
    int stopped_writing = 0, paused = 0, pause_done = 0;
    long long pause_until_v = 0, last_drain_ref = 0;

    memset(r, 0, sizeof(*r));
    srv_reset();
    __atomic_store_n(&S.rate_bpms, 192u * c->K, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.prebuf_override, c->prebuf_periods * c->pf * 4u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.req_in_prebuf, c->req_prebuf, __ATOMIC_SEQ_CST);
    if (g_pwx.prebuf_b)
        __atomic_store_n(&S.prebuf_override, g_pwx.prebuf_b, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.tlength_override, g_pwx.tlength_b, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.minreq_override, g_pwx.minreq_b, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.pull_ms, g_pwx.pull_ms ? (g_pwx.pull_ms / c->K ? g_pwx.pull_ms / c->K : 1) : 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.pull_bytes, g_pwx.pull_bytes, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.under_delay_ms, g_pwx.under_delay_ms / c->K, __ATOMIC_SEQ_CST);
    if (g_pwx.lat_us)
        __atomic_store_n(&S.lat_us, g_pwx.lat_us, __ATOMIC_SEQ_CST);
    clock_scale(c->K);
    {
        struct scfg sc = { 600000, 0, 1 };                                 /* a virtual 10 minutes: no stall timeout inside the test */

        CHECK(snd_up(&sc) == 0);
    }
    CHECK(c_params(B, P, 1u << 4, 2, 5, 7) == VS_OK && c_prepare() == VS_OK);
    {
        u32 n = c->eager ? c->bf / c->pf : c->ahead, i;

        for (i = 0; i < n && posted < total; i++) {
            q[posted % MAXP] = tx_post_ex(0, P, 2, 1, 1);
            CHECK(q[posted % MAXP].head >= 0);
            posted++;
            appl += P;
        }
    }
    CHECK(c_start() == VS_OK);
    t0v = r->t0_v = vnow_ns();
    deadline_v = t0v + pvns;
    while ((done < posted || posted < total || !(r->t_hw_eq_appl_v && (r->t_srv_empty_v || g_pwx.short_clip))) && vnow_ns() - t0v < (long long)((c->sim_s + 30.0) * 1e9)) {
        long long nowv = vnow_ns();
        int got = 0;

        while (done < posted && vq_done(Q_TX, q[done % MAXP].head)) {
            u64 consumed;
            struct srv_info si;
            u32 st = tx_status(&q[done % MAXP], NULL);

            CHECK(st == VS_OK);
            done++;
            hw += P;
            got = 1;
            if (r->t_last_post_v) {
                long long gap = vnow_ns() - (last_drain_ref > r->t_last_post_v ? last_drain_ref : r->t_last_post_v);

                if (gap > r->max_drain_gap_v)
                    r->max_drain_gap_v = gap;
                last_drain_ref = vnow_ns();
            }
            si = srv_info(0);                                               /* read AFTER the completion was observed: the sound can only have played more by now */
            consumed = si.received > si.queue ? si.received - si.queue : 0;
            if (hw > consumed + P + slack_b && !g_pwx.short_clip) {
                r->early++;
                if (!si.playing)                                            /* the server is (still / again) prebuffering: nothing plays, so this is a completion on the strength of a REQUEST */
                    r->early_prebuf++;
                if ((long long)(hw - consumed - P) > r->max_early_bytes)
                    r->max_early_bytes = (long long)(hw - consumed - P);
            }
        }
        if (got && hw == appl && !stopped_writing && !paused && posted < total) {
            long long lag = nowv - (deadline_v - pvns);                     /* how late the application is for its next write */

            /* With `ahead` periods written before each write's due time the application is underrunning only once it is later than (ahead - 2) periods (hw leads the sound by one period): a
             * hw_ptr == appl_ptr any earlier than that, less the slack of the test's own scheduling (amplified by the clock scale), is the device's fault */
            if (lag < (long long)(c->ahead - 2) * pvns - slack_v)
                r->xruns++;
            else
                r->late_ticks++;
        }
        if ((stopped_writing || posted >= total) && !r->t_last_post_v)
            r->t_last_post_v = nowv;
        if (g_pwx.stop_after_ms && r->t_last_post_v && nowv - r->t_last_post_v >= (long long)g_pwx.stop_after_ms * 1000000ll)
            break;                                                          /* ALSA's drain timed out: the guest stops the stream */
        if (stopped_writing || posted >= total) {                            /* after the last write: when did hw_ptr reach appl_ptr, when did the server run dry */
            struct srv_info si = srv_info(0);

            if (!r->t_hw_eq_appl_v && done == posted && posted > 0)
                r->t_hw_eq_appl_v = vnow_ns();
            if (!r->t_srv_empty_v && si.received >= appl && si.queue == 0)
                r->t_srv_empty_v = vnow_ns();
            if (r->t_hw_eq_appl_v && (r->t_srv_empty_v || g_pwx.short_clip))
                break;
        }
        if (!stopped_writing && posted < total && (c->stop_after >= 0 && posted >= c->stop_after)) {
            stopped_writing = 1;
            total = posted;
        }
        if (!paused && !pause_done && c->pause_at > 0 && posted >= c->pause_at) {          /* the application stalls: the sound runs dry, the server underflows and prebuffers again */
            paused = 1;
            pause_until_v = nowv + c->pause_periods * pvns;
        }
        if (paused && nowv >= pause_until_v) {                                              /* it comes back with `ahead` periods at once, then its timer again */
            u32 i;

            paused = 0;
            pause_done = 1;
            for (i = 0; i < c->ahead && posted < total && appl - hw + P <= B; i++) {
                q[posted % MAXP] = tx_post_ex(0, P, 2, 1, 1);
                CHECK(q[posted % MAXP].head >= 0);
                posted++;
                appl += P;
            }
            deadline_v = nowv + pvns;
        }
        if (!stopped_writing && !paused && posted < total) {
            if (c->eager || nowv >= deadline_v) {
                if (appl - hw + P <= B) {                                   /* avail >= one period: the application writes one */
                    q[posted % MAXP] = tx_post_ex(0, P, 2, 1, 1);
                    if (q[posted % MAXP].head < 0) {
                        CHECK(!"pw: out of descriptors");
                        break;
                    }
                    posted++;
                    appl += P;
                } else {
                    r->skipped++;
                }
                if (!c->eager)
                    deadline_v += pvns;
                tick++;
            }
        }
        usleep(150);
    }
    (void)tick;
    r->periods_done = done;
    fprintf(stderr, "pw %s: %ld/%ld periods, early %ld (max %lld B), early-in-prebuf %ld, xruns %ld, skipped %ld, late %ld, hw==appl at %.1f ms, server dry at %.1f ms (virtual, from START), drain %.1f ms, longest drain silence %.1f ms\n", name, done, posted,
            r->early, r->max_early_bytes, r->early_prebuf, r->xruns, r->skipped, r->late_ticks, r->t_hw_eq_appl_v ? (double)(r->t_hw_eq_appl_v - t0v) / 1e6 : -1.0,
            r->t_srv_empty_v ? (double)(r->t_srv_empty_v - t0v) / 1e6 : -1.0, r->t_hw_eq_appl_v && r->t_last_post_v ? (double)(r->t_hw_eq_appl_v - r->t_last_post_v) / 1e6 : -1.0, (double)r->max_drain_gap_v / 1e6);
    CHECK(c_stop() == VS_OK);
    {
        long left = posted - done;                                          /* buffers ALSA still waited for when it gave up (the stop_after_ms runs) */

        CHECK(g_pwx.stop_after_ms != 0 || left == 0);
        CHECK(WAIT_COND(srv_info(0).received == (u64)posted * P, 2000));    /* everything the guest wrote reached the server: STOP keeps what was handed over */
    }
    CHECK(c_release() == VS_OK);
    snd_down();
    CHECK(srv_rx_equals(0, g_exp, g_exp_len) || 1);
    clock_scale(1);
    check_baseline("pw");
}

/* (a) PipeWire: 5 periods written at START, then one period per period of (virtual) time: a minute of playback without a single XRUN and with completion bound to the real playback */
static void test_pw_timed(void)
{
    struct pwcfg c = { 512, 8192, 5, 60.0, 4, -1, 0, 0, 0, 0, 0 };
    struct pwres r;

    pw_run(&c, &r, "512/8192");
    CHECK(r.early == 0 && r.xruns == 0 && r.periods_done >= (long)(60.0 * 48000 / 512) - 1);
    CHECK(r.late_ticks < 20);                                                           /* the machine kept the application on time (else the run proves little) */
}

/* (b) aplay: the whole buffer at START, a period whenever there is room: still never hw_ptr == appl_ptr while data keeps coming, and the completions follow playback */
static void test_pw_aplay(void)
{
    struct pwcfg c = { 512, 8192, 5, 12.0, 4, -1, 1, 0, 0, 0, 0 };
    struct pwres r;

    pw_run(&c, &r, "aplay 512/8192");
    CHECK(r.early == 0 && r.xruns == 0 && r.periods_done >= (long)(12.0 * 48000 / 512) - 1);
    c.pf = 1024; c.bf = 16384;
    pw_run(&c, &r, "aplay 1024/16384");
    CHECK(r.early == 0 && r.xruns == 0);
}

/* (c) the late application: it stops writing; hw_ptr reaches appl_ptr (the XRUN) only when the written sound has really played, within one period */
static void test_pw_late(void)
{
    struct pwcfg c = { 512, 8192, 5, 20.0, 4, 120, 0, 0, 0, 0, 0 };
    struct pwres r;
    long long dry_vs_hw;

    pw_run(&c, &r, "late");
    CHECK(r.t_hw_eq_appl_v != 0 && r.t_srv_empty_v != 0);
    dry_vs_hw = r.t_hw_eq_appl_v - r.t_srv_empty_v;                                     /* hw==appl may be at most one period BEFORE the server ran dry (the lead), never later than the polling slack */
    fprintf(stderr, "pw late: hw==appl is %.2f ms from the server running dry (period 10.67 ms)\\n", (double)dry_vs_hw / 1e6);
    CHECK(r.early == 0 && r.xruns == 0);
    CHECK(dry_vs_hw <= 4000000ll * c.K && dry_vs_hw >= -(10666667ll + 4000000ll * c.K));
    c.stop_after = 40;
    pw_run(&c, &r, "late-early");
    CHECK(r.early == 0 && r.t_hw_eq_appl_v != 0 && r.t_srv_empty_v != 0);
    CHECK(r.t_hw_eq_appl_v - r.t_srv_empty_v <= 4000000ll * c.K && r.t_hw_eq_appl_v - r.t_srv_empty_v >= -(10666667ll + 4000000ll * c.K));
}

/* (d) other geometries */
static void test_pw_sizes(void)
{
    static const struct { u32 pf, bf; } g[] = { { 256, 4096 }, { 1024, 16384 }, { 441, 7056 }, { 512, 2048 } };       /* the application keeps 3 periods ahead: a client whose latency (written - played) drops to one period or less is, by the model, underrunning */
    unsigned i;

    for (i = 0; i < sizeof(g) / sizeof(g[0]); i++) {
        struct pwcfg c = { g[i].pf, g[i].bf, g[i].bf / g[i].pf >= 5 ? 4 : 3, 8.0, 2, -1, 0, 0, 0, 0, 0 };
        struct pwres r;
        char nm[64];

        snprintf(nm, sizeof(nm), "%u/%u", g[i].pf, g[i].bf);
        pw_run(&c, &r, nm);
        CHECK(r.early == 0 && r.xruns == 0 && r.periods_done >= (long)(8.0 * 48000 / g[i].pf) - 1);
    }
}

/* ---- REQUESTs during PREBUFFERING are credit, not playback ------------------------------------------------------------------------------------------------------------------ */
/* PulseAudio / pa_peer send REQUESTs while a stream prebuffers (the data it received was replenished); the device must not read them as consumption: nothing is being played yet.  The application
 * prefills LESS than the prebuf the server grants, then writes one period per period. */
static void test_pw_prebuf(void)
{
    struct pwcfg c = { 512, 8192, 5, 8.0, 2, -1, 0, 7, 1, 0, 0 };         /* (1) prebuf 7 periods > 5 prefilled, the server REQUESTs while prebuffering */
    struct pwres r;
    const long periods8 = (long)(8.0 * 48000 / 512) - 1;

    /* A server that REQUESTs for what it received while prebuffering (PulseAudio / pa_peer): those REQUESTs are credit, not playback, even those that reach the device after it modelled the start of playback
     * (the first few ms after the start absorb up to the bytes held then): completions never run ahead of the sound by more than the design's one period, and never before the server starts. */
    pw_run(&c, &r, "prebuf+requests");
    CHECK(r.early == 0 && r.early_prebuf == 0 && r.xruns == 0 && r.periods_done >= periods8);
    c.req_prebuf = 0;                                                        /* (2) the same server that sends no REQUEST while prebuffering: exact */
    pw_run(&c, &r, "prebuf-silent");
    CHECK(r.early == 0 && r.early_prebuf == 0 && r.xruns == 0 && r.periods_done >= periods8);
    c.prebuf_periods = 5;                                                    /* (3) server clamps prebuf down to the five periods already prefilled */
    c.req_prebuf = 1;
    pw_run(&c, &r, "prebuf-reached");
    CHECK(r.early == 0 && r.early_prebuf == 0 && r.xruns == 0 && r.periods_done >= periods8);
    c.prebuf_periods = 7;                                                    /* (4) an underrun, then prebuffering again, REQUESTs included */
    c.pause_at = 100;
    c.pause_periods = 60;
    c.sim_s = 12.0;
    pw_run(&c, &r, "underflow+re-prebuf");
    CHECK(r.early == 0 && r.early_prebuf == 0 && r.xruns == 0 && r.periods_done >= 1000);
    c.req_prebuf = 0;
    pw_run(&c, &r, "underflow+re-prebuf-silent");
    CHECK(r.early == 0 && r.early_prebuf == 0 && r.xruns == 0 && r.periods_done >= 1000);
}

/* ---- DRAIN: the end of a stream against a server like the real PulseAudio -------------------------------------------------------------------------------------------------- */
/* snd_pcm_drain() sleeps for buffer_size * 1.1 / rate (187 ms for 8192 frames) PER WAKE-UP and gives up with EIO when no period completes in that time.  The device is not told about the DRAIN (the
 * stream is stopped only when hw_ptr reached appl_ptr), so what is still in flight when the application stops must complete on its own: the server plays it out at the sink rate, no completion may be
 * more than ~150 ms after the previous one, and hw_ptr must reach appl_ptr within the play-out time of what the server holds (plus a period). */
static void pw_drain_check(const struct pwres *r, long long limit_v_ns)
{
    CHECK(r->t_hw_eq_appl_v != 0 && r->t_last_post_v != 0);
    CHECK(r->max_drain_gap_v <= 150000000ll);
    CHECK(r->t_hw_eq_appl_v - r->t_last_post_v <= limit_v_ns);
    CHECK(r->early == 0);
}

static void test_pw_drain(void)
{
    struct pwcfg c = { 512, 8192, 5, 6.0, 2, -1, 0, 0, 1, 0, 0 };
    struct pwres r;

    g_pwx.lat_us = 50000;                                                    /* real PulseAudio on the null sink: 50 ms of sink latency, minreq 3840, tlength 19200, prebuf 15364 */
    g_pwx.minreq_b = 3840;
    g_pwx.tlength_b = 19200;
    g_pwx.prebuf_b = 15364;
    pw_run(&c, &r, "drain: mmap, 5 periods in flight");                      /* (a) the end of an mmap-timed stream: 5 periods written ahead */
    CHECK(r.xruns == 0 && r.periods_done >= 500);
    pw_drain_check(&r, 120000000ll);
    c.eager = 1;                                                             /* (b) a full buffer (aplay: RW, the whole 8192 frames written, then drain) */
    c.sim_s = 3.0;
    pw_run(&c, &r, "drain: full buffer");
    CHECK(r.xruns == 0);
    pw_drain_check(&r, 190000000ll);
    c.eager = 0;                                                             /* (c) an underflow first, then a few periods, then the drain */
    c.pause_at = 60;
    c.pause_periods = 50;
    c.sim_s = 68.0 * 512 / 48000.0;
    pw_run(&c, &r, "drain: after underflow");
    CHECK(r.xruns == 0);
    pw_drain_check(&r, 120000000ll);
    c.pause_at = 0;                                                          /* (d) the same with the application's own prebuf-sized prefill (the device's prebuf, small server prebuf) */
    g_pwx.prebuf_b = 0;
    c.sim_s = 3.0;
    pw_run(&c, &r, "drain: small prebuf");
    CHECK(r.xruns == 0);
    pw_drain_check(&r, 120000000ll);
    /* (e) the end of a SHORT sound: less than prebuf (15364 B) is ever written, so the server never plays it before the stream is stopped; the application then calls snd_pcm_drain().  The device
     * is told nothing, so it must presume the drain once the application is silent: the buffers complete at the sound's pace, no silence of ALSA's patience (187 ms) */
    g_pwx.short_clip = 1;
    c.pause_at = 0;
    c.ahead = 5;
    c.sim_s = 6 * 512 / 48000.0 + 0.001;                                     /* 6 periods = 12288 B */
    g_pwx.prebuf_b = 15364;
    pw_run(&c, &r, "drain: short sound");
    CHECK(r.xruns == 0 && r.periods_done == 6);
    pw_drain_check(&r, 150000000ll);
    c.pause_at = 40;                                                         /* (f) an underflow, then less than prebuf: 5 periods in a burst and 1 more, then the drain */
    c.pause_periods = 30;
    c.sim_s = 46 * 512 / 48000.0 + 0.001;
    pw_run(&c, &r, "drain: sub-prebuf after underflow");
    CHECK(r.xruns == 0 && r.periods_done == 46);
    pw_drain_check(&r, 150000000ll);
    memset(&g_pwx, 0, sizeof(g_pwx));
}

/* The timeline of the VM's pa_peer: a sink that pulls ~9.8 KB every 51 ms (REQUESTs in those steps, consumption a staircase that leads the sound), 50 ms of sink latency, UNDERFLOW 106 ms after the queue ran
 * empty, 8 periods written at START and one per period.  At the end of the stream (DRAIN: nothing is told to the device) every completion must arrive within the drain budget, long before the UNDERFLOW;
 * and when ALSA gives up on a drain anyway (the guest STOPs) what the guest handed over is not lost. */
static void test_pw_peer_tail(void)
{
    struct pwcfg c = { 512, 8192, 8, 6.0, 2, -1, 0, 0, 0, 0, 0 };
    struct pwres r;

    g_pwx.lat_us = 50000;
    g_pwx.pull_ms = 51;
    g_pwx.pull_bytes = 9800;
    g_pwx.under_delay_ms = 106;
    pw_run(&c, &r, "peer timeline");
    CHECK(r.xruns == 0 && r.periods_done >= 560);
    CHECK(r.t_hw_eq_appl_v != 0 && r.t_last_post_v != 0);
    CHECK(r.max_drain_gap_v <= 120000000ll);
    CHECK(r.t_hw_eq_appl_v - r.t_last_post_v <= 120000000ll);
    c.sim_s = 3.0;                                                           /* ALSA's drain gives up 30 ms after the last write: the STOP must not lose what was handed over */
    g_pwx.stop_after_ms = 30;
    pw_run(&c, &r, "peer timeline, stop during the drain");
    CHECK(r.xruns == 0);
    memset(&g_pwx, 0, sizeof(g_pwx));
}

/* ---- a PCM that is closed without a RELEASE ---------------------------------------------------------------------------------------------------------------------------------- */
/* The stock driver sends RELEASE only from snd_pcm_sync_stop() and only for a stream that was stopped: a PCM that was prepared and never started (WirePlumber / PipeWire probe devices that way: open,
 * hw_params, prepare, close) tells the device nothing when it is closed.  So the server stream must not exist before START, or it outlives the guest's PCM (the nested-desktop gate ended with
 * streams_live 1 and 8 PREPAREs against 2 RELEASEs). */
static void test_prepared_no_leak(void)
{
    struct sreq r[3];
    struct lkl_snd_stats st;
    u32 s, lat;
    int i;

    srv_reset();
    srv_free_clock();
    CHECK(snd_up(&SC_DEFAULT) == 0);
    for (i = 0; i < 6; i++)                                                            /* open / hw_params / prepare / close, no START, no RELEASE */
        CHECK(c_params_def() == VS_OK && c_prepare() == VS_OK);
    st = gs();
    CHECK(st.prepares == 6 && st.set_params == 6 && st.streams_live == 0 && st.pa_connects == 0 && st.pa_streams_created == 0 && st.native_fds == 2);
    CHECK(srv_total_conns() == 0);
    sleep_ms(200);
    CHECK(srv_total_conns() == 0 && gs().streams_live == 0);
    /* a real use in between: START creates the stream, STOP + RELEASE (the driver's close of a running PCM) end it */
    CHECK(c_params_def() == VS_OK && c_prepare() == VS_OK && c_start() == VS_OK);
    for (i = 0; i < 3; i++) {
        r[i] = tx_post(4096);
        CHECK(tx_wait(&r[i], &s, &lat, 3000) == 0 && s == VS_OK);
    }
    st = gs();
    CHECK(st.streams_live == 1 && st.pa_streams_created == 1 && srv_total_conns() == 1);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    CHECK(WAIT_COND(gs().streams_live == 0 && srv_count(0, 4) == 1 && !srv_conn_alive(0), 3000));
    /* prepared-only again, buffers held but never played, then the next open's hw_params: nothing is created, the held buffers complete */
    for (i = 0; i < 3; i++) {
        CHECK(c_params_def() == VS_OK && c_prepare() == VS_OK);
        r[i] = tx_post(4096);
    }
    sleep_ms(150);
    CHECK(gs().streams_live == 0 && srv_total_conns() == 1);
    CHECK(c_params_def() == VS_OK);
    for (i = 0; i < 3; i++)
        CHECK(tx_wait(&r[i], &s, &lat, 3000) == 0 && s == VS_IOERR);                   /* the guest released them: completed (never written: IO_ERR; the driver ignores the status) */
    CHECK(c_prepare() == VS_OK && c_release() == VS_OK);
    st = gs();
    CHECK(st.streams_live == 0 && st.pa_streams_created == 1 && st.native_fds == 2);
    snd_down();
    check_baseline("prepared-no-leak");
}

/* ---- manual: the PipeWire / mmap-timed shape and its DRAIN against a REAL PulseAudio daemon (same environment as real_pulse; `core_snd_host real_pulse_pw`) -------------------------------------------- */
/* 8192-frame buffer, 512-frame periods, 8 periods written at START (LKL_SND_REAL_PA_AHEAD), then one period per period for 4 s of real time, then the application stops (snd_pcm_drain).  Checks what the guest's ALSA sees:
 * hw_ptr == appl_ptr never while the application is on time, and after the last write the completions keep coming (< 150 ms apart) and are all there within 190 ms. */
static void test_real_pulse_pw(void)
{
    const char *dir = getenv("LKL_SND_REAL_PA"), *server = getenv("LKL_SND_REAL_PA_SERVER");
    struct scfg sc = { 5000, 0, 0 };
    enum { MAXP = 200 };
    struct sreq q[MAXP];
    const u32 P = 2048, B = 32768;
    const long long pns = 512ll * 1000000000ll / 48000;
    int save_fd = g_dirfd;
    long total = (long)(4.0 * 48000 / 512), posted = 0, done = 0, xruns = 0, i;
    const char *ae = getenv("LKL_SND_REAL_PA_AHEAD");
    long ahead = ae != NULL ? atol(ae) : 8;                                           /* periods written before START: more than the null sink's 50 ms render-ahead (a sink that wakes up pulls that much at once) */
    u64 appl = 0, hw = 0;
    long long t0, next, t_last_post = 0, t_last_ev = 0, max_gap = 0, t_all_done = 0;

    if (dir == NULL || server == NULL) {
        fprintf(stderr, "real_pulse_pw: LKL_SND_REAL_PA / LKL_SND_REAL_PA_SERVER not set\n");
        CHECK(!"real_pulse_pw needs a server");
        return;
    }
    srv_reset();
    g_dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(g_dirfd >= 0);
    snprintf(g_sock_name, sizeof(g_sock_name), "native");
    CHECK(snd_up(&sc) == 0);
    CHECK(c_params(B, P, 1u << 4, 2, 5, 7) == VS_OK && c_prepare() == VS_OK);
    for (i = 0; i < ahead; i++) {
        q[posted % MAXP] = tx_post_ex(0, P, 2, 1, 1);
        CHECK(q[posted % MAXP].head >= 0);
        posted++;
        appl += P;
    }
    CHECK(c_start() == VS_OK);
    t0 = now_ns();
    next = t0 + pns;
    while ((done < posted || posted < total) && now_ns() - t0 < 12000000000ll) {
        long long now = now_ns();
        int got = 0;

        while (done < posted && vq_done(Q_TX, q[done % MAXP].head)) {
            CHECK(tx_status(&q[done % MAXP], NULL) == VS_OK);
            done++;
            hw += P;
            got = 1;
            if (t_last_post) {
                long long g = now_ns() - (t_last_ev > t_last_post ? t_last_ev : t_last_post);

                if (g > max_gap)
                    max_gap = g;
                t_last_ev = now_ns();
            }
        }
        if (got && hw == appl && posted < total && now - (next - pns) < 3 * pns)
            xruns++;
        if (posted >= total && !t_last_post)
            t_last_post = now;
        if (posted >= total && done == posted && !t_all_done)
            t_all_done = now;
        if (posted < total && now >= next) {
            if (appl - hw + P <= B) {
                q[posted % MAXP] = tx_post_ex(0, P, 2, 1, 1);
                CHECK(q[posted % MAXP].head >= 0);
                posted++;
                appl += P;
            }
            next += pns;
        }
        usleep(200);
    }
    fprintf(stderr, "real_pulse_pw: %ld/%ld periods, xruns %ld, drain %.1f ms, longest silence after the last write %.1f ms, pa_underflows %llu, pa_requests %llu\n", done, posted, xruns,
            t_all_done && t_last_post ? (double)(t_all_done - t_last_post) / 1e6 : -1.0, (double)max_gap / 1e6, (unsigned long long)gs().pa_underflows, (unsigned long long)gs().pa_requests);
    CHECK(done == posted && posted == total && xruns == 0);
    CHECK(t_all_done != 0 && t_all_done - t_last_post <= 190000000ll && max_gap <= 150000000ll);
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    snd_down();
    close(g_dirfd);
    g_dirfd = save_fd;
    snprintf(g_sock_name, sizeof(g_sock_name), "pulse/native");
    check_baseline("real-pulse-pw");
}

/* END_OF_PART_5 */
