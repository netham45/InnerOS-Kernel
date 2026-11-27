/*
 * pa_client.c - a libpulse-style PulseAudio native-protocol CLIENT written from the wire (no libpulse): the native control of the virtio-snd gates and the tool
 * that records what a REAL PulseAudio server answers, byte for byte, so that fixtures/pa_peer.c can be compared with it.  Portable POSIX (FreeBSD 11.0/11.4/14.4,
 * Linux); `cc -O2 -Wall -Wextra -o pa_client pa_client.c`.
 *
 *   pa_client SOCKET MODE [args] [--trace FILE] [--version N] [--name NAME] [--tlength-ms N] [--minreq-ms N] [--prebuf-ms N] [--maxlength-ms N] [--nformats 0|1]
 *                                [--chunk BYTES] [--timeout-ms N]
 * One JSON line per run: {"fixture":"pa_client","mode":...,"ok":true|false,...}; exit status 0 iff ok.  --trace appends one line per frame: "> hex" (sent) or
 * "< hex" (received), the descriptor and the payload, so that two servers can be diffed.
 *
 *   handshake                 AUTH (version 35, no SHM/memfd flags, a zero cookie) + SET_CLIENT_NAME(proplist) + GET_SERVER_INFO + LOOKUP_SINK
 *   selftest                  handshake, a 2 s 997 Hz S16LE 48 kHz stereo tone through CREATE_PLAYBACK_STREAM / memblocks paced by REQUEST / DRAIN / DELETE
 *   play SECONDS              the same for SECONDS of tone (only the first 2 s are the oracle; the tone repeats its phase continuously)
 *   events SECONDS            play, and count every server-initiated event (STARTED, UNDERFLOW, OVERFLOW, KILLED, SUSPENDED, MOVED, BUFFER_ATTR_CHANGED)
 *   underflow                 write 200 ms, stop: UNDERFLOW(offset = bytes written) must follow; then write more: STARTED must follow
 *   many N                    N times on one connection: create, one block, drain, delete
 *   conns N                   N connections, each with a stream that is simply abandoned (the peer must reap them)
 *   lost KIND PID             KIND = idle|stream|start|drain: set the situation up, kill -9 PID, record how the loss is seen (EOF/ECONNRESET), ok iff within 3 s
 *   stall                     write as fast as the socket takes it into a peer that stops reading: counts the EAGAINs, ok iff every byte was sent in the end
 *   refused                   AUTH must be answered with ERROR(ACCESS) (peer --refuse-auth)
 *   noreply MS                the AUTH gets no answer within MS ms (peer --no-reply auth)
 *   bad KIND                  KIND = frame|shm|packet|cmd|server-cmd|misaligned|unknown-channel: the peer must drop the connection (misaligned and unknown-channel:
 *                             ignore it), and must serve a new connection afterwards
 *   latency                   a stream and GET_PLAYBACK_LATENCY while playing
 *   bufattr                   a stream and SET_PLAYBACK_STREAM_BUFFER_ATTR, CORK/FLUSH/TRIGGER/PREBUF/UPDATE_SAMPLE_RATE acknowledged
 *   unsupported               a few commands a minimal server does not implement: they must come back as ERROR, never hang
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "pa_proto.h"

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;

#define RXMAX (1u << 20)

struct ev {
    u64 started, underflow, overflow, killed, suspended_true, suspended_false, moved, attr_changed, requests, request_bytes, other;
    s64 underflow_offset;
};

static struct {
    int fd;
    u8 rx[RXMAX + 20];
    size_t rxn;
    FILE *trace;
    u32 version, tag, tlength_ms, minreq_ms, prebuf_ms, maxlength_ms, nformats, chunk, timeout_ms;
    const char *name;
    struct ev ev;
    s64 credit;                                 /* bytes the server asked for and the client has not sent yet */
    u32 stream;                                 /* index of the stream (REQUESTs for it add to the credit) */
    int have_stream;
    char json[8192];
    size_t jn;
    char failed[1024];
    int nfailed;
    u64 sent_pcm, seeks_ok;
} C = { .fd = -1, .version = 35, .tlength_ms = 0, .minreq_ms = 0, .prebuf_ms = 0, .maxlength_ms = 0, .nformats = 1, .chunk = 16384, .timeout_ms = 10000, .name = "pa_client" };

static u64 now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000u + (u64)ts.tv_nsec / 1000000u;
}

static void jraw(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void jraw(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(C.json + C.jn, sizeof(C.json) - C.jn, fmt, ap);
    va_end(ap);
    if (n > 0 && (size_t)n < sizeof(C.json) - C.jn)
        C.jn += (size_t)n;
}

#define JI(k, v) jraw(",\"%s\":%lld", (k), (long long)(v))
#define JS(k, v) jraw(",\"%s\":\"%s\"", (k), (v))

static void chk(int cond, const char *name)
{
    if (cond)
        return;
    C.nfailed++;
    snprintf(C.failed + strlen(C.failed), sizeof(C.failed) - strlen(C.failed), "%s\"%s\"", C.failed[0] ? "," : "", name);
}

static void trace(const char *dir, const u8 *d, size_t n)
{
    size_t i;

    if (C.trace == NULL)
        return;
    fprintf(C.trace, "%s ", dir);
    for (i = 0; i < n; i++)
        fprintf(C.trace, "%02x", d[i]);
    fputc('\n', C.trace);
    fflush(C.trace);
}

/* ---- transport -------------------------------------------------------------------------------------------------------------------------------------------- */

static int connect_to(const char *path)
{
    struct sockaddr_un un;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);

    if (fd < 0)
        return -errno;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    snprintf(un.sun_path, sizeof(un.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&un, sizeof(un)) != 0) {
        int e = errno;

        close(fd);
        return -e;
    }
    return fd;
}

static int send_all_fd(int fd, const void *b, size_t n, int blocking_ms)
{
    const u8 *p = b;

    while (n) {
        ssize_t r = send(fd, p, n, MSG_NOSIGNAL);

        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && blocking_ms > 0) {
            struct pollfd pf = { fd, POLLOUT, 0 };

            if (poll(&pf, 1, blocking_ms) <= 0)
                return -ETIMEDOUT;
            continue;
        }
        if (r <= 0)
            return r == 0 ? -EPIPE : -errno;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static int send_frame(u32 channel, int64_t offset, u32 flags, const void *data, size_t n)
{
    u8 d[20];
    int e;

    pa_put_desc(d, (u32)n, channel, offset, flags);
    if (C.trace != NULL) {
        u8 *all = malloc(20 + n);

        if (all) {
            memcpy(all, d, 20);
            memcpy(all + 20, data, n);
            trace(">", all, 20 + n);
            free(all);
        }
    }
    e = send_all_fd(C.fd, d, 20, C.timeout_ms);
    return e ? e : send_all_fd(C.fd, data, n, C.timeout_ms);
}

static int send_cmd(const struct pa_tsw *t)
{
    return send_frame(PA_INVALID_INDEX, 0, 0, t->d, t->n);
}

/* One frame from the receive buffer into (*channel, *payload, *len); 0 ok, 1 nothing complete, -errno on EOF/errors.  The payload stays valid until the next call. */
static size_t consumed_prev;

static int next_frame(u32 *channel, const u8 **payload, u32 *len, int wait_ms)
{
    u64 deadline = now_ms() + (u64)(wait_ms < 0 ? 0 : wait_ms);

    if (consumed_prev) {
        memmove(C.rx, C.rx + consumed_prev, C.rxn - consumed_prev);
        C.rxn -= consumed_prev;
        consumed_prev = 0;
    }
    for (;;) {
        if (C.rxn >= 20) {
            u32 length = pa_get32(C.rx);

            if (length > RXMAX)
                return -EMSGSIZE;
            if (C.rxn >= 20u + length) {
                *channel = pa_get32(C.rx + 4);
                *payload = C.rx + 20;
                *len = length;
                trace("<", C.rx, 20u + length);
                consumed_prev = 20u + length;
                return 0;
            }
        }
        {
            struct pollfd pf = { C.fd, POLLIN, 0 };
            u64 now = now_ms();
            int left = now >= deadline ? 0 : (int)(deadline - now), r;
            ssize_t got;

            r = poll(&pf, 1, left);
            if (r < 0 && errno == EINTR)
                continue;
            if (r == 0)
                return 1;
            got = recv(C.fd, C.rx + C.rxn, sizeof(C.rx) - C.rxn, 0);
            if (got < 0 && (errno == EAGAIN || errno == EINTR))
                continue;
            if (got == 0)
                return -ECONNRESET - 1000;               /* EOF (distinguished from a reset below) */
            if (got < 0)
                return -errno;
            C.rxn += (size_t)got;
        }
    }
}

#define EOF_CODE (-ECONNRESET - 1000)

static void account_event(const u8 *pkt, u32 n)
{
    struct pa_tsr r;
    u32 cmd, tag, idx, v;
    int b;

    tsr_init(&r, pkt, n);
    if (tsr_u32(&r, &cmd) || tsr_u32(&r, &tag) || tsr_u32(&r, &idx)) {
        C.ev.other++;
        return;
    }
    switch (cmd) {
    case PA_COMMAND_REQUEST:
        if (tsr_u32(&r, &v) == 0) {
            C.ev.requests++;
            C.ev.request_bytes += v;
            if (C.have_stream && idx == C.stream)
                C.credit += v;
        }
        break;
    case PA_COMMAND_STARTED: C.ev.started++; break;
    case PA_COMMAND_UNDERFLOW:
        C.ev.underflow++;
        if (r.i < r.n && r.d[r.i] == PA_TAG_S64) {
            u64 o;

            if (tsr_u64(&r, &o, PA_TAG_S64) == 0)
                C.ev.underflow_offset = (s64)o;
        }
        break;
    case PA_COMMAND_OVERFLOW: C.ev.overflow++; break;
    case PA_COMMAND_PLAYBACK_STREAM_KILLED: C.ev.killed++; break;
    case PA_COMMAND_PLAYBACK_STREAM_SUSPENDED:
        if (tsr_bool(&r, &b) == 0) {
            if (b)
                C.ev.suspended_true++;
            else
                C.ev.suspended_false++;
        }
        break;
    case PA_COMMAND_PLAYBACK_STREAM_MOVED: C.ev.moved++; break;
    case PA_COMMAND_PLAYBACK_BUFFER_ATTR_CHANGED: C.ev.attr_changed++; break;
    default: C.ev.other++; break;
    }
}

/* Waits for the reply to `tag`: 0 = REPLY (the payload after command and tag in *r), >0 = ERROR code, <0 = -errno / EOF_CODE / -ETIMEDOUT */
static u8 replybuf[RXMAX];

static int wait_reply(u32 tag, struct pa_tsr *r, int wait_ms)
{
    u64 deadline = now_ms() + (u64)wait_ms;

    for (;;) {
        u32 channel, len;
        const u8 *p;
        int e = next_frame(&channel, &p, &len, (int)(deadline > now_ms() ? deadline - now_ms() : 0));

        if (e == 1)
            return -ETIMEDOUT;
        if (e < 0)
            return e;
        if (channel != PA_INVALID_INDEX)
            continue;
        {
            struct pa_tsr t;
            u32 cmd, tg;

            tsr_init(&t, p, len);
            if (tsr_u32(&t, &cmd) || tsr_u32(&t, &tg))
                return -EBADMSG;
            if ((cmd == PA_COMMAND_REPLY || cmd == PA_COMMAND_ERROR) && tg == tag) {
                if (cmd == PA_COMMAND_ERROR) {
                    u32 code = 0;

                    tsr_u32(&t, &code);
                    return (int)(code ? code : PA_ERR_UNKNOWN);
                }
                memcpy(replybuf, p, len);
                tsr_init(r, replybuf, len);
                r->i = t.i;
                return 0;
            }
            account_event(p, len);
        }
    }
}

/* A command and its reply. */
static int transact(struct pa_tsw *t, struct pa_tsr *r, int wait_ms)
{
    int e = send_cmd(t);

    if (e)
        return e;
    return wait_reply(C.tag - 1, r, wait_ms);
}

static void begin(struct pa_tsw *t, u32 cmd)
{
    tsw_cmd(t, cmd, C.tag++);
}

/* ---- protocol steps --------------------------------------------------------------------------------------------------------------------------------------- */

static int do_auth(u32 *server_version)
{
    struct pa_tsw t;
    struct pa_tsr r;
    u8 cookie[PA_COOKIE_LENGTH];
    int e;

    memset(cookie, 0, sizeof(cookie));
    begin(&t, PA_COMMAND_AUTH);
    tsw_u32(&t, C.version);
    tsw_arb(&t, cookie, sizeof(cookie));
    e = transact(&t, &r, (int)C.timeout_ms);
    if (e)
        return e;
    if (tsr_u32(&r, server_version) != 0)
        return -EBADMSG;
    return 0;
}

static int do_name(u32 *client_index)
{
    struct pa_tsw t;
    struct pa_tsr r;
    int e;
    char pid[32];

    snprintf(pid, sizeof(pid), "%ld", (long)getpid());
    begin(&t, PA_COMMAND_SET_CLIENT_NAME);
    tsw_pl_begin(&t);
    tsw_pl_str(&t, "application.name", C.name);
    tsw_pl_str(&t, "application.process.id", pid);
    tsw_pl_str(&t, "application.process.binary", "pa_client");
    tsw_pl_end(&t);
    e = transact(&t, &r, (int)C.timeout_ms);
    if (e)
        return e;
    *client_index = 0;
    if (C.version >= 13 && tsr_u32(&r, client_index) != 0)
        return -EBADMSG;
    return 0;
}

static int handshake(u32 *server_version)
{
    u32 ci;
    int e = do_auth(server_version);

    if (e)
        return e;
    return do_name(&ci);
}

struct stream_info {
    u32 index, sink_input, missing, maxlength, tlength, prebuf, minreq, sink_index, rate;
    u8 fmt, channels;
    char sink_name[64];
    int suspended;
    u64 sink_latency_us;
    int have_format_info;
};

/* CREATE_PLAYBACK_STREAM exactly as libpulse (pulse/stream.c create_stream()) sends it for S16LE/48k/stereo */
static int create_stream(struct stream_info *si, int corked)
{
    struct pa_tsw t;
    struct pa_tsr r;
    static const u8 map[2] = { 1, 2 };
    u32 maxlength = C.maxlength_ms ? (u32)pa_usec_to_bytes(C.maxlength_ms * PA_USEC_PER_MSEC, PA_SAMPLE_S16LE, 2, 48000) : 0xFFFFFFFFu;
    u32 tlength = C.tlength_ms ? (u32)pa_usec_to_bytes(C.tlength_ms * PA_USEC_PER_MSEC, PA_SAMPLE_S16LE, 2, 48000) : 0xFFFFFFFFu;
    u32 minreq = C.minreq_ms ? (u32)pa_usec_to_bytes(C.minreq_ms * PA_USEC_PER_MSEC, PA_SAMPLE_S16LE, 2, 48000) : 0xFFFFFFFFu;
    u32 prebuf = C.prebuf_ms ? (u32)pa_usec_to_bytes(C.prebuf_ms * PA_USEC_PER_MSEC, PA_SAMPLE_S16LE, 2, 48000) : 0xFFFFFFFFu;
    int e;

    begin(&t, PA_COMMAND_CREATE_PLAYBACK_STREAM);
    if (C.version < 13)
        tsw_str(&t, "tone");
    tsw_ss(&t, PA_SAMPLE_S16LE, 2, 48000);
    tsw_cmap(&t, map, 2);
    tsw_u32(&t, PA_INVALID_INDEX);
    tsw_str(&t, NULL);
    tsw_u32(&t, maxlength);
    tsw_bool(&t, corked);
    tsw_u32(&t, tlength);
    tsw_u32(&t, prebuf);
    tsw_u32(&t, minreq);
    tsw_u32(&t, 0);
    tsw_cvol(&t, 2, PA_VOLUME_NORM);
    if (C.version >= 12) {
        tsw_bool(&t, 0); tsw_bool(&t, 0); tsw_bool(&t, 0); tsw_bool(&t, 0); tsw_bool(&t, 0); tsw_bool(&t, 0); tsw_bool(&t, 0);
    }
    if (C.version >= 13) {
        tsw_bool(&t, 0);                         /* muted */
        tsw_bool(&t, 0);                         /* adjust latency */
        tsw_pl_begin(&t);
        tsw_pl_str(&t, "media.name", "pa_client tone");
        tsw_pl_str(&t, "media.role", "music");
        tsw_pl_end(&t);
    }
    if (C.version >= 14) {
        tsw_bool(&t, 1);                         /* volume_set */
        tsw_bool(&t, 0);                         /* early requests */
    }
    if (C.version >= 15) {
        tsw_bool(&t, 0); tsw_bool(&t, 0); tsw_bool(&t, 0);
    }
    if (C.version >= 17)
        tsw_bool(&t, 0);
    if (C.version >= 18)
        tsw_bool(&t, 0);
    if (C.version >= 21) {
        tsw_u8(&t, (u8)C.nformats);
        if (C.nformats) {
            tsw_tag(&t, PA_TAG_FORMAT_INFO);
            tsw_u8(&t, PA_ENCODING_PCM);
            tsw_pl_begin(&t);
            tsw_pl_str(&t, "format.sample_format", "\"s16le\"");
            tsw_pl_str(&t, "format.rate", "48000");
            tsw_pl_str(&t, "format.channels", "2");
            tsw_pl_str(&t, "format.channel_map", "\"front-left,front-right\"");
            tsw_pl_end(&t);
        }
    }
    memset(si, 0, sizeof(*si));
    e = transact(&t, &r, (int)C.timeout_ms);
    if (e)
        return e;
    if (tsr_u32(&r, &si->index) || tsr_u32(&r, &si->sink_input) || tsr_u32(&r, &si->missing))
        return -EBADMSG;
    if (C.version >= 9 && (tsr_u32(&r, &si->maxlength) || tsr_u32(&r, &si->tlength) || tsr_u32(&r, &si->prebuf) || tsr_u32(&r, &si->minreq)))
        return -EBADMSG;
    if (C.version >= 12) {
        u8 map2[PA_CHANNELS_MAX], mch;
        const char *sn;
        int susp;

        if (tsr_ss(&r, &si->fmt, &si->channels, &si->rate) || tsr_cmap(&r, map2, &mch) || tsr_u32(&r, &si->sink_index) || tsr_str(&r, &sn) || tsr_bool(&r, &susp))
            return -EBADMSG;
        snprintf(si->sink_name, sizeof(si->sink_name), "%s", sn ? sn : "");
        si->suspended = susp;
    }
    if (C.version >= 13) {
        u64 lat;

        if (tsr_u64(&r, &lat, PA_TAG_USEC))
            return -EBADMSG;
        si->sink_latency_us = lat;
    }
    if (C.version >= 21) {
        u8 enc;

        if (tsr_format_info(&r, &enc, NULL, NULL))
            return -EBADMSG;
        si->have_format_info = 1;
    }
    if (!tsr_eof(&r))
        return -EBADMSG;
    C.stream = si->index;
    C.have_stream = 1;
    C.credit = (s64)si->missing;
    return 0;
}

static int delete_stream(u32 index)
{
    struct pa_tsw t;
    struct pa_tsr r;

    begin(&t, PA_COMMAND_DELETE_PLAYBACK_STREAM);
    tsw_u32(&t, index);
    C.have_stream = 0;
    return transact(&t, &r, (int)C.timeout_ms);
}

static int drain_stream(u32 index, int wait_ms)
{
    struct pa_tsw t;
    struct pa_tsr r;

    begin(&t, PA_COMMAND_DRAIN_PLAYBACK_STREAM);
    tsw_u32(&t, index);
    return transact(&t, &r, wait_ms);
}

/* Sends up to `bytes` of PCM (tone frames from `frame0`, S16LE stereo) as memblocks, bounded by the credit; returns the bytes sent or -errno */
static s64 send_pcm(u32 index, u64 frame0, u64 bytes)
{
    u64 sent = 0;
    static u8 buf[1 << 20];

    while (sent < bytes && C.credit > 0) {
        u64 n = bytes - sent;

        if (n > (u64)C.credit)
            n = (u64)C.credit;
        if (n > C.chunk)
            n = C.chunk;
        if (n > sizeof(buf))
            n = sizeof(buf);
        n -= n % 4;
        if (n == 0)
            break;
        pa_tone_fill(buf, frame0 + sent / 4, n / 4);
        {
            int e = send_frame(index, 0, 0, buf, n);

            if (e)
                return e;
        }
        sent += n;
        C.credit -= (s64)n;
        C.sent_pcm += n;
    }
    return (s64)sent;
}

/* Plays `frames` of tone with the credit flow control; returns 0 or -errno.  *ms_total is the wall time. */
static int play_tone(u32 index, u64 frames, u64 *wall_ms)
{
    u64 t0 = now_ms(), total = frames * 4, sent = 0, last_progress = now_ms();

    while (sent < total) {
        s64 n = send_pcm(index, 0 + sent / 4, total - sent);
        u32 channel, len;
        const u8 *p;
        int e;

        if (n < 0)
            return (int)n;
        if (n > 0) {
            sent += (u64)n;
            last_progress = now_ms();
        }
        if (sent >= total)
            break;
        e = next_frame(&channel, &p, &len, 200);
        if (e == 1) {
            if (now_ms() - last_progress > C.timeout_ms)
                return -ETIMEDOUT;
            continue;
        }
        if (e < 0)
            return e;
        if (channel == PA_INVALID_INDEX)
            account_event(p, len);
    }
    if (wall_ms != NULL)
        *wall_ms = now_ms() - t0;
    return 0;
}

static const char *errname(int e)
{
    static char buf[48];

    if (e == EOF_CODE)
        return "EOF";
    if (e > 0 && e < (int)PA_ERR_MAX) {
        snprintf(buf, sizeof(buf), "PA_ERR_%d", e);
        return buf;
    }
    snprintf(buf, sizeof(buf), "%s", strerror(-e));
    return buf;
}

static void jstream(const struct stream_info *si)
{
    JI("stream", si->index);
    JI("sink_input", si->sink_input);
    JI("initial_missing", si->missing);
    JI("maxlength", si->maxlength);
    JI("tlength", si->tlength);
    JI("prebuf", si->prebuf);
    JI("minreq", si->minreq);
    JI("sink_index", si->sink_index);
    JS("sink_name", si->sink_name);
    JI("sink_latency_us", si->sink_latency_us);
    JI("format", si->fmt);
    JI("channels", si->channels);
    JI("rate", si->rate);
    JI("suspended", si->suspended);
    JI("reply_has_format_info", si->have_format_info);
}

static void jevents(void)
{
    JI("ev_started", C.ev.started);
    JI("ev_underflow", C.ev.underflow);
    JI("ev_overflow", C.ev.overflow);
    JI("ev_killed", C.ev.killed);
    JI("ev_suspended_true", C.ev.suspended_true);
    JI("ev_suspended_false", C.ev.suspended_false);
    JI("ev_moved", C.ev.moved);
    JI("ev_attr_changed", C.ev.attr_changed);
    JI("ev_requests", C.ev.requests);
    JI("ev_request_bytes", C.ev.request_bytes);
    JI("ev_other", C.ev.other);
}

static int open_session(const char *path, struct stream_info *si, int corked)
{
    u32 sv;
    int e;

    C.fd = connect_to(path);
    chk(C.fd >= 0, "connect");
    if (C.fd < 0) {
        JI("connect_errno", -C.fd);
        return C.fd;
    }
    fcntl(C.fd, F_SETFL, fcntl(C.fd, F_GETFL, 0) | O_NONBLOCK);
    e = handshake(&sv);
    JI("server_version", sv);
    if (e) {
        JS("handshake_error", errname(e));
        chk(0, "handshake");
        return e;
    }
    if (si == NULL)
        return 0;
    e = create_stream(si, corked);
    if (e) {
        JS("create_error", errname(e));
        chk(0, "create-stream");
        return e;
    }
    return 0;
}

/* ---- modes ------------------------------------------------------------------------------------------------------------------------------------------------ */

static void mode_handshake(const char *path)
{
    struct pa_tsw t;
    struct pa_tsr r;
    u32 sv;
    int e;

    C.fd = connect_to(path);
    chk(C.fd >= 0, "connect");
    if (C.fd < 0)
        return;
    fcntl(C.fd, F_SETFL, fcntl(C.fd, F_GETFL, 0) | O_NONBLOCK);
    e = handshake(&sv);
    chk(e == 0, "handshake");
    JI("server_version", sv);
    chk((sv & PA_PROTOCOL_VERSION_MASK) >= 13, "server-version");
    JI("server_flags", sv >> 16);
    begin(&t, PA_COMMAND_GET_SERVER_INFO);
    e = transact(&t, &r, (int)C.timeout_ms);
    chk(e == 0, "server-info");
    if (e == 0) {
        const char *name, *version, *user, *host, *dsink, *dsrc;
        u8 f, ch;
        u32 rate, cookie;

        if (tsr_str(&r, &name) == 0 && tsr_str(&r, &version) == 0 && tsr_str(&r, &user) == 0 && tsr_str(&r, &host) == 0 && tsr_ss(&r, &f, &ch, &rate) == 0 &&
            tsr_str(&r, &dsink) == 0 && tsr_str(&r, &dsrc) == 0 && tsr_u32(&r, &cookie) == 0) {
            JS("server_name", name ? name : "");
            JS("server_pkg_version", version ? version : "");
            JS("default_sink", dsink ? dsink : "");
            JS("default_source", dsrc ? dsrc : "");
            JI("default_rate", rate);
            JI("default_channels", ch);
        } else
            chk(0, "server-info-parse");
    }
    begin(&t, PA_COMMAND_LOOKUP_SINK);
    tsw_str(&t, "@DEFAULT_SINK@");
    e = transact(&t, &r, (int)C.timeout_ms);
    JI("lookup_default_sink", e == 0 ? 1 : 0);
    begin(&t, PA_COMMAND_STAT);
    e = transact(&t, &r, (int)C.timeout_ms);
    chk(e == 0, "stat");
}

static void mode_play(const char *path, double seconds, int events_only_count)
{
    struct stream_info si;
    u64 frames = (u64)(seconds * 48000.0 + 0.5), wall = 0, t0;
    int e = open_session(path, &si, 0);
    u64 qdrain;

    (void)events_only_count;
    if (e)
        return;
    jstream(&si);
    chk(si.maxlength > 0 && si.tlength > 0 && si.minreq > 0, "buffer-attrs");
    chk(si.channels == 2 && si.rate == 48000 && si.fmt == PA_SAMPLE_S16LE, "sample-spec-echo");
    t0 = now_ms();
    e = play_tone(si.index, frames, &wall);
    if (e) {
        JS("play_error", errname(e));
        chk(0, "play");
        return;
    }
    JI("write_ms", wall);
    qdrain = now_ms();
    e = drain_stream(si.index, 30000);
    JI("drain_ms", now_ms() - qdrain);
    if (e) {
        JS("drain_error", errname(e));
        chk(0, "drain");
    }
    JI("play_total_ms", now_ms() - t0);
    JI("bytes_sent", C.sent_pcm);
    e = delete_stream(si.index);
    chk(e == 0, "delete");
    jevents();
    chk(C.ev.requests >= 1, "requests-seen");
}

static void mode_underflow(const char *path)
{
    struct stream_info si;
    u64 bytes = 48000 * 4 / 5, t0, sent = 0;           /* 200 ms */
    int e;
    u64 deadline;

    if (!C.tlength_ms)
        C.tlength_ms = 400;
    if (!C.minreq_ms)
        C.minreq_ms = 20;
    if (!C.prebuf_ms)
        C.prebuf_ms = 20;
    e = open_session(path, &si, 0);

    if (e)
        return;
    jstream(&si);
    while (sent < bytes) {                              /* below tlength: the whole 200 ms are requested at once on a stock server */
        s64 n = send_pcm(si.index, sent / 4, bytes - sent);
        u32 channel, len;
        const u8 *p;

        if (n < 0) {
            chk(0, "send");
            return;
        }
        sent += (u64)n;
        if (sent < bytes && next_frame(&channel, &p, &len, 100) == 0 && channel == PA_INVALID_INDEX)
            account_event(p, len);
    }
    t0 = now_ms();
    deadline = t0 + 3000;
    while (now_ms() < deadline && C.ev.underflow == 0) {
        u32 channel, len;
        const u8 *p;

        if (next_frame(&channel, &p, &len, 50) == 0 && channel == PA_INVALID_INDEX)
            account_event(p, len);
    }
    JI("underflow_after_ms", now_ms() - t0);
    JI("underflow_offset", C.ev.underflow_offset);
    JI("bytes_written", sent);
    chk(C.ev.underflow >= 1, "underflow-seen");
    chk(C.ev.underflow_offset == (s64)sent, "underflow-offset");
    chk(C.ev.started >= 1, "started-before-underflow");
    {
        u64 started_before = C.ev.started, more = 0;

        C.credit += 192000;                              /* more data after the underrun: prebuffering, then STARTED again */
        while (more < 48000 * 4 / 2) {
            s64 n = send_pcm(si.index, (sent + more) / 4, 48000 * 4 / 2 - more);

            if (n < 0) {
                chk(0, "send-after");
                return;
            }
            more += (u64)n;
            if (more < 48000 * 4 / 2) {
                u32 channel, len;
                const u8 *p;

                if (next_frame(&channel, &p, &len, 100) == 0 && channel == PA_INVALID_INDEX)
                    account_event(p, len);
            }
        }
        deadline = now_ms() + 3000;
        while (now_ms() < deadline && C.ev.started == started_before) {
            u32 channel, len;
            const u8 *p;

            if (next_frame(&channel, &p, &len, 50) == 0 && channel == PA_INVALID_INDEX)
                account_event(p, len);
        }
        chk(C.ev.started > started_before, "started-after-refill");
    }
    e = delete_stream(si.index);
    chk(e == 0, "delete");
    jevents();
}

static void mode_many(const char *path, int n)
{
    int i, bad = 0;
    struct stream_info si;
    u64 t0 = now_ms();
    u32 sv;
    int e;

    C.fd = connect_to(path);
    chk(C.fd >= 0, "connect");
    if (C.fd < 0)
        return;
    fcntl(C.fd, F_SETFL, fcntl(C.fd, F_GETFL, 0) | O_NONBLOCK);
    e = handshake(&sv);
    chk(e == 0, "handshake");
    if (e)
        return;
    for (i = 0; i < n; i++) {
        e = create_stream(&si, 0);
        if (e) {
            bad++;
            break;
        }
        if (send_pcm(si.index, 0, 4800 * 4) < 0)
            bad++;
        e = drain_stream(si.index, 10000);
        if (e) {
            bad++;
            break;
        }
        e = delete_stream(si.index);
        if (e) {
            bad++;
            break;
        }
    }
    JI("streams", i);
    JI("failed_streams", bad);
    JI("elapsed_ms", now_ms() - t0);
    chk(bad == 0 && i == n, "many-streams");
}

static void mode_conns(const char *path, int n)
{
    int i, bad = 0, *fds = calloc((size_t)n, sizeof(int));
    struct stream_info si;

    for (i = 0; i < n; i++) {
        if (open_session(path, &si, 0) != 0)
            bad++;
        send_pcm(si.index, 0, 3200 * 4);
        fds[i] = C.fd;
        C.fd = -1;
        C.rxn = 0;
        consumed_prev = 0;
        C.credit = 0;
    }
    JI("connections", n);
    JI("failed_connections", bad);
    for (i = 0; i < n; i++)
        if (fds[i] >= 0)
            close(fds[i]);
    free(fds);
    chk(bad == 0, "conns");
}

static void mode_lost(const char *path, const char *kind, long pid)
{
    struct stream_info si;
    int e, stream = strcmp(kind, "idle") != 0;
    u64 t0;
    u32 channel, len;
    const u8 *p;
    int how = 0;
    struct pa_tsw t;

    e = open_session(path, stream ? &si : NULL, 0);
    if (e)
        return;
    if (!strcmp(kind, "stream") || !strcmp(kind, "drain")) {
        send_pcm(si.index, 0, 20000);
        if (!strcmp(kind, "drain")) {
            begin(&t, PA_COMMAND_DRAIN_PLAYBACK_STREAM);
            tsw_u32(&t, si.index);
            send_cmd(&t);
        }
    }
    if (!strcmp(kind, "start")) {                        /* the loss races a CREATE whose reply is not read */
        struct stream_info s2;

        begin(&t, PA_COMMAND_DRAIN_PLAYBACK_STREAM);
        tsw_u32(&t, si.index);
        send_cmd(&t);
        (void)s2;
    }
    JI("killed_pid", pid);
    t0 = now_ms();
    kill((pid_t)pid, SIGKILL);
    for (;;) {
        e = next_frame(&channel, &p, &len, 100);
        if (e == 0) {
            if (channel == PA_INVALID_INDEX) {
                struct pa_tsr r;
                u32 cmd, tag;

                tsr_init(&r, p, len);
                if (tsr_u32(&r, &cmd) == 0 && tsr_u32(&r, &tag) == 0 && cmd == PA_COMMAND_REPLY && !strcmp(kind, "drain"))
                    JI("drain_acked_before_loss", 1);
                account_event(p, len);
            }
            continue;
        }
        if (e == EOF_CODE) {
            how = 1;
            break;
        }
        if (e < 0) {
            how = 2;
            JS("recv_errno", strerror(-e));
            break;
        }
        if (now_ms() - t0 > 5000)
            break;
    }
    JI("detected_ms", now_ms() - t0);
    JS("detected_as", how == 1 ? "eof" : how == 2 ? "error" : "timeout");
    chk(how != 0 && now_ms() - t0 < 3000, "loss-detected");
    /* and a send must fail instead of hanging */
    if (how) {
        u8 b[4] = { 0, 0, 0, 0 };
        u64 t1 = now_ms();
        int se = send_all_fd(C.fd, b, 4, 2000), se2 = send_all_fd(C.fd, b, 4, 2000);

        JI("send_errno", se ? -se : 0);
        JI("send2_errno", se2 ? -se2 : 0);
        chk(now_ms() - t1 < 3000, "send-after-loss-bounded");
    }
}

static void mode_stall(const char *path)
{
    struct stream_info si;
    u64 sent = 0, total = 6u << 20, t0 = now_ms(), eagains = 0;
    static u8 buf[65536];
    int e = open_session(path, &si, 0);

    if (e)
        return;
    memset(buf, 0, sizeof(buf));
    while (sent < total && now_ms() - t0 < 60000) {
        u32 channel, len;
        const u8 *p;
        u8 d[20];
        ssize_t r;

        while (next_frame(&channel, &p, &len, 0) == 0)
            if (channel == PA_INVALID_INDEX)
                account_event(p, len);
        pa_put_desc(d, sizeof(buf), si.index, 0, 0);
        r = send(C.fd, d, 20, MSG_NOSIGNAL);
        if (r < 20) {
            struct pollfd pf = { C.fd, POLLOUT, 0 };

            eagains++;
            if (r > 0) {                                /* a partial descriptor: finish it */
                if (send_all_fd(C.fd, d + r, (size_t)(20 - r), 10000))
                    break;
            } else {
                poll(&pf, 1, 100);
                continue;
            }
        }
        {
            size_t off = 0;

            while (off < sizeof(buf)) {
                r = send(C.fd, buf + off, sizeof(buf) - off, MSG_NOSIGNAL);
                if (r > 0)
                    off += (size_t)r;
                else if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    struct pollfd pf = { C.fd, POLLOUT, 0 };

                    eagains++;
                    poll(&pf, 1, 100);
                } else if (r < 0 && errno == EINTR)
                    continue;
                else
                    break;
            }
            if (off < sizeof(buf))
                break;
            sent += sizeof(buf);
        }
    }
    JI("sent", sent);
    JI("eagains", eagains);
    JI("elapsed_ms", now_ms() - t0);
    chk(sent >= total, "all-sent");
    chk(eagains > 0, "backpressure-seen");
    jevents();
}

static void mode_refused(const char *path)
{
    u32 sv = 0;
    int e;

    C.fd = connect_to(path);
    chk(C.fd >= 0, "connect");
    if (C.fd < 0)
        return;
    fcntl(C.fd, F_SETFL, fcntl(C.fd, F_GETFL, 0) | O_NONBLOCK);
    e = do_auth(&sv);
    JI("auth_result", e);
    chk(e == (int)PA_ERR_ACCESS, "auth-refused-with-ACCESS");
}

static void mode_noreply(const char *path, int ms)
{
    u32 sv = 0;
    int e;
    u64 t0 = now_ms();

    C.fd = connect_to(path);
    chk(C.fd >= 0, "connect");
    if (C.fd < 0)
        return;
    fcntl(C.fd, F_SETFL, fcntl(C.fd, F_GETFL, 0) | O_NONBLOCK);
    C.timeout_ms = (u32)ms;
    e = do_auth(&sv);
    JI("elapsed_ms", now_ms() - t0);
    chk(e == -ETIMEDOUT, "no-reply-timeout");
}

static void mode_bad(const char *path, const char *kind)
{
    struct pa_tsw t;
    u8 d[64];
    u32 sv;
    int e, ignore = !strcmp(kind, "misaligned") || !strcmp(kind, "unknown-channel"), dropped = 0;
    struct stream_info si;
    u64 t0;

    if (!strcmp(kind, "misaligned") || !strcmp(kind, "unknown-channel")) {
        e = open_session(path, &si, 0);
        if (e)
            return;
        memset(d, 0, sizeof(d));
        send_frame(!strcmp(kind, "misaligned") ? si.index : 4242, 0, 0, d, !strcmp(kind, "misaligned") ? 3 : 8);
    } else {
        C.fd = connect_to(path);
        chk(C.fd >= 0, "connect");
        if (C.fd < 0)
            return;
        fcntl(C.fd, F_SETFL, fcntl(C.fd, F_GETFL, 0) | O_NONBLOCK);
        e = handshake(&sv);
        chk(e == 0, "handshake");
        if (e)
            return;
        if (!strcmp(kind, "frame")) {
            pa_put_desc(d, 0x7fffffffu, PA_INVALID_INDEX, 0, 0);
            send_all_fd(C.fd, d, 20, 1000);
        } else if (!strcmp(kind, "shm")) {
            pa_put_desc(d, 16, PA_INVALID_INDEX, 0, 0x80000000u);
            memset(d + 20, 0, 16);
            send_all_fd(C.fd, d, 36, 1000);
        } else if (!strcmp(kind, "packet")) {
            tsw_cmd(&t, PA_COMMAND_DELETE_PLAYBACK_STREAM, C.tag++);
            tsw_raw(&t, "\x01\x02\x03", 3);
            send_cmd(&t);
        } else if (!strcmp(kind, "cmd")) {
            tsw_cmd(&t, 4000, C.tag++);
            send_cmd(&t);
        } else if (!strcmp(kind, "server-cmd")) {
            tsw_cmd(&t, PA_COMMAND_REQUEST, C.tag++);
            tsw_u32(&t, 0);
            tsw_u32(&t, 100);
            send_cmd(&t);
        } else {
            chk(0, "kind");
            return;
        }
    }
    t0 = now_ms();
    for (;;) {
        u32 channel, len;
        const u8 *p;

        e = next_frame(&channel, &p, &len, 100);
        if (e == EOF_CODE || (e < 0 && e != 1)) {
            dropped = 1;
            break;
        }
        if (now_ms() - t0 > 1500)
            break;
    }
    JI("dropped", dropped);
    chk(dropped == !ignore, ignore ? "tolerated" : "dropped");
    close(C.fd);
    C.fd = -1;
    C.rxn = 0;
    consumed_prev = 0;
    /* the peer must serve a new connection */
    e = open_session(path, NULL, 0);
    chk(e == 0, "still-serving");
}

static void mode_latency(const char *path)
{
    struct stream_info si;
    struct pa_tsw t;
    struct pa_tsr r;
    int e = open_session(path, &si, 0);
    u64 t0;

    if (e)
        return;
    t0 = now_ms();
    while (now_ms() - t0 < 600) {
        u32 channel, len;
        const u8 *p;

        send_pcm(si.index, 0, 3840 * 4);
        if (next_frame(&channel, &p, &len, 20) == 0 && channel == PA_INVALID_INDEX)
            account_event(p, len);
    }
    begin(&t, PA_COMMAND_GET_PLAYBACK_LATENCY);
    tsw_u32(&t, si.index);
    tsw_timeval(&t, 1, 2);
    e = transact(&t, &r, (int)C.timeout_ms);
    chk(e == 0, "latency-reply");
    if (e == 0) {
        u64 sink, source, wi, ri, uf = 0, pf = 0;
        int playing;
        u32 s1, u1, s2, u2;

        if (tsr_u64(&r, &sink, PA_TAG_USEC) || tsr_u64(&r, &source, PA_TAG_USEC) || tsr_bool(&r, &playing) || tsr_timeval(&r, &s1, &u1) || tsr_timeval(&r, &s2, &u2) ||
            tsr_u64(&r, &wi, PA_TAG_S64) || tsr_u64(&r, &ri, PA_TAG_S64) || (C.version >= 13 && (tsr_u64(&r, &uf, PA_TAG_U64) || tsr_u64(&r, &pf, PA_TAG_U64))) || !tsr_eof(&r)) {
            chk(0, "latency-parse");
        } else {
            JI("sink_usec", sink);
            JI("playing", playing);
            JI("echoed_sec", s1);
            JI("write_index", (s64)wi);
            JI("read_index", (s64)ri);
            JI("playing_for", pf);
            chk(s1 == 1 && u1 == 2, "timeval-echo");
            chk(wi >= ri, "indexes");
        }
    }
    delete_stream(si.index);
}

static void ack_check(const char *what, struct pa_tsw *t)
{
    struct pa_tsr r;
    int e = transact(t, &r, (int)C.timeout_ms);

    chk(e == 0, what);
    if (e)
        JS(what, errname(e));
}

static void mode_bufattr(const char *path)
{
    struct stream_info si;
    struct pa_tsw t;
    struct pa_tsr r;
    int e = open_session(path, &si, 1);          /* created corked */

    if (e)
        return;
    jstream(&si);
    begin(&t, PA_COMMAND_SET_PLAYBACK_STREAM_BUFFER_ATTR);
    tsw_u32(&t, si.index);
    tsw_u32(&t, 0xFFFFFFFFu);
    tsw_u32(&t, (u32)pa_usec_to_bytes(100 * PA_USEC_PER_MSEC, PA_SAMPLE_S16LE, 2, 48000));
    tsw_u32(&t, 0xFFFFFFFFu);
    tsw_u32(&t, (u32)pa_usec_to_bytes(20 * PA_USEC_PER_MSEC, PA_SAMPLE_S16LE, 2, 48000));
    tsw_bool(&t, 0);
    tsw_bool(&t, 0);
    e = transact(&t, &r, (int)C.timeout_ms);
    chk(e == 0, "set-buffer-attr");
    if (e == 0) {
        u32 a, b, c, d;
        u64 lat = 0;

        if (tsr_u32(&r, &a) || tsr_u32(&r, &b) || tsr_u32(&r, &c) || tsr_u32(&r, &d) || tsr_u64(&r, &lat, PA_TAG_USEC) || !tsr_eof(&r))
            chk(0, "buffer-attr-parse");
        else {
            JI("new_maxlength", a);
            JI("new_tlength", b);
            JI("new_prebuf", c);
            JI("new_minreq", d);
            chk(b >= (u32)pa_usec_to_bytes(100 * PA_USEC_PER_MSEC, PA_SAMPLE_S16LE, 2, 48000), "tlength-granted");
        }
    }
    begin(&t, PA_COMMAND_CORK_PLAYBACK_STREAM);
    tsw_u32(&t, si.index);
    tsw_bool(&t, 0);
    ack_check("uncork", &t);
    begin(&t, PA_COMMAND_CORK_PLAYBACK_STREAM);
    tsw_u32(&t, si.index);
    tsw_bool(&t, 1);
    ack_check("cork", &t);
    begin(&t, PA_COMMAND_FLUSH_PLAYBACK_STREAM);
    tsw_u32(&t, si.index);
    ack_check("flush", &t);
    begin(&t, PA_COMMAND_TRIGGER_PLAYBACK_STREAM);
    tsw_u32(&t, si.index);
    ack_check("trigger", &t);
    begin(&t, PA_COMMAND_PREBUF_PLAYBACK_STREAM);
    tsw_u32(&t, si.index);
    ack_check("prebuf", &t);
    begin(&t, PA_COMMAND_UPDATE_PLAYBACK_STREAM_SAMPLE_RATE);
    tsw_u32(&t, si.index);
    tsw_u32(&t, 48000);
    ack_check("update-rate", &t);
    begin(&t, PA_COMMAND_CORK_PLAYBACK_STREAM);                 /* an unknown stream is NOENTITY */
    tsw_u32(&t, si.index + 77);
    tsw_bool(&t, 0);
    e = transact(&t, &r, (int)C.timeout_ms);
    JI("cork_unknown_stream", e);
    chk(e == (int)PA_ERR_NOENTITY, "unknown-stream-noentity");
    e = delete_stream(si.index);
    chk(e == 0, "delete");
    e = delete_stream(si.index);                                /* a second delete: NOENTITY */
    JI("delete_twice", e);
    chk(e == (int)PA_ERR_NOENTITY, "delete-twice-noentity");
}

static void mode_unsupported(const char *path)
{
    struct pa_tsw t;
    struct pa_tsr r;
    int e;
    u32 sv;

    C.fd = connect_to(path);
    chk(C.fd >= 0, "connect");
    if (C.fd < 0)
        return;
    fcntl(C.fd, F_SETFL, fcntl(C.fd, F_GETFL, 0) | O_NONBLOCK);
    e = handshake(&sv);
    chk(e == 0, "handshake");
    begin(&t, PA_COMMAND_GET_SINK_INFO_LIST);
    e = transact(&t, &r, 3000);
    JI("get_sink_info_list", e);
    chk(e != -ETIMEDOUT && e != EOF_CODE, "sink-info-list-answered");
    begin(&t, PA_COMMAND_GET_CLIENT_INFO_LIST);
    e = transact(&t, &r, 3000);
    JI("get_client_info_list", e);
    chk(e != -ETIMEDOUT && e != EOF_CODE, "client-info-list-answered");
    begin(&t, PA_COMMAND_SUBSCRIBE);
    tsw_u32(&t, 0x2);
    e = transact(&t, &r, 3000);
    JI("subscribe", e);
    chk(e == 0, "subscribe-acked");
}

static void usage(void)
{
    fprintf(stderr, "usage: pa_client SOCKET {handshake|selftest|play S|events S|underflow|many N|conns N|lost KIND PID|stall|refused|noreply MS|bad KIND|latency|bufattr|unsupported} [options]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    const char *path, *mode, *pos[4];
    int a, npos = 0, ok;
    double seconds = 2.0;

    if (argc < 3)
        usage();
    path = argv[1];
    mode = argv[2];
    for (a = 3; a < argc; a++) {
        const char *o = argv[a];

        if (a + 1 < argc && !strcmp(o, "--trace")) {
            C.trace = fopen(argv[++a], "a");
        } else if (a + 1 < argc && !strcmp(o, "--version")) {
            C.version = (u32)strtoul(argv[++a], NULL, 0);
        } else if (a + 1 < argc && !strcmp(o, "--name")) {
            C.name = argv[++a];
        } else if (a + 1 < argc && !strcmp(o, "--tlength-ms")) {
            C.tlength_ms = (u32)strtoul(argv[++a], NULL, 0);
        } else if (a + 1 < argc && !strcmp(o, "--minreq-ms")) {
            C.minreq_ms = (u32)strtoul(argv[++a], NULL, 0);
        } else if (a + 1 < argc && !strcmp(o, "--prebuf-ms")) {
            C.prebuf_ms = (u32)strtoul(argv[++a], NULL, 0);
        } else if (a + 1 < argc && !strcmp(o, "--maxlength-ms")) {
            C.maxlength_ms = (u32)strtoul(argv[++a], NULL, 0);
        } else if (a + 1 < argc && !strcmp(o, "--nformats")) {
            C.nformats = (u32)strtoul(argv[++a], NULL, 0);
        } else if (a + 1 < argc && !strcmp(o, "--chunk")) {
            C.chunk = (u32)strtoul(argv[++a], NULL, 0);
        } else if (a + 1 < argc && !strcmp(o, "--timeout-ms")) {
            C.timeout_ms = (u32)strtoul(argv[++a], NULL, 0);
        } else if (o[0] == '-' && o[1] == '-') {
            usage();
        } else if (npos < 4) {
            pos[npos++] = o;
        }
    }
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);
    jraw("{\"fixture\":\"pa_client\",\"mode\":\"%s\"", mode);
    if (!strcmp(mode, "handshake"))
        mode_handshake(path);
    else if (!strcmp(mode, "selftest"))
        mode_play(path, 2.0, 0);
    else if (!strcmp(mode, "play") && npos >= 1) {
        seconds = atof(pos[0]);
        mode_play(path, seconds, 0);
    } else if (!strcmp(mode, "events") && npos >= 1)
        mode_play(path, atof(pos[0]), 1);
    else if (!strcmp(mode, "underflow"))
        mode_underflow(path);
    else if (!strcmp(mode, "many") && npos >= 1)
        mode_many(path, atoi(pos[0]));
    else if (!strcmp(mode, "conns") && npos >= 1)
        mode_conns(path, atoi(pos[0]));
    else if (!strcmp(mode, "lost") && npos >= 2)
        mode_lost(path, pos[0], atol(pos[1]));
    else if (!strcmp(mode, "stall"))
        mode_stall(path);
    else if (!strcmp(mode, "refused"))
        mode_refused(path);
    else if (!strcmp(mode, "noreply") && npos >= 1)
        mode_noreply(path, atoi(pos[0]));
    else if (!strcmp(mode, "bad") && npos >= 1)
        mode_bad(path, pos[0]);
    else if (!strcmp(mode, "latency"))
        mode_latency(path);
    else if (!strcmp(mode, "bufattr"))
        mode_bufattr(path);
    else if (!strcmp(mode, "unsupported"))
        mode_unsupported(path);
    else
        usage();
    ok = C.nfailed == 0;
    jraw(",\"ok\":%s,\"failed\":[%s]}", ok ? "true" : "false", C.failed);
    puts(C.json);
    return ok ? 0 : 1;
}
