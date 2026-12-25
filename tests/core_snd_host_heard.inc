/* core_snd_host_heard.inc - what comes out of the loudspeaker: every byte the guest played, on time and without silence in it.  The server's sink is a model of PulseAudio's null sink (srv_speaker), in real time.
 * A piece of tests/core_snd_host.c (#included in place). */

#define HP 2048u                                        /* the period and buffer PipeWire asks for: 512 and 8192 frames */
#define HB (HP * 16)

static void heard_up(u32 late_ms)
{
    srv_reset();
    __atomic_store_n(&S.speaker, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.speaker_late_ms, late_ms, __ATOMIC_SEQ_CST);
    CHECK(snd_up(&SC_DEFAULT) == 0);
    CHECK(c_params(HB, HP, 1u << 4, 2, 5, 7) == VS_OK);
}

static void heard_down(const char *what)
{
    snd_down();
    check_baseline(what);
}

/* The end of a sound, and a sound shorter than what the server is given ahead: heard at once, although the guest neither writes more nor stops the stream. */
static void test_heard_end(void)
{
    static const u32 periods[] = { 1, 3, 6 };
    unsigned i;
    u32 k;

    for (i = 0; i < sizeof(periods) / sizeof(periods[0]); i++) {
        const u64 bytes = (u64)periods[i] * HP;
        long long t0;
        struct srv_info si;

        heard_up(0);
        CHECK(c_prepare() == VS_OK);
        for (k = 0; k < periods[i]; k++)
            tx_post(HP);
        CHECK(c_start() == VS_OK);
        t0 = now_ns();
        CHECK(WAIT_COND(srv_info(0).heard == bytes, 500));
        fprintf(stderr, "heard_end: %u periods heard after %.1f ms\n", periods[i], (double)(now_ns() - t0) / 1e6);
        CHECK(now_ns() - t0 < (long long)(bytes / 192 + 40) * 1000000ll);
        sleep_ms(150);
        t0 = now_ns();
        tx_post(HP);                                                                    /* the next click, on the stream that ran dry */
        CHECK(WAIT_COND(srv_info(0).heard == bytes + HP, 500));
        CHECK(now_ns() - t0 < 40000000ll);
        si = srv_info(0);
        CHECK(si.gaps == 1);                                                            /* the 150 ms between them, no other */
        CHECK(c_stop() == VS_OK && c_release() == VS_OK);
        heard_down("heard-end");
    }
}

/* PipeWire's ALSA sink: it wakes by its own timer every quantum (Q periods: 4 for music, 2 and less for games) and writes one when no more than a quantum and a period are still ahead of hw_ptr.  In quantum
 * `stall_at` the game's loading keeps it from its CPU for `stall_ms`. */
static struct srv_info heard_play(const int Q, u32 late_ms, int stall_at, int stall_ms, const char *name)
{
    enum { RING = 64 };
    const int AHEAD = Q + 1, quanta = 96 / Q;
    struct sreq r[RING];
    u32 posted = 0, done = 0;
    long long next, most_early = 0;
    struct srv_info si;
    int q = 0, k;

    heard_up(late_ms);
    CHECK(c_prepare() == VS_OK);
    for (k = 0; k < Q + AHEAD; k++)
        r[posted++ % RING] = tx_post(HP);
    CHECK(c_start() == VS_OK);
    next = now_ns() + (long long)Q * HP * 1000000ll / 192;
    while (q < quanta) {
        long long ahead;

        while (done < posted && vq_done(Q_TX, r[done % RING].head)) {
            CHECK(tx_status(&r[done % RING], NULL) == VS_OK);
            done++;
        }
        ahead = (long long)((u64)done * HP) - (long long)srv_info(0).heard;             /* hw_ptr against the sound, read after the completion */
        if (ahead > most_early)
            most_early = ahead;
        if (now_ns() >= next) {
            const int fill = (int)(posted - done);

            if (q == stall_at && stall_ms > 0) {
                sleep_ms(stall_ms);
                stall_at = -1;
                continue;
            }
            if (fill > AHEAD + 1) {                                                     /* woke too early */
                next = now_ns() + (long long)(fill - AHEAD) * HP * 1000000ll / 192;
                continue;
            }
            for (k = 0; k < Q; k++)
                r[posted++ % RING] = tx_post(HP);
            next += (long long)Q * HP * 1000000ll / 192 + (long long)(fill - AHEAD) * HP * 1000000ll / 192 / 8;
            q++;
        }
        usleep(200);
    }
    CHECK(WAIT_COND(srv_info(0).heard == g_exp_len, 300));                              /* to its end, with no STOP */
    si = srv_info(0);
    fprintf(stderr, "heard, %d periods a quantum, %s: %llu of %llu bytes, %u gaps, %.1f ms of silence in them, hw_ptr at most %.1f ms before the sound\n", Q, name, (unsigned long long)si.heard, (unsigned long long)g_exp_len, si.gaps,
            (double)si.gap_bytes / 192, (double)most_early / 192);
    CHECK(si.heard == g_exp_len && si.received == g_exp_len);
    CHECK(most_early <= 2 * HP + 1024);                                                 /* a period and what the server may have read without saying so, and this test's own polling */
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    heard_down("heard-play");
    return si;
}

static void test_heard_load(void)
{
    int Q;

    for (Q = 4; Q > 0; Q /= 2) {
        const int ahead_ms = (Q + 2) * (int)HP / 192;                                   /* what is left to play when it wakes: 64, 42, 32 ms */
        struct srv_info si;

        si = heard_play(Q, 0, -1, 0, "on time");
        CHECK(si.gaps == 0);
        si = heard_play(Q, 250, -1, 0, "a sink that starts late");
        CHECK(si.gaps == 0);
        si = heard_play(Q, 0, 10, ahead_ms - 16, "a wake-up late by less than what is left");
        CHECK(si.gaps == 0);
        si = heard_play(Q, 0, 10, ahead_ms + 60, "a wake-up 60 ms later than that");    /* a gap, no longer than it must be, and nothing is lost */
        CHECK(si.gaps == 1 && si.gap_bytes < 80 * 192);
    }
}

/* Several short sounds, each a stream of its own that is closed as soon as the guest has drained it, while the sink has not even begun with the first. */
static void test_heard_runs(void)
{
    enum { N = 4 };
    u32 s, lat;
    int i;

    heard_up(400);
    for (i = 0; i < N; i++) {
        struct sreq r;

        CHECK(c_prepare() == VS_OK);
        r = tx_post(HP);
        CHECK(c_start() == VS_OK);
        CHECK(tx_wait(&r, &s, &lat, 2000) == 0 && s == VS_OK);
        CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    }
    CHECK(srv_total_conns() == N);
    CHECK(WAIT_COND(gs().native_fds == 2, 3000));                                       /* every one of them drained and deleted */
    for (i = 0; i < N; i++) {
        if (srv_info(i).heard != HP)
            fprintf(stderr, "heard_runs: %llu of %u bytes of sound %d\n", (unsigned long long)srv_info(i).heard, HP, i);
        CHECK(srv_info(i).heard == HP);
        CHECK(srv_count(i, PA_CMD_DELETE) == 1);
    }
    heard_down("heard-runs");
}

/* STOP and START in the middle, as pause does: nothing that was written is lost, and the stream is the same one. */
static void test_heard_pause(void)
{
    struct sreq r[12];
    u32 s, lat;
    int i;

    heard_up(0);
    CHECK(c_prepare() == VS_OK);
    for (i = 0; i < 6; i++)
        r[i] = tx_post(HP);
    CHECK(c_start() == VS_OK);
    CHECK(tx_wait(&r[1], &s, &lat, 1000) == 0 && s == VS_OK);
    CHECK(c_stop() == VS_OK);
    CHECK(c_start() == VS_OK);
    for (i = 6; i < 12; i++)
        r[i] = tx_post(HP);
    CHECK(WAIT_COND(srv_info(0).heard == g_exp_len, 500));
    for (i = 2; i < 12; i++)
        CHECK(tx_wait(&r[i], &s, &lat, 1000) == 0 && s == VS_OK);
    CHECK(srv_info(0).gaps == 0 && srv_total_conns() == 1);
    CHECK(srv_rx_equals(0, g_exp, g_exp_len));
    CHECK(c_stop() == VS_OK && c_release() == VS_OK);
    heard_down("heard-pause");
}
