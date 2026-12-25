/* core_snd_host_server.inc - the fake PulseAudio server (native protocol 35 subset): one thread per connection, a simulated sink with flow control (REQUEST / UNDERFLOW / DRAIN ack), an independent
 * tagstruct parser that validates every byte the client sends, misbehaviour switches, a command log, and the bytes of every memblock.  A piece of tests/core_snd_host.c (#included in place). */
/* ============================================================================================================================================================
 * Part 2: the fake PulseAudio server
 * ============================================================================================================================================================ */

#define SRV_MAXCONN 512
#define SRV_MAXLOG 4096
#define SRV_RXCAP (40u << 20)
#define PA_CMD_ERROR 0u
#define PA_CMD_REPLY 2u
#define PA_CMD_CREATE 3u
#define PA_CMD_DELETE 4u
#define PA_CMD_AUTH 8u
#define PA_CMD_NAME 9u
#define PA_CMD_DRAIN 12u
#define PA_CMD_REQUEST 61u
#define PA_CMD_OVERFLOW 62u
#define PA_CMD_UNDERFLOW 63u
#define PA_CMD_KILLED 64u
#define PA_CMD_SUSPENDED 76u
#define PA_CMD_MOVED 78u
#define PA_CMD_STARTED 86u
#define PA_CMD_CLIENT_EVENT 91u
#define PA_CMD_STREAM_EVENT 92u
#define PA_CMD_ATTR_CHANGED 94u
#define PA_CMD_MEMBLOCK 0xfffffff0u                 /* log pseudo command: a memblock frame */

enum { MB_NONE = 0,
       MB_DIE,                                      /* the connection is closed on receipt of `cmd` */
       MB_HANG,                                     /* `cmd` is never answered (the connection stays open) */
       MB_GARBAGE,                                  /* the reply to `cmd` is random bytes */
       MB_SHORT_THEN_CLOSE,                         /* half of the reply, then the connection closes */
       MB_BAD_LENGTH,                               /* the reply's descriptor announces a payload far over the limit */
       MB_WRONG_TAG,                                /* the reply carries another tag */
       MB_BAD_SPEC,                                 /* CREATE reply: another sample spec */
       MB_TRUNC_REPLY,                              /* a valid frame whose payload is cut in the middle of an item */
       MB_ERROR_REPLY,                              /* ERROR instead of REPLY (code in mb_arg) */
       MB_SLOW_DRIP,                                /* the reply is sent one byte per 40 ms */
       MB_MEMBLOCK,                                 /* a memblock frame follows the reply */
       MB_UNKNOWN_CMD,                              /* an unknown command (200) follows the reply */
       MB_KILL_STREAM,                              /* PLAYBACK_STREAM_KILLED follows the CREATE reply */
       MB_REQ_BAD_CHANNEL,                          /* a REQUEST for another channel follows the reply */
       MB_REQ_HUGE,                                 /* a REQUEST of 4 GiB - 1 follows the CREATE reply */
       MB_PARTIAL_STALL,                            /* half of a REQUEST frame follows the reply, then silence */
       MB_UNSOLICITED_REPLY,                        /* a REPLY with an unknown tag follows the reply */
       MB_OLD_VERSION,                              /* the AUTH reply announces protocol 12 */
       MB_SHM_FLAGS,                                /* the reply's descriptor has the SHM flag bit set */
       MB_BAD_OFFSET,                               /* the reply's descriptor has a non-zero offset */
       MB_BAD_CHANNEL_REPLY,                        /* the reply's descriptor channel is 3, not -1 */
       MB_ZERO_LENGTH,                              /* the reply is a frame with length 0 */
       MB_TRAILING                                  /* the reply is complete, then 3 stray bytes */
};

struct srv_log { int conn; u32 cmd, tag, len; };
struct srv_conn {
    int used, fd, alive, id, created, nframes_log;
    pthread_t th;
    pthread_mutex_t wmu;                            /* serialises every write to fd */
    u32 version, channel;
    u32 maxlength, tlength, prebuf, minreq, initial_missing;
    int corked, adjust_latency, volume_set, early_requests;
    char media_name[64], app_name[64];
    u8 cookie_zero, spec_ok, cmap_ok;
    u64 granted, received;                          /* flow control: bytes ever requested / ever received */
    u64 queue;                                      /* the simulated sink queue */
    u64 missing_acc;                                /* consumed, not yet requested */
    int playing, drain_pending, deleted, underflow_sent;
    u64 last_pull, dry_since;
    u32 drain_tag;
    u64 last_tick;
    /* S.speaker: what comes out of the loudspeaker (srv_speaker) */
    u64 speaker_ns;                                 /* the end of what the sink has rendered */
    int in_prebuf;
    u64 heard, silent, gap_bytes;                   /* bytes of sound so far / of silence since the last of them / of silence between sounds */
    u32 gaps;
    u64 heard_ms;                                   /* when the last sound so far ends */
    u8 *rx;
    u64 rx_len, rx_cap;
    u32 frames, max_frame, violations, bad_frames;
    u64 first_byte_ms, last_byte_ms;
};

static struct {
    pthread_mutex_t mu;
    pthread_mutex_t mbmu;                           /* the misbehaviour state */
    int lfd, running, closing;
    pthread_t acc;
    char path[160];
    struct srv_conn conns[SRV_MAXCONN];
    int nconns;
    struct srv_log log[SRV_MAXLOG];
    int nlog;
    /* behaviour */
    int refuse;                                     /* accept, then close at once */
    int mb, mb_cmd, mb_count;                       /* misbehaviour kind, the command it applies to (0 = any), how many times */
    u32 mb_arg;
    u32 rate_bpms;                                  /* sink consumption in bytes per ms; 0 = manual (tests call srv_request) */
    int drain_hold;                                 /* never ack DRAIN until srv_drain_ack */
    u32 initial_missing;                            /* 0 = tlength */
    u32 tlength_div;                                /* >1: the server grants tlength / this */
    u32 slow_ms;                                    /* delay before every reply */
    u32 prebuf_override;                            /* the prebuf the CREATE reply grants (0 = as asked): a server that prebuffers more than the client wanted */
    u32 pull_ms, pull_bytes;                         /* a sink that pulls pull_bytes from the stream every pull_ms (pa_peer / PulseAudio's null sink: ~9.8 KB / 51 ms: a staircase, and REQUESTs in those steps); 0 = a continuous sink */
    u32 under_delay_ms;                              /* UNDERFLOW is sent this long after the queue ran empty (pa_peer: 106 ms), not at once */
    u32 tlength_override, minreq_override;           /* the tlength / minreq the CREATE reply grants (0 = as asked): PulseAudio raises both with the sink latency */
    int speaker;                                    /* the sink is PulseAudio's null sink (srv_speaker), not the simpler one of rate_bpms */
    u32 speaker_late_ms;                            /* ... and it begins with a new stream this much later: it had rendered silence ahead while nothing played */
    u64 lat_us;                                     /* the sink latency the CREATE reply reports (0 = 20000): with the minreq it bounds how far playback can run ahead of the REQUESTs */
    int no_replies_after_create;                    /* answer nothing after the CREATE reply (REQUEST flow only) */
    int create_gate;                                 /* CREATE is not answered while nonzero (a stalled server) */
} S = { .mu = PTHREAD_MUTEX_INITIALIZER, .mbmu = PTHREAD_MUTEX_INITIALIZER, .lfd = -1 };

static void srv_misbehave(int kind, int cmd, int count, u32 arg)
{
    pthread_mutex_lock(&S.mbmu);
    S.mb = kind;
    S.mb_cmd = cmd;
    S.mb_count = count;
    S.mb_arg = arg;
    pthread_mutex_unlock(&S.mbmu);
}

/* true when misbehaviour `kind` applies to `cmd` now (consumes one count) */
static int srv_mb(int kind, u32 cmd)
{
    int r = 0;

    pthread_mutex_lock(&S.mbmu);
    if (S.mb == kind && S.mb_count > 0 && (S.mb_cmd == 0 || (u32)S.mb_cmd == cmd)) {
        S.mb_count--;
        r = 1;
    }
    pthread_mutex_unlock(&S.mbmu);
    return r;
}

static u32 srv_mb_arg(void)
{
    u32 v;

    pthread_mutex_lock(&S.mbmu);
    v = S.mb_arg;
    pthread_mutex_unlock(&S.mbmu);
    return v;
}

static int srv_send_all(int fd, const void *b, size_t n)
{
    const char *p = b;

    while (n) {
        ssize_t r = send(fd, p, n, MSG_NOSIGNAL);

        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static int srv_recv_all(int fd, void *b, size_t n)
{
    char *p = b;

    while (n) {
        ssize_t r = recv(fd, p, n, 0);

        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

/* ---- tagstruct builder (independent of the client's) ----------------------------------------------------------------------------------------------- */
struct sw { u8 b[4096]; u32 len; };
static void sw_raw(struct sw *w, const void *p, u32 n) { if (w->len + n <= sizeof(w->b)) { memcpy(w->b + w->len, p, n); w->len += n; } }
static void sw_c(struct sw *w, u8 c) { sw_raw(w, &c, 1); }
static void sw_be(struct sw *w, u32 v) { u8 b[4] = { (u8)(v >> 24), (u8)(v >> 16), (u8)(v >> 8), (u8)v }; sw_raw(w, b, 4); }
static void sw_u32(struct sw *w, u32 v) { sw_c(w, 'L'); sw_be(w, v); }
static void sw_str(struct sw *w, const char *s) { if (s == NULL) { sw_c(w, 'N'); return; } sw_c(w, 't'); sw_raw(w, s, (u32)strlen(s) + 1); }
static void sw_bool(struct sw *w, int v) { sw_c(w, v ? '1' : '0'); }
static void sw_hdr(struct sw *w, u32 cmd, u32 tag) { w->len = 0; sw_u32(w, cmd); sw_u32(w, tag); }

/* One frame: descriptor (length, channel, 0, 0, flags) + payload. */
static int srv_frame(struct srv_conn *c, u32 channel, u32 flags, const void *pl, u32 len)
{
    u8 d[20];
    int r;
    u32 v[5] = { len, channel, 0, 0, flags };
    int i;

    for (i = 0; i < 5; i++) {
        d[4 * i] = (u8)(v[i] >> 24); d[4 * i + 1] = (u8)(v[i] >> 16); d[4 * i + 2] = (u8)(v[i] >> 8); d[4 * i + 3] = (u8)v[i];
    }
    pthread_mutex_lock(&c->wmu);
    if (c->fd < 0)
        r = -1;
    else {
        r = srv_send_all(c->fd, d, 20);
        if (r == 0 && len)
            r = srv_send_all(c->fd, pl, len);
    }
    pthread_mutex_unlock(&c->wmu);
    return r;
}

static int srv_ctl(struct srv_conn *c, const struct sw *w)
{
    return srv_frame(c, 0xffffffffu, 0, w->b, w->len);
}

/* A reply with the misbehaviour switches applied; `cmd` is the command it answers. */
static void srv_reply(struct srv_conn *c, u32 cmd, u32 tag, struct sw *w)
{
    u8 d[20];
    int i;

    if (__atomic_load_n(&S.slow_ms, __ATOMIC_RELAXED))
        usleep(__atomic_load_n(&S.slow_ms, __ATOMIC_RELAXED) * 1000u);
    if (srv_mb(MB_GARBAGE, cmd)) {
        u8 g[48];

        for (i = 0; i < 48; i++)
            g[i] = (u8)(0x5a + i * 37u);
        srv_send_all(c->fd, g, sizeof(g));
        return;
    }
    if (srv_mb(MB_WRONG_TAG, cmd)) {
        sw_hdr(w, PA_CMD_REPLY, tag + 100);
        sw_u32(w, 35);
    }
    if (srv_mb(MB_ERROR_REPLY, cmd)) {
        sw_hdr(w, PA_CMD_ERROR, tag);
        sw_u32(w, srv_mb_arg());
    }
    if (srv_mb(MB_TRUNC_REPLY, cmd)) {
        u32 half = w->len / 2;

        if (half > 12)
            half -= 3;                           /* in the middle of an item */
        srv_frame(c, 0xffffffffu, 0, w->b, half);
        return;
    }
    if (srv_mb(MB_ZERO_LENGTH, cmd)) {
        srv_frame(c, 0xffffffffu, 0, NULL, 0);
        return;
    }
    if (srv_mb(MB_BAD_LENGTH, cmd)) {
        u8 h[20] = { 0x7f, 0xff, 0xff, 0xf0, 0xff, 0xff, 0xff, 0xff };

        srv_send_all(c->fd, h, 20);
        return;
    }
    if (srv_mb(MB_SHM_FLAGS, cmd)) {
        srv_frame(c, 0xffffffffu, 0x80000000u, w->b, w->len);
        return;
    }
    if (srv_mb(MB_BAD_CHANNEL_REPLY, cmd)) {
        srv_frame(c, 3, 0, w->b, w->len);
        return;
    }
    if (srv_mb(MB_BAD_OFFSET, cmd)) {
        u32 v[5] = { w->len, 0xffffffffu, 0, 5, 0 };

        for (i = 0; i < 5; i++) {
            d[4 * i] = (u8)(v[i] >> 24); d[4 * i + 1] = (u8)(v[i] >> 16); d[4 * i + 2] = (u8)(v[i] >> 8); d[4 * i + 3] = (u8)v[i];
        }
        pthread_mutex_lock(&c->wmu);
        srv_send_all(c->fd, d, 20);
        srv_send_all(c->fd, w->b, w->len);
        pthread_mutex_unlock(&c->wmu);
        return;
    }
    if (srv_mb(MB_SHORT_THEN_CLOSE, cmd)) {
        u8 h[20] = { 0, 0, (u8)(w->len >> 8), (u8)w->len, 0xff, 0xff, 0xff, 0xff };

        srv_send_all(c->fd, h, 20);
        srv_send_all(c->fd, w->b, w->len / 2);
        shutdown(c->fd, SHUT_RDWR);
        return;
    }
    if (srv_mb(MB_SLOW_DRIP, cmd)) {
        u8 h[20] = { 0, 0, (u8)(w->len >> 8), (u8)w->len, 0xff, 0xff, 0xff, 0xff };
        u32 k;

        for (i = 0; i < 20; i++) {
            if (srv_send_all(c->fd, h + i, 1) != 0)
                return;
            usleep(40000);
        }
        for (k = 0; k < w->len; k++) {
            if (srv_send_all(c->fd, w->b + k, 1) != 0)
                return;
            usleep(40000);
        }
        return;
    }
    srv_ctl(c, w);
    if (srv_mb(MB_TRAILING, cmd)) {
        u8 x[3] = { 1, 2, 3 };

        srv_send_all(c->fd, x, 3);
    }
    if (srv_mb(MB_UNSOLICITED_REPLY, cmd)) {
        struct sw u;

        sw_hdr(&u, PA_CMD_REPLY, 0x7777);
        srv_ctl(c, &u);
    }
    if (srv_mb(MB_UNKNOWN_CMD, cmd)) {
        struct sw u;

        sw_hdr(&u, 200, 0xffffffffu);
        sw_u32(&u, c->channel);
        srv_ctl(c, &u);
    }
    if (srv_mb(MB_MEMBLOCK, cmd)) {
        u8 pcm[16] = { 0 };

        srv_frame(c, c->channel, 0, pcm, 16);
    }
    if (srv_mb(MB_KILL_STREAM, cmd)) {
        struct sw u;

        sw_hdr(&u, PA_CMD_KILLED, 0xffffffffu);
        sw_u32(&u, c->channel);
        srv_ctl(c, &u);
    }
    if (srv_mb(MB_REQ_BAD_CHANNEL, cmd)) {
        struct sw u;

        sw_hdr(&u, PA_CMD_REQUEST, 0xffffffffu);
        sw_u32(&u, c->channel + 5);
        sw_u32(&u, 4096);
        srv_ctl(c, &u);
    }
    if (srv_mb(MB_REQ_HUGE, cmd)) {
        struct sw u;

        sw_hdr(&u, PA_CMD_REQUEST, 0xffffffffu);
        sw_u32(&u, c->channel);
        sw_u32(&u, 0xffffffffu);
        srv_ctl(c, &u);
    }
    if (srv_mb(MB_PARTIAL_STALL, cmd)) {
        struct sw u;

        sw_hdr(&u, PA_CMD_REQUEST, 0xffffffffu);
        sw_u32(&u, c->channel);
        sw_u32(&u, 4096);
        {
            u8 h[20] = { 0, 0, 0, (u8)u.len, 0xff, 0xff, 0xff, 0xff };

            srv_send_all(c->fd, h, 20);
            srv_send_all(c->fd, u.b, u.len / 2);
        }
    }
}

static void srv_log_cmd(struct srv_conn *c, u32 cmd, u32 tag, u32 len)
{
    pthread_mutex_lock(&S.mu);
    if (S.nlog < SRV_MAXLOG) {
        struct srv_log *l = &S.log[S.nlog++];

        l->conn = c->id;
        l->cmd = cmd;
        l->tag = tag;
        l->len = len;
    }
    pthread_mutex_unlock(&S.mu);
}

/* ---- parsing what the client sent ---------------------------------------------------------------------------------------------------------------------- */
struct tr { const u8 *d; u32 len, pos; int err; };
static u32 tr_u32(struct tr *t)
{
    u32 v = 0;

    if (t->err || t->len - t->pos < 5 || t->d[t->pos] != 'L') { t->err = 1; return 0; }
    v = ((u32)t->d[t->pos + 1] << 24) | ((u32)t->d[t->pos + 2] << 16) | ((u32)t->d[t->pos + 3] << 8) | t->d[t->pos + 4];
    t->pos += 5;
    return v;
}
static u32 tr_u8(struct tr *t)
{
    u32 v = 0;

    if (t->err || t->len - t->pos < 2 || t->d[t->pos] != 'B') { t->err = 1; return 0; }
    v = t->d[t->pos + 1];
    t->pos += 2;
    return v;
}
static int tr_bool(struct tr *t)
{
    int v = 0;

    if (t->err || t->pos >= t->len || (t->d[t->pos] != '1' && t->d[t->pos] != '0')) { t->err = 1; return 0; }
    v = t->d[t->pos] == '1';
    t->pos++;
    return v;
}
/* a string into out (NULL / 'N' gives an empty string and *isnull) */
static void tr_str(struct tr *t, char *out, u32 cap, int *isnull)
{
    u32 i = 0;

    if (isnull)
        *isnull = 0;
    out[0] = 0;
    if (t->err || t->pos >= t->len) { t->err = 1; return; }
    if (t->d[t->pos] == 'N') { t->pos++; if (isnull) *isnull = 1; return; }
    if (t->d[t->pos] != 't') { t->err = 1; return; }
    t->pos++;
    while (t->pos < t->len && t->d[t->pos] && i + 1 < cap)
        out[i++] = (char)t->d[t->pos++];
    out[i] = 0;
    if (t->pos >= t->len || t->d[t->pos] != 0) { t->err = 1; return; }
    t->pos++;
}
static int tr_arb(struct tr *t, const u8 **p, u32 n)
{
    u32 l;

    if (t->err || t->len - t->pos < 5 || t->d[t->pos] != 'x') { t->err = 1; return 0; }
    l = ((u32)t->d[t->pos + 1] << 24) | ((u32)t->d[t->pos + 2] << 16) | ((u32)t->d[t->pos + 3] << 8) | t->d[t->pos + 4];
    if (l != n || t->len - t->pos - 5 < n) { t->err = 1; return 0; }
    *p = t->d + t->pos + 5;
    t->pos += 5 + n;
    return 1;
}
/* proplist: returns media.name / application.name when present */
static void tr_proplist(struct tr *t, char *media_name, char *app_name)
{
    if (t->err || t->pos >= t->len || t->d[t->pos] != 'P') { t->err = 1; return; }
    t->pos++;
    for (;;) {
        char key[64], val[64];
        int isnull;
        u32 l;
        const u8 *p;

        tr_str(t, key, sizeof(key), &isnull);
        if (t->err)
            return;
        if (isnull)
            return;
        l = tr_u32(t);
        if (t->err || l > 60) { t->err = 1; return; }
        if (!tr_arb(t, &p, l))
            return;
        memcpy(val, p, l);
        val[l ? l - 1 : 0] = 0;
        if (strcmp(key, "media.name") == 0 && media_name)
            snprintf(media_name, 64, "%s", val);
        if (strcmp(key, "application.name") == 0 && app_name)
            snprintf(app_name, 64, "%s", val);
    }
}

static u64 srv_now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000u + (u64)ts.tv_nsec / 1000000u;
}

static void srv_send_request(struct srv_conn *c, u32 n)
{
    struct sw w;

    sw_hdr(&w, PA_CMD_REQUEST, 0xffffffffu);
    sw_u32(&w, c->channel);
    sw_u32(&w, n);
    pthread_mutex_lock(&S.mu);
    c->granted += n;
    pthread_mutex_unlock(&S.mu);
    srv_ctl(c, &w);
}

static void srv_send_underflow(struct srv_conn *c)
{
    struct sw w;

    sw_hdr(&w, PA_CMD_UNDERFLOW, 0xffffffffu);
    sw_u32(&w, c->channel);
    sw_c(&w, 'r');
    sw_c(&w, 0); sw_c(&w, 0); sw_c(&w, 0); sw_c(&w, 0); sw_c(&w, 0); sw_c(&w, 0); sw_c(&w, 0); sw_c(&w, 0);
    srv_ctl(c, &w);
}

static void srv_ack_drain(struct srv_conn *c, u32 tag)
{
    struct sw w;

    sw_hdr(&w, PA_CMD_REPLY, tag);
    srv_ctl(c, &w);
}

/* What a sink that can choose its latency renders at once (fix_playback_buffer_attr in protocol-native.c). */
static u64 srv_block(const struct srv_conn *c)
{
    return c->early_requests || c->tlength <= 2 * c->minreq ? c->minreq : c->tlength - 2 * c->minreq;
}

/* A stream on PulseAudio 17's null sink, at playback speed (module-null-sink.c, protocol-native.c, memblockq.c).  The sink renders one block at a time, always when the last one has been heard.  What the stream does not have then is silence, and the stream prebuffers again; when it goes on, the silence rendered ahead is taken back
 * (a rewind).  The caller holds S.mu. */
static void srv_speaker(struct srv_conn *c, u32 *req, int *under, int *ack)
{
    const u64 now = (u64)now_ns(), block = srv_block(c);

    if (c->speaker_ns == 0) {
        c->speaker_ns = now + __atomic_load_n(&S.speaker_late_ms, __ATOMIC_RELAXED) * 1000000ull;
        c->in_prebuf = 1;
    }
    if (c->in_prebuf && c->queue > 0 && (c->queue >= c->prebuf || c->drain_pending)) {
        c->in_prebuf = 0;
        if (c->silent > 0 && c->speaker_ns > now) {
            u64 back = (c->speaker_ns - now) * 192 / 1000000;

            if (back > c->silent)
                back = c->silent;
            c->silent -= back;
            c->speaker_ns -= back * 1000000 / 192;
        }
    }
    while (now >= c->speaker_ns) {
        const u64 take = c->in_prebuf ? 0 : c->queue < block ? c->queue : block;

        if (take > 0) {
            if (c->heard > 0 && c->silent > 0) {
                c->gaps++;
                c->gap_bytes += c->silent;
            }
            c->silent = 0;
            c->heard += take;
            c->queue -= take;
            c->missing_acc += take;
            c->heard_ms = (c->speaker_ns + take * 1000000 / 192) / 1000000;
            c->underflow_sent = 0;
        } else if (c->drain_pending && c->queue == 0) {
            *ack = 1;
            c->drain_pending = 0;
        }
        if (take < block) {
            c->silent += block - take;
            c->in_prebuf = 1;
            if (!c->underflow_sent && c->heard > 0 && !c->drain_pending)
                *under = c->underflow_sent = 1;
        }
        c->speaker_ns += block * 1000000 / 192;
    }
    if (c->missing_acc >= c->minreq || (c->missing_acc > 0 && c->in_prebuf)) {
        *req = (u32)c->missing_acc;
        c->missing_acc = 0;
    }
}

/* The simulated sink: consumes queued bytes at rate_bpms, requests refills in steps of at least minreq, signals UNDERFLOW, acknowledges DRAIN. */
static void srv_tick(struct srv_conn *c)
{
    u64 now = srv_now_ms(), dt;
    u32 rate = __atomic_load_n(&S.rate_bpms, __ATOMIC_RELAXED);
    int ack = 0, under = 0;
    u32 req = 0, dtag = 0;

    pthread_mutex_lock(&S.mu);                      /* last_tick is read by srv_info() under the same lock */
    dt = now - c->last_tick;
    c->last_tick = now;
    if (!c->created) {
        pthread_mutex_unlock(&S.mu);
        return;
    }
    if (__atomic_load_n(&S.speaker, __ATOMIC_RELAXED)) {
        dtag = c->drain_tag;
        srv_speaker(c, &req, &under, &ack);
    } else if (rate) {
        if (!c->playing && (c->queue >= c->prebuf || c->drain_pending) && c->queue > 0)
            c->playing = 1;
        if (c->playing) {
            u64 take = dt * rate;
            u32 pull = __atomic_load_n(&S.pull_ms, __ATOMIC_RELAXED);

            if (pull) {                                  /* the staircase: pull_bytes at once, once per pull_ms */
                if (c->last_pull == 0) {                   /* the sink starts: its first pull is one pull_ms away */
                    c->last_pull = now;
                    take = 0;
                } else if (now - c->last_pull >= pull) {
                    take = __atomic_load_n(&S.pull_bytes, __ATOMIC_RELAXED);
                    c->last_pull = now;
                } else
                    take = 0;
            }
            if (take > c->queue)
                take = c->queue;
            c->queue -= take;
            c->missing_acc += take;
            if (c->queue == 0) {
                c->playing = 0;
                c->last_pull = 0;
                if (c->dry_since == 0)
                    c->dry_since = now;
            }
        }
        if (c->queue > 0)
            c->dry_since = 0;
        else if (c->dry_since != 0 && !c->underflow_sent && !c->drain_pending && now - c->dry_since >= __atomic_load_n(&S.under_delay_ms, __ATOMIC_RELAXED)) {
            under = 1;
            c->underflow_sent = 1;
        }
        if (c->missing_acc >= c->minreq || (c->missing_acc > 0 && c->queue == 0)) {
            req = (u32)c->missing_acc;
            c->missing_acc = 0;
        }
        if (c->queue > 0)
            c->underflow_sent = 0;
        if (c->drain_pending && c->queue == 0 && !__atomic_load_n(&S.drain_hold, __ATOMIC_RELAXED)) {
            ack = 1;
            dtag = c->drain_tag;
            c->drain_pending = 0;
        }
    }
    pthread_mutex_unlock(&S.mu);
    if (req)
        srv_send_request(c, req);
    if (under)
        srv_send_underflow(c);
    if (ack)
        srv_ack_drain(c, dtag);
}

static void srv_handle_ctl(struct srv_conn *c, const u8 *pl, u32 len)
{
    struct tr t = { pl, len, 0, 0 };
    u32 cmd = tr_u32(&t), tag = tr_u32(&t);
    struct sw w;

    if (t.err)
        return;
    srv_log_cmd(c, cmd, tag, len);
    if (srv_mb(MB_DIE, cmd)) {
        shutdown(c->fd, SHUT_RDWR);
        return;
    }
    if (srv_mb(MB_HANG, cmd)) {
        for (;;) {                                   /* never answers: wait for the client to give up */
            char x;
            ssize_t r = recv(c->fd, &x, 1, MSG_PEEK);

            if (r <= 0)
                return;
            usleep(10000);
        }
    }
    switch (cmd) {
    case PA_CMD_AUTH: {
        u32 ver = tr_u32(&t);
        const u8 *ck = NULL;
        u32 i, z = 1;

        if (!tr_arb(&t, &ck, 256) || t.pos != t.len) {
            sw_hdr(&w, PA_CMD_ERROR, tag);
            sw_u32(&w, 3);
            srv_reply(c, cmd, tag, &w);
            return;
        }
        for (i = 0; i < 256; i++)
            if (ck[i])
                z = 0;
        pthread_mutex_lock(&S.mu);
        c->version = ver;
        c->cookie_zero = (u8)z;
        pthread_mutex_unlock(&S.mu);
        sw_hdr(&w, PA_CMD_REPLY, tag);
        sw_u32(&w, srv_mb(MB_OLD_VERSION, cmd) ? 12 : 35);
        srv_reply(c, cmd, tag, &w);
        return;
    }
    case PA_CMD_NAME: {
        char mn[64] = "", an[64] = "";

        tr_proplist(&t, mn, an);
        if (t.err || t.pos != t.len) {
            sw_hdr(&w, PA_CMD_ERROR, tag);
            sw_u32(&w, 3);
            srv_reply(c, cmd, tag, &w);
            return;
        }
        pthread_mutex_lock(&S.mu);
        snprintf(c->app_name, sizeof(c->app_name), "%s", an);
        pthread_mutex_unlock(&S.mu);
        sw_hdr(&w, PA_CMD_REPLY, tag);
        sw_u32(&w, 1 + (u32)c->id);
        srv_reply(c, cmd, tag, &w);
        return;
    }
    case PA_CMD_CREATE: {
        while (__atomic_load_n(&S.create_gate, __ATOMIC_SEQ_CST))
            usleep(1000);
        u32 fmt, ch, rate, nch, i, sink_index, maxl, tl, pre, mr, syncid, vch, n_formats;
        char sink_name[64], mn[64] = "";
        int corked, isnull, b[16];
        u8 ok = 1;

        if (t.err || t.pos >= t.len || t.d[t.pos] != 'a') { ok = 0; goto bad_create; }
        fmt = t.d[t.pos + 1]; ch = t.d[t.pos + 2];
        rate = ((u32)t.d[t.pos + 3] << 24) | ((u32)t.d[t.pos + 4] << 16) | ((u32)t.d[t.pos + 5] << 8) | t.d[t.pos + 6];
        t.pos += 7;
        if (t.pos + 2 > t.len || t.d[t.pos] != 'm') { ok = 0; goto bad_create; }
        nch = t.d[t.pos + 1];
        if (t.pos + 2 + nch > t.len) { ok = 0; goto bad_create; }
        ok = (nch == 2 && t.d[t.pos + 2] == 1 && t.d[t.pos + 3] == 2);
        t.pos += 2 + nch;
        sink_index = tr_u32(&t);
        tr_str(&t, sink_name, sizeof(sink_name), &isnull);
        maxl = tr_u32(&t);
        corked = tr_bool(&t);
        tl = tr_u32(&t);
        pre = tr_u32(&t);
        mr = tr_u32(&t);
        syncid = tr_u32(&t);
        if (t.err || t.pos >= t.len || t.d[t.pos] != 'v') { ok = 0; goto bad_create; }
        vch = t.d[t.pos + 1];
        if (t.pos + 2 + 4 * vch > t.len || vch != 2) { ok = 0; goto bad_create; }
        t.pos += 2 + 4 * vch;
        for (i = 0; i < 7; i++)                       /* v12 */
            b[i] = tr_bool(&t);
        b[7] = tr_bool(&t);                           /* muted */
        b[8] = tr_bool(&t);                           /* adjust_latency */
        tr_proplist(&t, mn, NULL);
        b[9] = tr_bool(&t);                           /* volume_set */
        b[10] = tr_bool(&t);                          /* early_requests */
        b[11] = tr_bool(&t);                          /* muted_set */
        b[12] = tr_bool(&t);
        b[13] = tr_bool(&t);
        b[14] = tr_bool(&t);                          /* relative_volume */
        b[15] = tr_bool(&t);                          /* passthrough */
        n_formats = tr_u8(&t);
        if (t.err || t.pos != t.len || n_formats != 0 || sink_index != 0xffffffffu || !isnull || syncid != 0 || fmt != 3 || ch != 2 || rate != 48000)
            ok = 0;
        for (i = 0; i < 16; i++)
            if (b[i] && i != 10)
                ok = 0;
    bad_create:
        if (!ok || t.err) {
            pthread_mutex_lock(&S.mu);
            c->bad_frames++;
            pthread_mutex_unlock(&S.mu);
            sw_hdr(&w, PA_CMD_ERROR, tag);
            sw_u32(&w, 3);
            srv_reply(c, cmd, tag, &w);
            return;
        }
        {
            u32 div = __atomic_load_n(&S.tlength_div, __ATOMIC_RELAXED), im = __atomic_load_n(&S.initial_missing, __ATOMIC_RELAXED);
            u32 gtl = div > 1 ? tl / div : tl, gmax = maxl < gtl ? gtl : maxl;

            if (srv_mb(MB_BAD_SPEC, cmd))
                rate = 44100;
            pthread_mutex_lock(&S.mu);
            c->channel = 7 + (u32)c->id;
            if (__atomic_load_n(&S.prebuf_override, __ATOMIC_RELAXED))
                pre = __atomic_load_n(&S.prebuf_override, __ATOMIC_RELAXED);
            if (__atomic_load_n(&S.tlength_override, __ATOMIC_RELAXED)) {
                gtl = __atomic_load_n(&S.tlength_override, __ATOMIC_RELAXED);
                gmax = maxl < gtl ? gtl : maxl;
            }
            if (__atomic_load_n(&S.minreq_override, __ATOMIC_RELAXED))
                mr = __atomic_load_n(&S.minreq_override, __ATOMIC_RELAXED);
            if (pre > gtl + 4 - mr)
                pre = gtl + 4 - mr;
            c->maxlength = gmax; c->tlength = gtl; c->prebuf = pre; c->minreq = mr;
            c->corked = corked; c->adjust_latency = b[8]; c->volume_set = b[9]; c->early_requests = b[10];
            snprintf(c->media_name, sizeof(c->media_name), "%s", mn);
            c->initial_missing = im ? im : gtl;
            c->granted = c->initial_missing;
            c->created = 1;
            c->last_tick = srv_now_ms();
            pthread_mutex_unlock(&S.mu);
            sw_hdr(&w, PA_CMD_REPLY, tag);
            sw_u32(&w, c->channel);
            sw_u32(&w, 100 + c->channel);                      /* sink input */
            sw_u32(&w, c->initial_missing);
            sw_u32(&w, gmax); sw_u32(&w, gtl); sw_u32(&w, pre); sw_u32(&w, mr);
            sw_c(&w, 'a'); sw_c(&w, 3); sw_c(&w, 2); sw_be(&w, rate);
            sw_c(&w, 'm'); sw_c(&w, 2); sw_c(&w, 1); sw_c(&w, 2);
            sw_u32(&w, 1);
            sw_str(&w, "null");
            sw_bool(&w, 0);
            {
                u64 lat = __atomic_load_n(&S.lat_us, __ATOMIC_RELAXED);

                if (__atomic_load_n(&S.speaker, __ATOMIC_RELAXED))
                    lat = srv_block(c) * 1000 / 192;
                else if (lat == 0)
                    lat = 20000;
                sw_c(&w, 'U'); sw_be(&w, (u32)(lat >> 32)); sw_be(&w, (u32)lat);
            }
            sw_c(&w, 'f'); sw_c(&w, 'B'); sw_c(&w, 0); sw_c(&w, 'P'); sw_c(&w, 'N');       /* format info: encoding ANY, empty proplist */
            srv_reply(c, cmd, tag, &w);
        }
        return;
    }
    case PA_CMD_DRAIN: {
        u32 chan = tr_u32(&t);

        if (t.err || t.pos != t.len || chan != c->channel) {
            sw_hdr(&w, PA_CMD_ERROR, tag);
            sw_u32(&w, 5);
            srv_reply(c, cmd, tag, &w);
            return;
        }
        if (__atomic_load_n(&S.rate_bpms, __ATOMIC_RELAXED) || __atomic_load_n(&S.speaker, __ATOMIC_RELAXED)) {
            pthread_mutex_lock(&S.mu);
            c->drain_pending = 1;
            c->drain_tag = tag;
            pthread_mutex_unlock(&S.mu);
        } else if (!__atomic_load_n(&S.drain_hold, __ATOMIC_RELAXED)) {
            sw_hdr(&w, PA_CMD_REPLY, tag);
            srv_reply(c, cmd, tag, &w);
        } else {
            pthread_mutex_lock(&S.mu);
            c->drain_pending = 1;
            c->drain_tag = tag;
            pthread_mutex_unlock(&S.mu);
        }
        return;
    }
    case PA_CMD_DELETE: {
        u32 chan = tr_u32(&t);
        pthread_mutex_lock(&S.mu);
        if (!t.err && t.pos == t.len && chan == c->channel)
            c->deleted = 1;
        else
            c->bad_frames++;
        pthread_mutex_unlock(&S.mu);
        sw_hdr(&w, PA_CMD_REPLY, tag);
        srv_ctl(c, &w);
        return;
    }
    default:
        pthread_mutex_lock(&S.mu);
        c->bad_frames++;
        pthread_mutex_unlock(&S.mu);
        sw_hdr(&w, PA_CMD_ERROR, tag);
        sw_u32(&w, 2);
        srv_ctl(c, &w);
        return;
    }
}

static void *srv_conn_main(void *arg)
{
    struct srv_conn *c = arg;
    u8 d[20];
    u8 *pl = malloc(1u << 20);

    if (__atomic_load_n(&S.refuse, __ATOMIC_RELAXED))
        goto done;
    for (;;) {
        u32 len, chan, fl;
        struct pollfd pf = { c->fd, POLLIN, 0 };
        int pr = poll(&pf, 1, __atomic_load_n(&S.rate_bpms, __ATOMIC_RELAXED) || __atomic_load_n(&S.speaker, __ATOMIC_RELAXED) ? 1 : 20);

        if (pr < 0 && errno != EINTR)
            break;
        if (pr == 0 || pr < 0) {
            srv_tick(c);
            continue;
        }
        if (srv_recv_all(c->fd, d, 20) != 0)
            break;
        len = ((u32)d[0] << 24) | ((u32)d[1] << 16) | ((u32)d[2] << 8) | d[3];
        chan = ((u32)d[4] << 24) | ((u32)d[5] << 16) | ((u32)d[6] << 8) | d[7];
        fl = ((u32)d[16] << 24) | ((u32)d[17] << 16) | ((u32)d[18] << 8) | d[19];
        if (len > (1u << 20))
            break;
        if (len && srv_recv_all(c->fd, pl, len) != 0)
            break;
        if (chan == 0xffffffffu) {
            srv_handle_ctl(c, pl, len);
        } else {                                     /* a memblock */
            int bad = 0;

            pthread_mutex_lock(&S.mu);
            if (chan != c->channel || fl != 0 || d[8] || d[9] || d[10] || d[11] || d[12] || d[13] || d[14] || d[15] || (len & 3u) != 0 || len == 0)
                bad = 1;
            if (c->granted - c->received < len)
                bad = 1;                              /* more than the outstanding credit */
            if (bad)
                c->violations++;
            if (c->rx_len + len <= SRV_RXCAP) {
                if (c->rx_len + len > c->rx_cap) {
                    c->rx_cap = (c->rx_len + len) * 2 + 4096;
                    c->rx = realloc(c->rx, c->rx_cap);
                }
                memcpy(c->rx + c->rx_len, pl, len);
                c->rx_len += len;
            }
            c->received += len;
            c->queue += len;
            c->frames++;
            if (len > c->max_frame)
                c->max_frame = len;
            if (c->first_byte_ms == 0)
                c->first_byte_ms = srv_now_ms();
            c->last_byte_ms = srv_now_ms();
            if (S.nlog < SRV_MAXLOG) {
                struct srv_log *l = &S.log[S.nlog++];

                l->conn = c->id; l->cmd = PA_CMD_MEMBLOCK; l->tag = 0; l->len = len;
            }
            pthread_mutex_unlock(&S.mu);
        }
        srv_tick(c);
    }
done:
    free(pl);
    pthread_mutex_lock(&c->wmu);                     /* an injector never writes to a closed (or reused) descriptor */
    close(c->fd);
    c->fd = -1;
    pthread_mutex_unlock(&c->wmu);
    pthread_mutex_lock(&S.mu);
    c->alive = 0;
    pthread_mutex_unlock(&S.mu);
    return NULL;
}

static void *srv_accept_main(void *unused)
{
    (void)unused;
    for (;;) {
        struct pollfd pf = { S.lfd, POLLIN, 0 };
        int fd, i;

        if (poll(&pf, 1, 50) <= 0) {
            if (__atomic_load_n(&S.closing, __ATOMIC_ACQUIRE))
                break;
            continue;
        }
        if (__atomic_load_n(&S.closing, __ATOMIC_ACQUIRE))
            break;
        fd = accept4(S.lfd, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0)
            continue;
        pthread_mutex_lock(&S.mu);
        for (i = 0; i < SRV_MAXCONN; i++) {
            if (!S.conns[i].used)
                break;
            if (!S.conns[i].alive) {                  /* a finished connection: its thread is only returning; reuse the entry */
                pthread_join(S.conns[i].th, NULL);
                free(S.conns[i].rx);
                pthread_mutex_destroy(&S.conns[i].wmu);
                S.conns[i].used = 0;
                break;
            }
        }
        if (i == SRV_MAXCONN) {
            pthread_mutex_unlock(&S.mu);
            close(fd);
            continue;
        }
        {
            struct srv_conn *c = &S.conns[i];

            memset(c, 0, sizeof(*c));
            c->used = 1;
            c->fd = fd;
            c->alive = 1;
            c->id = S.nconns++;
            pthread_mutex_init(&c->wmu, NULL);
            pthread_create(&c->th, NULL, srv_conn_main, c);
        }
        pthread_mutex_unlock(&S.mu);
    }
    return NULL;
}

/* connections are indexed by their id (arrival order) */
static struct srv_conn *srv_conn_by_id(int id)
{
    int i;

    for (i = 0; i < SRV_MAXCONN; i++)
        if (S.conns[i].used && S.conns[i].id == id)
            return &S.conns[i];
    return NULL;
}

static int srv_start(const char *dir)
{
    struct sockaddr_un un = { .sun_family = AF_UNIX };
    char sub[200];

    snprintf(sub, sizeof(sub), "%s/pulse", dir);
    mkdir(sub, 0700);
    snprintf(S.path, sizeof(S.path), "%s/pulse/native", dir);
    if (strlen(S.path) >= sizeof(un.sun_path))
        return -1;
    memcpy(un.sun_path, S.path, strlen(S.path) + 1);
    unlink(S.path);
    S.lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (S.lfd < 0 || bind(S.lfd, (struct sockaddr *)&un, sizeof(un)) != 0 || listen(S.lfd, 32) != 0)
        return -1;
    __atomic_store_n(&S.closing, 0, __ATOMIC_RELEASE);
    S.running = 1;
    pthread_create(&S.acc, NULL, srv_accept_main, NULL);
    return 0;
}

/* Kill every connection (the server process dies: every descriptor it holds closes), join the threads. */
static void srv_kill_all(void)
{
    int i;

    pthread_mutex_lock(&S.mu);
    for (i = 0; i < SRV_MAXCONN; i++)
        if (S.conns[i].used && S.conns[i].alive) {
            pthread_mutex_lock(&S.conns[i].wmu);
            if (S.conns[i].fd >= 0)
                shutdown(S.conns[i].fd, SHUT_RDWR);
            pthread_mutex_unlock(&S.conns[i].wmu);
        }
    pthread_mutex_unlock(&S.mu);
    for (i = 0; i < SRV_MAXCONN; i++)
        if (S.conns[i].used) {
            pthread_join(S.conns[i].th, NULL);
            free(S.conns[i].rx);
            pthread_mutex_destroy(&S.conns[i].wmu);
            S.conns[i].used = 0;
        }
}

static void srv_stop(void)
{
    if (!S.running)
        return;
    __atomic_store_n(&S.closing, 1, __ATOMIC_RELEASE);
    pthread_join(S.acc, NULL);
    close(S.lfd);
    S.lfd = -1;
    unlink(S.path);
    S.running = 0;
}

static void srv_free_log(void)
{
    pthread_mutex_lock(&S.mu);
    S.nlog = 0;
    pthread_mutex_unlock(&S.mu);
}

/* number of logged commands `cmd` on connection `conn` (conn < 0: any) */
static int srv_count(int conn, u32 cmd)
{
    int i, n = 0;

    pthread_mutex_lock(&S.mu);
    for (i = 0; i < S.nlog; i++)
        if (S.log[i].cmd == cmd && (conn < 0 || S.log[i].conn == conn))
            n++;
    pthread_mutex_unlock(&S.mu);
    return n;
}

/* the control commands of connection `conn` in order (memblocks excluded) */
static int conn_cmds(int conn, u32 *out, int max)
{
    int i, n = 0;

    pthread_mutex_lock(&S.mu);
    for (i = 0; i < S.nlog && n < max; i++)
        if (S.log[i].conn == conn && S.log[i].cmd != PA_CMD_MEMBLOCK)
            out[n++] = S.log[i].cmd;
    pthread_mutex_unlock(&S.mu);
    return n;
}

static int srv_total_conns(void)
{
    int n;

    pthread_mutex_lock(&S.mu);
    n = S.nconns;
    pthread_mutex_unlock(&S.mu);
    return n;
}

static int srv_conn_alive(int id)
{
    struct srv_conn *c;
    int r;

    pthread_mutex_lock(&S.mu);
    c = srv_conn_by_id(id);
    r = c != NULL && c->alive;
    pthread_mutex_unlock(&S.mu);
    return r;
}

static void srv_kill_conn(int conn)
{
    struct srv_conn *c;

    pthread_mutex_lock(&S.mu);
    c = srv_conn_by_id(conn);
    if (c != NULL && c->alive) {
        pthread_mutex_lock(&c->wmu);
        if (c->fd >= 0)
            shutdown(c->fd, SHUT_RDWR);
        pthread_mutex_unlock(&c->wmu);
    }
    pthread_mutex_unlock(&S.mu);
}

/* ---- test-side accessors and injectors -------------------------------------------------------------------------------------------------------------------------- */
struct srv_info { u64 granted, received, queue, heard, gap_bytes, heard_ms; u32 gaps, early_requests; u32 frames, max_frame, violations, bad_frames, tlength, maxlength, prebuf, minreq, channel, version; int created, deleted, drain_pending, corked, alive, playing; u64 rx_len; u8 cookie_zero; char media_name[64], app_name[64]; u64 first_ms, last_ms; };

static struct srv_info srv_info(int conn)
{
    struct srv_info r;
    struct srv_conn *c;

    memset(&r, 0, sizeof(r));
    pthread_mutex_lock(&S.mu);
    c = srv_conn_by_id(conn);
    if (c != NULL) {
        r.granted = c->granted; r.received = c->received; r.queue = c->queue; r.playing = c->playing;
        if (c->playing && __atomic_load_n(&S.rate_bpms, __ATOMIC_RELAXED)) {          /* the sink consumes continuously: bring the snapshot up to now (the connection thread only ticks every ms) */
            u64 extra = (srv_now_ms() - c->last_tick) * __atomic_load_n(&S.rate_bpms, __ATOMIC_RELAXED);

            r.queue = c->queue > extra ? c->queue - extra : 0;
        } r.frames = c->frames; r.max_frame = c->max_frame;
        r.violations = c->violations; r.bad_frames = c->bad_frames; r.tlength = c->tlength; r.maxlength = c->maxlength; r.prebuf = c->prebuf;
        r.minreq = c->minreq; r.channel = c->channel; r.version = c->version; r.created = c->created; r.deleted = c->deleted;
        r.drain_pending = c->drain_pending; r.corked = c->corked; r.alive = c->alive; r.rx_len = c->rx_len; r.cookie_zero = c->cookie_zero;
        memcpy(r.media_name, c->media_name, sizeof(r.media_name));
        memcpy(r.app_name, c->app_name, sizeof(r.app_name));
        r.heard = c->heard; r.gaps = c->gaps; r.gap_bytes = c->gap_bytes; r.heard_ms = c->heard_ms; r.early_requests = (u32)c->early_requests;
        r.first_ms = c->first_byte_ms;
        r.last_ms = c->last_byte_ms;
    }
    pthread_mutex_unlock(&S.mu);
    return r;
}

/* compare the bytes the server received on `conn` with `exp` (`len` bytes): 1 = identical (and no more) */
static int srv_rx_equals(int conn, const u8 *exp, u64 len)
{
    struct srv_conn *c;
    int r = 0;

    pthread_mutex_lock(&S.mu);
    c = srv_conn_by_id(conn);
    if (c != NULL && c->rx_len == len && (len == 0 || memcmp(c->rx, exp, len) == 0))
        r = 1;
    pthread_mutex_unlock(&S.mu);
    return r;
}

static int srv_request(int conn, u32 n)
{
    struct srv_conn *c;
    int ok;

    pthread_mutex_lock(&S.mu);
    c = srv_conn_by_id(conn);
    ok = c != NULL && c->alive && c->created;
    pthread_mutex_unlock(&S.mu);
    if (ok)
        srv_send_request(c, n);
    return ok;
}

static int srv_underflow(int conn)
{
    struct srv_conn *c;
    int ok;

    pthread_mutex_lock(&S.mu);
    c = srv_conn_by_id(conn);
    ok = c != NULL && c->alive && c->created;
    pthread_mutex_unlock(&S.mu);
    if (ok)
        srv_send_underflow(c);
    return ok;
}

/* a control notification: cmd, channel (0 = the stream's), extra words */
static int srv_notify(int conn, u32 cmd, u32 chan_delta, const u32 *extra, int nextra)
{
    struct srv_conn *c;
    struct sw w;
    int ok, i;

    pthread_mutex_lock(&S.mu);
    c = srv_conn_by_id(conn);
    ok = c != NULL && c->alive;
    pthread_mutex_unlock(&S.mu);
    if (!ok)
        return 0;
    sw_hdr(&w, cmd, 0xffffffffu);
    sw_u32(&w, c->channel + chan_delta);
    for (i = 0; i < nextra; i++)
        sw_u32(&w, extra[i]);
    srv_ctl(c, &w);
    return 1;
}

static int srv_send_raw(int conn, const void *b, u32 n)
{
    struct srv_conn *c;
    int ok;

    pthread_mutex_lock(&S.mu);
    c = srv_conn_by_id(conn);
    ok = c != NULL && c->alive;
    pthread_mutex_unlock(&S.mu);
    if (!ok)
        return 0;
    pthread_mutex_lock(&c->wmu);
    ok = c->fd >= 0 && srv_send_all(c->fd, b, n) == 0;
    pthread_mutex_unlock(&c->wmu);
    return ok;
}

static int srv_drain_ack(int conn)
{
    struct srv_conn *c;
    u32 tag = 0;
    int ok = 0;

    pthread_mutex_lock(&S.mu);
    c = srv_conn_by_id(conn);
    if (c != NULL && c->alive && c->drain_pending) {
        c->drain_pending = 0;
        tag = c->drain_tag;
        ok = 1;
    }
    pthread_mutex_unlock(&S.mu);
    if (ok)
        srv_ack_drain(c, tag);
    return ok;
}

static int fd_count(void)
{
    DIR *d = opendir("/proc/self/fd");
    struct dirent *e;
    int n = 0;

    while (d != NULL && (e = readdir(d)) != NULL)
        if (e->d_name[0] != '.')
            n++;
    if (d != NULL)
        closedir(d);
    return n - 1;                                     /* the DIR's own descriptor */
}
