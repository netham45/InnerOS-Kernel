/*
 * pa_peer.c - a minimal PulseAudio native-protocol SERVER for the virtio-snd gates: no sound card, no pulseaudio.  Portable POSIX (FreeBSD 11.0/11.4/14.4
 * natively, Linux for the workstation self-test); no threads, no eventfd, no packages: `cc -O2 -Wall -Wextra -o pa_peer pa_peer.c`.
 *
 *   pa_peer --listen PATH [options]       listens on the AF_UNIX stream socket PATH (the parent directory is created, an older file is unlinked first)
 *   pa_peer --check-tone FILE [--frames N]   checks a recorded PCM file against the tone oracle of pa_proto.h (leading/trailing all-zero frames allowed,
 *                                         nothing else), one JSON line, exit 0 iff ok
 *   pa_peer --write-wav FILE | --write-raw FILE   writes the oracle (2 s, 997 Hz, S16LE, 48 kHz, stereo) as a WAV / raw file; --tone-sha256 prints its digest
 *
 * The protocol subset is the one a stock PulseAudio 17 server speaks to a libpulse-style client without shared memory (protocol 35, copy path), with the
 * replies and the flow control of pulsecore/protocol-native.c and pulsecore/memblockq.c (read from the v17.0 sources):
 *   AUTH (anonymous: accepted, reply version 35 without SHM/memfd flags)   SET_CLIENT_NAME   CREATE_PLAYBACK_STREAM (buffer attributes fixed up exactly like
 *   fix_playback_buffer_attr, reply: stream index, sink input index, initial request, maxlength/tlength/prebuf/minreq, sample spec, channel map, sink, suspend,
 *   sink latency, format)   memblock frames   REQUEST credit (sent when the consumed bytes since the last request reach minreq, or while prebuffering)
 *   STARTED / UNDERFLOW(offset) / OVERFLOW   DRAIN_PLAYBACK_STREAM (acked when the queue ran dry)   CORK/FLUSH/TRIGGER/PREBUF   SET_PLAYBACK_STREAM_BUFFER_ATTR
 *   UPDATE_PLAYBACK_STREAM_SAMPLE_RATE   GET_PLAYBACK_LATENCY   DELETE_PLAYBACK_STREAM   LOOKUP_SINK/SOURCE   STAT   GET_SERVER_INFO   EXIT
 *   PLAYBACK_STREAM_KILLED / PLAYBACK_STREAM_SUSPENDED / PLAYBACK_STREAM_MOVED (script options below)
 * Harmless extras (SUBSCRIBE, volume/mute/name/proplist/default-device commands, EXTENSION, SUSPEND_*) are acknowledged with an empty reply; the rest of the
 * client commands a real server has answer ERROR(NOTIMPLEMENTED) (counted as `unsupported`); server-only commands or a number past the table, a malformed
 * command, a frame with SHM flags or one larger than 16 MiB are protocol errors: like the real server the connection is dropped (logged `violation`).
 *
 * Every PCM byte of a stream is hashed (sha256, running) and, with --record DIR, written to DIR/pcm-<n>.raw (a positive relative seek is recorded as silence).
 * The "sink" is a null sink: it consumes a stream at its own byte rate (--pace realtime), instantly (--pace fast) or realtime after a stall.
 *
 * Options: --log FILE (JSON lines)  --record DIR  --mode OCTAL (socket mode, default 0666)  --sink-name NAME (default lkl)  --tick-ms N (default 2)
 *   --pace realtime|fast|stall:MS      stall: realtime, but the peer stops reading each connection for MS milliseconds after its first PCM block (and nothing is
 *                                      consumed or requested meanwhile): the client's sends must back up and must not hang it
 *   --kill-after-bytes N               kill -9 self once N PCM bytes have been received (all streams)   --kill-after-played N   same, N bytes consumed
 *   --die-at auth|create|data|drain|delete   kill -9 self when that command (or the first PCM block) arrives
 *   --garbage-after N[,frame|packet|reply|zero]   after N received PCM bytes send garbage once (default frame: an oversized descriptor; packet: a command with a
 *                                      bad tagstruct; reply: an unsolicited REPLY; zero: 20 zero bytes) and go on serving
 *   --refuse-auth                      every AUTH is answered with ERROR(ACCESS), the connection never becomes authorized
 *   --no-reply auth|create|name|drain|delete|all   never answer that command (hangs the client's request)
 *   --underflow-at N[,PAUSE_MS]        after N bytes consumed of a stream: UNDERFLOW(offset), prebuffering again, consumption paused PAUSE_MS (default 100)
 *   --killed-at N                      after N bytes consumed of a stream: PLAYBACK_STREAM_KILLED and the stream is gone
 *   --suspend-at N[,MS]                after N bytes consumed: PLAYBACK_STREAM_SUSPENDED(true), MS (default 200) later (false)
 *   --move-at N                        after N bytes consumed: PLAYBACK_STREAM_MOVED to sink index 1 "lkl2"
 *   --sink-latency-us N                the configured sink latency reported in replies (default: what the null sink of module-null-sink would grant)
 *   --strict                           unknown/unsupported commands are protocol errors too
 *   --max-streams N                    streams per connection (default 64)
 * SIGUSR1 appends a `stats` line to the log; SIGTERM/SIGINT unlink the socket and exit.  stdout: one JSON line {"fixture":"pa_peer","event":"listening",...}.
 * Log lines: {"t":ms,"conn":N,"ev":"EV",...}; events: listening accept auth name create request started underflow overflow drain drain_ack cork flush
 *   delete stream_end killed suspended moved script garbage violation unsupported closed stats.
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
#include <sys/stat.h>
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

#define MAX_CONN 128
#define MAX_STREAMS_HARD 256
#define TX_MAX (16u * 1024u * 1024u)
#define MAX_MEMBLOCKQ_LENGTH (4u * 1024u * 1024u)
#define DEFAULT_TLENGTH_MSEC 2000u
#define DEFAULT_PROCESS_MSEC 20u
#define NULL_SINK_MIN_LATENCY_US 500u

enum { PACE_REALTIME, PACE_FAST, PACE_STALL };
enum { DIE_NONE, DIE_AUTH, DIE_CREATE, DIE_DATA, DIE_DRAIN, DIE_DELETE };
enum { NR_AUTH = 1, NR_CREATE = 2, NR_NAME = 4, NR_DRAIN = 8, NR_DELETE = 16 };
enum { GARB_FRAME, GARB_PACKET, GARB_REPLY, GARB_ZERO };

struct stream {
    int live;
    u32 index, sink_input;
    u8 fmt, channels, cmap[PA_CHANNELS_MAX];
    u32 rate, frame;
    u32 maxlength, tlength, prebuf, minreq;            /* sanitized (memblockq) attributes */
    u32 req_maxlength, req_tlength, req_prebuf, req_minreq;
    int adjust_latency, early_requests, corked, in_prebuf, is_underrun, underrun_flag, drain_request, suspended;
    u32 drain_tag;
    u64 sink_latency_us;
    s64 missing, requested, rindex, windex;
    u64 bytes_in, silence_in, consumed, blocks, requests, request_bytes, underflows, overflows, seeks_other, misaligned;
    u64 play_t;                                       /* ns timestamp the consumption is accounted up to */
    u64 pause_until;                                  /* ns: consumption paused (script) */
    u64 suspend_end;                                  /* ns: when to send suspended(false) */
    u64 started_ms;
    int rec_fd;
    char rec_path[512];
    u32 seq;
    struct pa_sha256 sha;
    int first_data_logged;
};

struct conn {
    int fd, id, live;
    u32 version;
    int authorized, stalled_done;
    u64 stall_until;                                   /* ns */
    u8 *rx;
    size_t rxn, rxcap;
    u8 *tx;
    size_t txn, txoff, txcap;
    char name[128];
    u32 next_index, client_index;
    struct stream *streams[MAX_STREAMS_HARD];
    u32 nstreams;
};

static struct {
    const char *listen_path, *logfile, *record_dir, *sink_name;
    FILE *log;
    int lfd, quit, usr1;
    int pace, die_at, no_reply, strict, refuse_auth;
    u32 stall_ms, tick_ms, max_streams;
    u64 kill_after_bytes, kill_after_played, garbage_after, underflow_at, underflow_pause_ms, killed_at, suspend_at, suspend_ms, move_at;
    int garbage_kind;
    int64_t sink_latency_override;
    u64 sink_max_latency_us;
    u32 mode;
    u64 start_ms, start_ns;
    struct conn *conns[MAX_CONN];
    u32 next_conn_id, next_sink_input, next_seq;
    int garbage_done, underflow_done, killed_done, suspend_done, move_done;
    /* statistics */
    u64 conns_total, conns_live, streams_created, streams_live, streams_deleted, bytes_total, silence_total, consumed_total, blocks_total, requests_sent,
        request_bytes_total, underflows, overflows, started_sent, drains, drain_acks, violations, unsupported, garbage_sent, auth_ok, auth_refused, misaligned,
        unknown_channel, tx_overflows, max_queue, max_outstanding, cmds, kills_sent, seeks_other, corks, flushes;
    char last_sha[65], last_file[512];
    u64 last_bytes;
} G = { .lfd = -1, .tick_ms = 2, .max_streams = 64, .mode = 0666, .pace = PACE_REALTIME, .sink_latency_override = -1, .sink_max_latency_us = 50000 };

static volatile sig_atomic_t got_usr1, got_term;

/* ---- time and log --------------------------------------------------------------------------------------------------------------------------------------- */

static u64 now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
}

static u64 now_ms(void)
{
    return now_ns() / 1000000ull;
}

static void lg(int conn, const char *ev, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void lg(int conn, const char *ev, const char *fmt, ...)
{
    char extra[1024];
    va_list ap;

    if (G.log == NULL)
        return;
    extra[0] = 0;
    if (fmt != NULL) {
        va_start(ap, fmt);
        vsnprintf(extra, sizeof(extra), fmt, ap);
        va_end(ap);
    }
    fprintf(G.log, "{\"t\":%llu,\"conn\":%d,\"ev\":\"%s\"%s}\n", (unsigned long long)(now_ms() - G.start_ms), conn, ev, extra);
    fflush(G.log);
}

static void json_escape(const char *s, char *out, size_t cap)
{
    size_t o = 0;

    for (; *s && o + 7 < cap; s++) {
        unsigned char ch = (unsigned char)*s;

        if (ch == '"' || ch == '\\') {
            out[o++] = '\\';
            out[o++] = (char)ch;
        } else if (ch < 0x20 || ch >= 0x7f) {
            o += (size_t)snprintf(out + o, cap - o, "\\u%04x", ch);
        } else {
            out[o++] = (char)ch;
        }
    }
    out[o] = 0;
}

static void kill_self(const char *why)
{
    lg(-1, "script", ",\"action\":\"kill-self\",\"why\":\"%s\",\"bytes\":%llu,\"consumed\":%llu", why, (unsigned long long)G.bytes_total, (unsigned long long)G.consumed_total);
    G.kills_sent++;
    fflush(stdout);
    kill(getpid(), SIGKILL);
    _exit(137);
}

/* ---- output ---------------------------------------------------------------------------------------------------------------------------------------------- */

static void conn_close(struct conn *c, const char *why);

static int conn_flush(struct conn *c)
{
    while (c->txoff < c->txn) {
        ssize_t r = send(c->fd, c->tx + c->txoff, c->txn - c->txoff, MSG_NOSIGNAL);

        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 0;
        if (r <= 0)
            return -1;
        c->txoff += (size_t)r;
    }
    c->txoff = c->txn = 0;
    return 0;
}

static void conn_queue(struct conn *c, const void *p, size_t n)
{
    if (!c->live)
        return;
    if (c->txn + n > TX_MAX) {
        G.tx_overflows++;
        conn_close(c, "tx-overflow");
        return;
    }
    if (c->txn + n > c->txcap) {
        size_t cap = c->txcap ? c->txcap : 4096;
        u8 *b;

        while (cap < c->txn + n)
            cap *= 2;
        b = realloc(c->tx, cap);
        if (b == NULL) {
            conn_close(c, "oom");
            return;
        }
        c->tx = b;
        c->txcap = cap;
    }
    memcpy(c->tx + c->txn, p, n);
    c->txn += n;
    if (conn_flush(c) != 0)
        conn_close(c, "send-error");
}

static void send_ts(struct conn *c, const struct pa_tsw *t)
{
    u8 d[20];

    if (t->bad) {
        lg(c->id, "violation", ",\"what\":\"reply-too-large\"");
        return;
    }
    pa_put_desc(d, (u32)t->n, PA_INVALID_INDEX, 0, 0);
    conn_queue(c, d, 20);
    conn_queue(c, t->d, t->n);
}

static void reply_new(struct pa_tsw *t, u32 tag)
{
    tsw_cmd(t, PA_COMMAND_REPLY, tag);
}

static void send_error(struct conn *c, u32 tag, u32 code)
{
    struct pa_tsw t;

    tsw_cmd(&t, PA_COMMAND_ERROR, tag);
    tsw_u32(&t, code);
    send_ts(c, &t);
}

static void send_ack(struct conn *c, u32 tag)
{
    struct pa_tsw t;

    reply_new(&t, tag);
    send_ts(c, &t);
}

static int suppress_reply(struct conn *c, int bit, const char *what)
{
    if (!(G.no_reply & bit))
        return 0;
    lg(c->id, "script", ",\"action\":\"no-reply\",\"what\":\"%s\"", what);
    return 1;
}

static void violation(struct conn *c, const char *what)
{
    G.violations++;
    lg(c->id, "violation", ",\"what\":\"%s\"", what);
    conn_close(c, "violation");
}

/* ---- streams ---------------------------------------------------------------------------------------------------------------------------------------------- */

static struct stream *stream_find(struct conn *c, u32 index)
{
    u32 i;

    for (i = 0; i < MAX_STREAMS_HARD; i++)
        if (c->streams[i] != NULL && c->streams[i]->live && c->streams[i]->index == index)
            return c->streams[i];
    return NULL;
}

static int64_t qlen(const struct stream *s)
{
    return s->windex > s->rindex ? s->windex - s->rindex : 0;
}

/* pulsecore/memblockq.c: update_prebuf() */
static int update_prebuf(struct stream *s)
{
    if (s->in_prebuf) {
        if (qlen(s) < (int64_t)s->prebuf)
            return 1;
        s->in_prebuf = 0;
        return 0;
    }
    if (s->prebuf > 0 && s->rindex >= s->windex) {
        s->in_prebuf = 1;
        return 1;
    }
    return 0;
}

static int prebuf_active(const struct stream *s)
{
    if (s->in_prebuf)
        return qlen(s) < (int64_t)s->prebuf;
    return s->prebuf > 0 && s->rindex >= s->windex;
}

static void bq_set_prebuf(struct stream *s, u32 prebuf)
{
    u32 base = s->frame;

    if (prebuf == 0xFFFFFFFFu)
        prebuf = s->tlength + base - s->minreq;
    s->prebuf = ((prebuf + base - 1) / base) * base;
    if (prebuf > 0 && s->prebuf < base)
        s->prebuf = base;
    if (s->prebuf > s->tlength + base - s->minreq)
        s->prebuf = s->tlength + base - s->minreq;
    if (s->prebuf == 0 || qlen(s) >= (int64_t)s->prebuf)
        s->in_prebuf = 0;
}

static void bq_set_minreq(struct stream *s, u32 minreq)
{
    u32 base = s->frame;

    s->minreq = (minreq / base) * base;
    if (s->minreq > s->tlength)
        s->minreq = s->tlength;
    if (s->minreq < base)
        s->minreq = base;
    if (s->prebuf > s->tlength + base - s->minreq)
        bq_set_prebuf(s, s->tlength + base - s->minreq);
}

static void bq_set_tlength(struct stream *s, u32 tlength)
{
    u32 base = s->frame;
    u32 old = s->tlength;

    if (tlength == 0 || tlength == 0xFFFFFFFFu)
        tlength = s->maxlength;
    s->tlength = ((tlength + base - 1) / base) * base;
    if (s->tlength > s->maxlength)
        s->tlength = s->maxlength;
    if (s->minreq > s->tlength)
        bq_set_minreq(s, s->tlength);
    if (s->prebuf > s->tlength + base - s->minreq)
        bq_set_prebuf(s, s->tlength + base - s->minreq);
    s->missing += (s64)s->tlength - (s64)old;
}

static void bq_set_maxlength(struct stream *s, u32 maxlength)
{
    u32 base = s->frame;

    s->maxlength = ((maxlength + base - 1) / base) * base;
    if (s->maxlength < base)
        s->maxlength = base;
    if (s->tlength > s->maxlength)
        bq_set_tlength(s, s->maxlength);
}

/* the null sink grants a requested latency clamped to its latency range */
static u64 grant_sink_latency(u64 requested_us)
{
    if (G.sink_latency_override >= 0)
        return (u64)G.sink_latency_override;
    if (requested_us > G.sink_max_latency_us)
        return G.sink_max_latency_us;
    if (requested_us < NULL_SINK_MIN_LATENCY_US)
        return NULL_SINK_MIN_LATENCY_US;
    return requested_us;
}

/* pulsecore/protocol-native.c: fix_playback_buffer_attr() (the part that decides the numbers the client gets back) */
struct attrs {
    u32 maxlength, tlength, minreq, prebuf;
};

static void fix_buffer_attr(struct stream *s, struct attrs *out)
{
    u32 fs = s->frame, maxlength = s->req_maxlength, tlength = s->req_tlength, minreq = s->req_minreq, prebuf = s->req_prebuf, max_prebuf;
    u64 orig_tlength_usec, tlength_usec, orig_minreq_usec, minreq_usec, sink_usec;

    if (maxlength == 0xFFFFFFFFu || maxlength > MAX_MEMBLOCKQ_LENGTH)
        maxlength = MAX_MEMBLOCKQ_LENGTH;
    if (maxlength == 0)
        maxlength = fs;
    if (tlength == 0xFFFFFFFFu)
        tlength = (u32)pa_usec_to_bytes_round_up(DEFAULT_TLENGTH_MSEC * PA_USEC_PER_MSEC, s->fmt, s->channels, s->rate);
    if (tlength == 0)
        tlength = fs;
    if (tlength > maxlength)
        tlength = maxlength;
    if (minreq == 0xFFFFFFFFu) {
        u32 process = (u32)pa_usec_to_bytes_round_up(DEFAULT_PROCESS_MSEC * PA_USEC_PER_MSEC, s->fmt, s->channels, s->rate);
        u32 m = tlength / 4;

        if (fs)
            m -= m % fs;
        minreq = process < m ? process : m;
    }
    if (minreq == 0)
        minreq = fs;
    if (tlength < minreq + fs)
        tlength = minreq + fs;
    orig_tlength_usec = tlength_usec = pa_bytes_to_usec(tlength, s->fmt, s->channels, s->rate);
    orig_minreq_usec = minreq_usec = pa_bytes_to_usec(minreq, s->fmt, s->channels, s->rate);
    if (s->early_requests) {
        sink_usec = minreq_usec;
    } else if (s->adjust_latency) {
        sink_usec = tlength_usec > minreq_usec * 2 ? (tlength_usec - minreq_usec * 2) / 2 : 0;
    } else {
        sink_usec = tlength_usec > minreq_usec * 2 ? tlength_usec - minreq_usec * 2 : 0;
    }
    s->sink_latency_us = grant_sink_latency(sink_usec);
    if (s->early_requests) {
        /* nothing: "might not be satisfied" */
    } else if (s->adjust_latency) {
        if (tlength_usec >= s->sink_latency_us)
            tlength_usec -= s->sink_latency_us;
    }
    if (tlength_usec < s->sink_latency_us + 2 * minreq_usec)
        tlength_usec = s->sink_latency_us + 2 * minreq_usec;
    if (pa_usec_to_bytes_round_up(orig_tlength_usec, s->fmt, s->channels, s->rate) != pa_usec_to_bytes_round_up(tlength_usec, s->fmt, s->channels, s->rate))
        tlength = (u32)pa_usec_to_bytes_round_up(tlength_usec, s->fmt, s->channels, s->rate);
    if (pa_usec_to_bytes(orig_minreq_usec, s->fmt, s->channels, s->rate) != pa_usec_to_bytes(minreq_usec, s->fmt, s->channels, s->rate))
        minreq = (u32)pa_usec_to_bytes(minreq_usec, s->fmt, s->channels, s->rate);
    if (minreq == 0) {
        minreq = fs;
        tlength += fs * 2;
    }
    if (tlength <= minreq)
        tlength = minreq * 2 + fs;
    max_prebuf = tlength + fs - minreq;
    if (prebuf == 0xFFFFFFFFu || prebuf > max_prebuf)
        prebuf = max_prebuf;
    out->maxlength = maxlength;
    out->tlength = tlength;
    out->minreq = minreq;
    out->prebuf = prebuf;
}

/* pa_memblockq_new (fresh) or pa_memblockq_apply_attr (live): the same sanitizing setters, in the same order */
static void bq_apply(struct stream *s, const struct attrs *a, int fresh)
{
    if (fresh) {
        s->in_prebuf = 1;
        s->maxlength = s->tlength = s->minreq = s->prebuf = 0;
        s->missing = 0;
        s->requested = 0;
    }
    bq_set_maxlength(s, a->maxlength);
    bq_set_tlength(s, a->tlength);
    bq_set_minreq(s, a->minreq);
    bq_set_prebuf(s, a->prebuf);
}

static void request_bytes(struct conn *c, struct stream *s)
{
    struct pa_tsw t;
    u64 l;

    if (s->missing <= 0)
        return;
    if ((u64)s->missing < s->minreq && !prebuf_active(s))
        return;
    l = (u64)s->missing;
    s->requested += s->missing;
    s->missing = 0;
    s->requests++;
    s->request_bytes += l;
    G.requests_sent++;
    G.request_bytes_total += l;
    if (s->requested > (s64)G.max_outstanding)
        G.max_outstanding = (u64)s->requested;
    tsw_cmd(&t, PA_COMMAND_REQUEST, PA_INVALID_INDEX);
    tsw_u32(&t, s->index);
    tsw_u32(&t, (u32)l);
    send_ts(c, &t);
    lg(c->id, "request", ",\"stream\":%u,\"bytes\":%llu,\"queue\":%lld,\"outstanding\":%lld", s->index, (unsigned long long)l, (long long)qlen(s), (long long)s->requested);
}

static void stream_finish(struct conn *c, struct stream *s, const char *why)
{
    char hex[65], esc[600];

    if (!s->live)
        return;
    pa_sha256_hex(&s->sha, hex);
    json_escape(s->rec_path, esc, sizeof(esc));
    lg(c->id, "stream_end", ",\"stream\":%u,\"why\":\"%s\",\"bytes\":%llu,\"silence\":%llu,\"consumed\":%llu,\"blocks\":%llu,\"requests\":%llu,\"underflows\":%llu,"
       "\"sha256\":\"%s\",\"file\":\"%s\",\"fmt\":\"%s\",\"channels\":%u,\"rate\":%u", s->index, why, (unsigned long long)s->bytes_in, (unsigned long long)s->silence_in,
       (unsigned long long)s->consumed, (unsigned long long)s->blocks, (unsigned long long)s->requests, (unsigned long long)s->underflows, hex, esc,
       pa_format_name(s->fmt), s->channels, s->rate);
    memcpy(G.last_sha, hex, sizeof(G.last_sha));
    snprintf(G.last_file, sizeof(G.last_file), "%s", s->rec_path);
    G.last_bytes = s->bytes_in;
    if (s->rec_fd >= 0) {
        close(s->rec_fd);
        s->rec_fd = -1;
    }
    s->live = 0;
    G.streams_live--;
    c->nstreams--;
}

static void stream_free(struct conn *c, struct stream *s, const char *why)
{
    u32 i;

    stream_finish(c, s, why);
    for (i = 0; i < MAX_STREAMS_HARD; i++)
        if (c->streams[i] == s) {
            c->streams[i] = NULL;
            break;
        }
    free(s);
}

static void drain_ack(struct conn *c, struct stream *s)
{
    G.drain_acks++;
    lg(c->id, "drain_ack", ",\"stream\":%u,\"consumed\":%llu", s->index, (unsigned long long)s->consumed);
    s->drain_request = 0;
    if (!suppress_reply(c, NR_DRAIN, "drain"))
        send_ack(c, s->drain_tag);
}

static void send_started(struct conn *c, struct stream *s)
{
    struct pa_tsw t;

    if (c->version < 13)
        return;
    G.started_sent++;
    tsw_cmd(&t, PA_COMMAND_STARTED, PA_INVALID_INDEX);
    tsw_u32(&t, s->index);
    send_ts(c, &t);
    lg(c->id, "started", ",\"stream\":%u", s->index);
}

static void send_underflow(struct conn *c, struct stream *s)
{
    struct pa_tsw t;

    s->underflows++;
    G.underflows++;
    tsw_cmd(&t, PA_COMMAND_UNDERFLOW, PA_INVALID_INDEX);
    tsw_u32(&t, s->index);
    if (c->version >= 23)
        tsw_s64(&t, s->rindex);
    send_ts(c, &t);
    lg(c->id, "underflow", ",\"stream\":%u,\"offset\":%lld,\"consumed\":%llu", s->index, (long long)s->rindex, (unsigned long long)s->consumed);
}

/* script actions keyed on the consumed bytes of a stream; returns 1 when the stream was removed */
static int run_scripts(struct conn *c, struct stream *s, u64 now)
{
    if (G.killed_at && !G.killed_done && s->consumed >= G.killed_at) {
        struct pa_tsw t;

        G.killed_done = 1;
        lg(c->id, "killed", ",\"stream\":%u,\"consumed\":%llu", s->index, (unsigned long long)s->consumed);
        tsw_cmd(&t, PA_COMMAND_PLAYBACK_STREAM_KILLED, PA_INVALID_INDEX);
        tsw_u32(&t, s->index);
        send_ts(c, &t);
        stream_free(c, s, "killed");
        return 1;
    }
    if (G.suspend_at && !G.suspend_done && s->consumed >= G.suspend_at) {
        struct pa_tsw t;

        G.suspend_done = 1;
        s->suspended = 1;
        s->suspend_end = now + G.suspend_ms * 1000000ull;
        tsw_cmd(&t, PA_COMMAND_PLAYBACK_STREAM_SUSPENDED, PA_INVALID_INDEX);
        tsw_u32(&t, s->index);
        tsw_bool(&t, 1);
        send_ts(c, &t);
        lg(c->id, "suspended", ",\"stream\":%u,\"state\":true", s->index);
    }
    if (G.move_at && !G.move_done && s->consumed >= G.move_at) {
        struct pa_tsw t;

        G.move_done = 1;
        tsw_cmd(&t, PA_COMMAND_PLAYBACK_STREAM_MOVED, PA_INVALID_INDEX);
        tsw_u32(&t, s->index);
        tsw_u32(&t, 1);
        tsw_str(&t, "lkl2");
        tsw_bool(&t, 0);
        if (c->version >= 13) {
            tsw_u32(&t, s->maxlength);
            tsw_u32(&t, s->tlength);
            tsw_u32(&t, s->prebuf);
            tsw_u32(&t, s->minreq);
            tsw_usec(&t, s->sink_latency_us);
        }
        send_ts(c, &t);
        lg(c->id, "moved", ",\"stream\":%u,\"sink\":1", s->index);
    }
    if (G.underflow_at && !G.underflow_done && s->consumed >= G.underflow_at) {
        G.underflow_done = 1;
        lg(c->id, "script", ",\"action\":\"underflow\",\"stream\":%u", s->index);
        send_underflow(c, s);
        s->is_underrun = 1;
        s->underrun_flag = 1;
        s->in_prebuf = s->prebuf > 0;
        s->pause_until = now + G.underflow_pause_ms * 1000000ull;
    }
    return 0;
}

/* The sink finds nothing (left) to play: acknowledge a pending drain, otherwise tell the client once that the stream ran dry (a real underrun). */
static void nothing_to_play(struct conn *c, struct stream *s, int64_t q)
{
    if (s->drain_request) {
        drain_ack(c, s);
        s->is_underrun = 1;
        s->underrun_flag = 1;
    } else if (!s->is_underrun) {
        if (G.pace != PACE_FAST && q <= 0)
            send_underflow(c, s);                      /* the sink asked and the queue was empty */
        s->is_underrun = 1;                            /* (a fast sink never underruns; prebuffering after a flush or cork is not an underrun) */
        s->underrun_flag = 1;
    }
    if (s->is_underrun)
        s->play_t = 0;                                 /* the sink's clock restarts with the next data */
    request_bytes(c, s);
}

/*
 * The null sink of module-null-sink (norewinds=1): it pulls from the stream ahead of real time, up to the granted latency L: when its horizon
 * (`play_t`, the time up to which audio has been handed over) has passed, it takes the data for [horizon, now + L) in one go and moves the horizon.  A stream
 * therefore starts with a burst of L, then a burst of what elapsed whenever the horizon passes (a REQUEST each, once minreq is reached) - the pattern a real
 * PulseAudio 16/17 produces.  Returns 1 when the stream was removed.
 */
static int pump(struct conn *c, struct stream *s, u64 now)
{
    int passes;

    if (s->suspended && now >= s->suspend_end) {
        struct pa_tsw t;

        s->suspended = 0;
        tsw_cmd(&t, PA_COMMAND_PLAYBACK_STREAM_SUSPENDED, PA_INVALID_INDEX);
        tsw_u32(&t, s->index);
        tsw_bool(&t, 0);
        send_ts(c, &t);
        lg(c->id, "suspended", ",\"stream\":%u,\"state\":false", s->index);
    }
    if (s->corked || s->suspended || now < s->pause_until || (c->stall_until && now < c->stall_until)) {
        s->play_t = 0;
        return 0;
    }
    for (passes = 0; passes < 8; passes++) {
        int64_t q = qlen(s);
        u64 want, take;

        if (G.pace == PACE_FAST) {
            if (q <= 0 || update_prebuf(s)) {
                nothing_to_play(c, s, q);
                return 0;
            }
            want = (u64)q;
        } else {
            u64 lat_ns, frames;

            if (s->play_t != 0 && now < s->play_t)
                return 0;                              /* the sink's buffer is still full */
            if (q <= 0 || update_prebuf(s)) {
                nothing_to_play(c, s, q);
                return 0;
            }
            if (s->play_t == 0)
                s->play_t = now;                       /* the sink starts pulling now */
            lat_ns = (s->sink_latency_us ? s->sink_latency_us : NULL_SINK_MIN_LATENCY_US) * 1000ull;
            frames = (now + lat_ns - s->play_t) * s->rate / 1000000000ull;
            want = frames * s->frame;
        }
        take = want < (u64)q ? want : (u64)q;
        take -= take % s->frame;
        if (take == 0)
            return 0;
        if (s->underrun_flag) {
            send_started(c, s);
            s->underrun_flag = 0;
        }
        s->is_underrun = 0;
        s->rindex += (s64)take;
        s->missing += (s64)take;
        s->consumed += take;
        G.consumed_total += take;
        if (G.pace != PACE_FAST)
            s->play_t += (take / s->frame) * 1000000000ull / s->rate;
        if (G.kill_after_played && G.consumed_total >= G.kill_after_played)
            kill_self("kill-after-played");
        if (run_scripts(c, s, now))
            return 1;
        request_bytes(c, s);
        if (s->drain_request && qlen(s) <= 0) {        /* a real server acks as the last data leaves the queue, one sink latency before it has been played */
            drain_ack(c, s);
            s->is_underrun = 1;
            s->underrun_flag = 1;
        }
        if (now < s->pause_until)
            return 0;
    }
    return 0;
}

/* ---- commands --------------------------------------------------------------------------------------------------------------------------------------------- */

struct fmtinfo {
    int have_fmt, have_rate, have_ch;
    u8 fmt;
    u32 rate, channels;
};

static void fmt_prop(const char *key, const u8 *v, u32 len, void *user)
{
    struct fmtinfo *f = user;
    char val[64];
    u32 i, o = 0;

    for (i = 0; i < len && i < sizeof(val) - 1; i++)
        if (v[i] != '"' && v[i] != 0)
            val[o++] = (char)v[i];
    val[o] = 0;
    if (!strcmp(key, "format.sample_format")) {
        unsigned k;

        for (k = 0; k < PA_SAMPLE_MAX; k++)
            if (!strcmp(val, pa_format_name(k))) {
                f->fmt = (u8)k;
                f->have_fmt = 1;
            }
    } else if (!strcmp(key, "format.rate")) {
        f->rate = (u32)strtoul(val, NULL, 10);
        f->have_rate = 1;
    } else if (!strcmp(key, "format.channels")) {
        f->channels = (u32)strtoul(val, NULL, 10);
        f->have_ch = 1;
    }
}

static void put_format_info(struct pa_tsw *t, const struct stream *s)
{
    char v[64];

    tsw_tag(t, PA_TAG_FORMAT_INFO);
    tsw_u8(t, PA_ENCODING_PCM);
    tsw_pl_begin(t);
    snprintf(v, sizeof(v), "\"%s\"", pa_format_name(s->fmt));
    tsw_pl_str(t, "format.sample_format", v);
    snprintf(v, sizeof(v), "%u", s->rate);
    tsw_pl_str(t, "format.rate", v);
    snprintf(v, sizeof(v), "%u", s->channels);
    tsw_pl_str(t, "format.channels", v);
    if (s->channels == 2)
        tsw_pl_str(t, "format.channel_map", "\"front-left,front-right\"");
    else if (s->channels == 1)
        tsw_pl_str(t, "format.channel_map", "\"mono\"");
    tsw_pl_end(t);
}

static void cmd_create_playback(struct conn *c, u32 tag, struct pa_tsr *r)
{
    struct pa_tsw t;
    struct stream *s;
    u8 fmt, channels, cmap[PA_CHANNELS_MAX], mapch, cvch, n_formats = 0, enc;
    u32 rate, sink_index, syncid, maxlength, tlength, prebuf, minreq, i, slot;
    const char *sink_name;
    int corked, no_remap = 0, no_remix = 0, fix_format = 0, fix_rate = 0, fix_channels = 0, no_move = 0, variable_rate = 0, muted = 0, adjust_latency = 0,
        volume_set = 1, early_requests = 0, muted_set = 0, dont_inhibit = 0, fail_on_suspend = 0, relative_volume = 0, passthrough = 0;
    struct fmtinfo fi;

    if (c->version < 13) {                             /* the media name of the pre-proplist protocol */
        const char *old_name;

        if (tsr_str(r, &old_name) != 0) {
            violation(c, "create-playback-parse");
            return;
        }
    }
    if (tsr_ss(r, &fmt, &channels, &rate) != 0 || tsr_cmap(r, cmap, &mapch) != 0 || tsr_u32(r, &sink_index) != 0 || tsr_str(r, &sink_name) != 0 ||
        tsr_u32(r, &maxlength) != 0 || tsr_bool(r, &corked) != 0 || tsr_u32(r, &tlength) != 0 || tsr_u32(r, &prebuf) != 0 || tsr_u32(r, &minreq) != 0 ||
        tsr_u32(r, &syncid) != 0 || tsr_cvol(r, &cvch) != 0) {
        violation(c, "create-playback-parse");
        return;
    }
    if (c->version >= 12 && (tsr_bool(r, &no_remap) || tsr_bool(r, &no_remix) || tsr_bool(r, &fix_format) || tsr_bool(r, &fix_rate) || tsr_bool(r, &fix_channels) ||
                             tsr_bool(r, &no_move) || tsr_bool(r, &variable_rate))) {
        violation(c, "create-playback-flags");
        return;
    }
    if (c->version >= 13 && (tsr_bool(r, &muted) || tsr_bool(r, &adjust_latency) || tsr_proplist(r, NULL, NULL))) {
        violation(c, "create-playback-proplist");
        return;
    }
    if (c->version >= 14 && (tsr_bool(r, &volume_set) || tsr_bool(r, &early_requests))) {
        violation(c, "create-playback-v14");
        return;
    }
    if (c->version >= 15 && (tsr_bool(r, &muted_set) || tsr_bool(r, &dont_inhibit) || tsr_bool(r, &fail_on_suspend))) {
        violation(c, "create-playback-v15");
        return;
    }
    if (c->version >= 17 && tsr_bool(r, &relative_volume)) {
        violation(c, "create-playback-v17");
        return;
    }
    if (c->version >= 18 && tsr_bool(r, &passthrough)) {
        violation(c, "create-playback-v18");
        return;
    }
    memset(&fi, 0, sizeof(fi));
    if (c->version >= 21) {
        if (tsr_u8(r, &n_formats) != 0) {
            violation(c, "create-playback-nformats");
            return;
        }
        for (i = 0; i < n_formats; i++) {
            struct fmtinfo one;

            memset(&one, 0, sizeof(one));
            if (tsr_format_info(r, &enc, fmt_prop, &one) != 0) {
                violation(c, "create-playback-format");
                return;
            }
            if (i == 0)
                fi = one;
        }
    }
    if (!tsr_eof(r)) {
        violation(c, "create-playback-trailing");
        return;
    }
    (void)no_remap; (void)no_remix; (void)fix_format; (void)fix_rate; (void)fix_channels; (void)no_move; (void)variable_rate; (void)muted; (void)muted_set;
    (void)dont_inhibit; (void)fail_on_suspend; (void)relative_volume; (void)passthrough; (void)syncid; (void)volume_set;
    if (!c->authorized) {
        send_error(c, tag, PA_ERR_ACCESS);
        return;
    }
    if (n_formats > 0) {
        if (fi.have_fmt)
            fmt = fi.fmt;
        if (fi.have_rate)
            rate = fi.rate;
        if (fi.have_ch)
            channels = (u8)fi.channels;
    } else if (mapch != channels || cvch != channels) {
        send_error(c, tag, PA_ERR_INVALID);
        return;
    }
    if (!pa_sample_spec_ok(fmt, channels, rate) || (n_formats == 0 && !pa_sample_spec_ok(fmt, mapch, rate))) {
        send_error(c, tag, PA_ERR_INVALID);
        return;
    }
    if (sink_index != PA_INVALID_INDEX && sink_name != NULL) {
        send_error(c, tag, PA_ERR_INVALID);
        return;
    }
    if (sink_index != PA_INVALID_INDEX && sink_index != 0) {
        send_error(c, tag, PA_ERR_NOENTITY);
        return;
    }
    if (sink_name != NULL && strcmp(sink_name, G.sink_name) != 0 && strcmp(sink_name, "@DEFAULT_SINK@") != 0) {
        send_error(c, tag, PA_ERR_NOENTITY);
        return;
    }
    if (c->nstreams >= G.max_streams) {
        send_error(c, tag, PA_ERR_INTERNAL);
        return;
    }
    for (slot = 0; slot < MAX_STREAMS_HARD && c->streams[slot] != NULL; slot++)
        ;
    if (slot == MAX_STREAMS_HARD) {
        send_error(c, tag, PA_ERR_INTERNAL);
        return;
    }
    s = calloc(1, sizeof(*s));
    if (s == NULL) {
        send_error(c, tag, PA_ERR_INTERNAL);
        return;
    }
    s->live = 1;
    s->index = c->next_index++;
    s->sink_input = G.next_sink_input++;
    s->fmt = fmt;
    s->channels = channels;
    s->rate = rate;
    s->frame = pa_frame_size_of(fmt, channels);
    if (mapch == channels)
        memcpy(s->cmap, cmap, channels);
    else {
        for (i = 0; i < channels; i++)
            s->cmap[i] = (u8)(channels == 2 ? 1 + i : i);
    }
    s->req_maxlength = maxlength;
    s->req_tlength = tlength;
    s->req_prebuf = prebuf;
    s->req_minreq = minreq;
    s->adjust_latency = adjust_latency;
    s->early_requests = early_requests;
    s->corked = corked;
    s->is_underrun = 1;
    s->underrun_flag = 1;
    s->rec_fd = -1;
    s->seq = G.next_seq++;
    s->started_ms = now_ms();
    pa_sha256_init(&s->sha);
    {
        struct attrs na;

        fix_buffer_attr(s, &na);
        bq_apply(s, &na, 1);
    }
    if (G.record_dir != NULL) {
        snprintf(s->rec_path, sizeof(s->rec_path), "%s/pcm-%u.raw", G.record_dir, s->seq);
        s->rec_fd = open(s->rec_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (s->rec_fd < 0)
            lg(c->id, "violation", ",\"what\":\"record-open\",\"errno\":%d", errno);
    }
    c->streams[slot] = s;
    c->nstreams++;
    G.streams_created++;
    G.streams_live++;
    lg(c->id, "create", ",\"stream\":%u,\"sink_input\":%u,\"fmt\":\"%s\",\"channels\":%u,\"rate\":%u,\"nformats\":%u,\"corked\":%d,\"req\":[%u,%u,%u,%u],"
       "\"maxlength\":%u,\"tlength\":%u,\"prebuf\":%u,\"minreq\":%u,\"adjust_latency\":%d,\"early_requests\":%d,\"sink_latency_us\":%llu,\"missing\":%lld",
       s->index, s->sink_input, pa_format_name(fmt), channels, rate, n_formats, corked, maxlength, tlength, prebuf, minreq, s->maxlength, s->tlength, s->prebuf, s->minreq,
       adjust_latency, early_requests, (unsigned long long)s->sink_latency_us, (long long)s->missing);
    if (G.die_at == DIE_CREATE)
        kill_self("die-at-create");
    if (suppress_reply(c, NR_CREATE, "create"))
        return;
    /* the initial request: pa_memblockq_pop_missing() */
    {
        u32 missing = 0;

        if (s->missing > 0 && ((u64)s->missing >= s->minreq || prebuf_active(s))) {
            missing = (u32)s->missing;
            s->requested += s->missing;
            s->missing = 0;
        }
        reply_new(&t, tag);
        tsw_u32(&t, s->index);
        tsw_u32(&t, s->sink_input);
        tsw_u32(&t, missing);
        if (c->version >= 9) {
            tsw_u32(&t, s->maxlength);
            tsw_u32(&t, s->tlength);
            tsw_u32(&t, s->prebuf);
            tsw_u32(&t, s->minreq);
        }
        if (c->version >= 12) {
            tsw_ss(&t, s->fmt, s->channels, s->rate);
            tsw_cmap(&t, s->cmap, s->channels);
            tsw_u32(&t, 0);
            tsw_str(&t, G.sink_name);
            tsw_bool(&t, 0);
        }
        if (c->version >= 13)
            tsw_usec(&t, s->sink_latency_us);
        if (c->version >= 21)
            put_format_info(&t, s);
        send_ts(c, &t);
    }
}

static void cmd_delete_playback(struct conn *c, u32 tag, struct pa_tsr *r)
{
    u32 idx;
    struct stream *s;

    if (tsr_u32(r, &idx) != 0 || !tsr_eof(r)) {
        violation(c, "delete-parse");
        return;
    }
    if (G.die_at == DIE_DELETE)
        kill_self("die-at-delete");
    if (!c->authorized) {
        send_error(c, tag, PA_ERR_ACCESS);
        return;
    }
    s = stream_find(c, idx);
    if (s == NULL) {
        send_error(c, tag, PA_ERR_NOENTITY);
        return;
    }
    lg(c->id, "delete", ",\"stream\":%u,\"consumed\":%llu,\"queue\":%lld", idx, (unsigned long long)s->consumed, (long long)qlen(s));
    G.streams_deleted++;
    stream_free(c, s, "deleted");
    if (!suppress_reply(c, NR_DELETE, "delete"))
        send_ack(c, tag);
}

static void cmd_drain(struct conn *c, u32 tag, struct pa_tsr *r)
{
    u32 idx;
    struct stream *s;
    int64_t windex;

    if (tsr_u32(r, &idx) != 0 || !tsr_eof(r)) {
        violation(c, "drain-parse");
        return;
    }
    G.drains++;
    if (G.die_at == DIE_DRAIN)
        kill_self("die-at-drain");
    if (!c->authorized) {
        send_error(c, tag, PA_ERR_ACCESS);
        return;
    }
    s = stream_find(c, idx);
    if (s == NULL) {
        send_error(c, tag, PA_ERR_NOENTITY);
        return;
    }
    (void)windex;
    s->in_prebuf = 0;                                  /* pa_memblockq_prebuf_disable() */
    lg(c->id, "drain", ",\"stream\":%u,\"queue\":%lld", idx, (long long)qlen(s));
    request_bytes(c, s);
    if (qlen(s) <= 0 || prebuf_active(s)) {
        s->drain_tag = tag;
        drain_ack(c, s);
    } else {
        s->drain_tag = tag;                            /* a second DRAIN overwrites the tag, like the real server */
        s->drain_request = 1;
    }
}

static void cmd_cork_etc(struct conn *c, u32 command, u32 tag, struct pa_tsr *r)
{
    u32 idx;
    int b = 0;
    struct stream *s;

    if (tsr_u32(r, &idx) != 0 || (command == PA_COMMAND_CORK_PLAYBACK_STREAM && tsr_bool(r, &b) != 0) || !tsr_eof(r)) {
        violation(c, "cork-parse");
        return;
    }
    if (!c->authorized) {
        send_error(c, tag, PA_ERR_ACCESS);
        return;
    }
    if (idx == PA_INVALID_INDEX) {
        send_error(c, tag, PA_ERR_INVALID);
        return;
    }
    s = stream_find(c, idx);
    if (s == NULL) {
        send_error(c, tag, PA_ERR_NOENTITY);
        return;
    }
    switch (command) {
    case PA_COMMAND_CORK_PLAYBACK_STREAM:
        G.corks++;
        s->corked = b;
        if (b)
            s->is_underrun = 1;
        else if (!s->drain_request && s->prebuf > 0)
            s->in_prebuf = 1;                          /* PA_SINK_INPUT_MESSAGE_SET_STATE: prebuf_force unless draining */
        lg(c->id, "cork", ",\"stream\":%u,\"corked\":%d", idx, b);
        break;
    case PA_COMMAND_FLUSH_PLAYBACK_STREAM:
        G.flushes++;
        s->missing += qlen(s);                         /* flush_write_no_account: the write index goes back to the read index */
        s->windex = s->rindex;
        if (s->prebuf > 0)
            s->in_prebuf = 1;
        lg(c->id, "flush", ",\"stream\":%u", idx);
        break;
    case PA_COMMAND_PREBUF_PLAYBACK_STREAM:
        if (s->prebuf > 0)
            s->in_prebuf = 1;
        break;
    default:                                           /* TRIGGER */
        s->in_prebuf = 0;
        break;
    }
    request_bytes(c, s);
    send_ack(c, tag);
}

static void cmd_playback_latency(struct conn *c, u32 tag, struct pa_tsr *r)
{
    u32 idx, sec, usec;
    struct stream *s;
    struct pa_tsw t;
    struct timeval now;

    if (tsr_u32(r, &idx) != 0 || tsr_timeval(r, &sec, &usec) != 0 || !tsr_eof(r)) {
        violation(c, "latency-parse");
        return;
    }
    if (!c->authorized) {
        send_error(c, tag, PA_ERR_ACCESS);
        return;
    }
    s = stream_find(c, idx);
    if (s == NULL) {
        send_error(c, tag, PA_ERR_NOENTITY);
        return;
    }
    gettimeofday(&now, NULL);
    reply_new(&t, tag);
    {
        u64 t_now = now_ns(), ahead = (s->play_t != 0 && s->play_t > t_now) ? (s->play_t - t_now) / 1000ull : 0;     /* what the sink holds that has not been played yet */

        tsw_usec(&t, ahead);
    }
    tsw_usec(&t, 0);
    tsw_bool(&t, s->consumed > 0 && !s->is_underrun && !s->corked);
    tsw_timeval(&t, sec, usec);
    tsw_timeval(&t, (u32)now.tv_sec, (u32)now.tv_usec);
    tsw_s64(&t, s->windex);
    tsw_s64(&t, s->rindex);
    if (c->version >= 13) {
        tsw_u64(&t, s->is_underrun ? (u64)s->rindex : 0);
        tsw_u64(&t, s->is_underrun ? 0 : s->consumed);
    }
    send_ts(c, &t);
}

static void cmd_buffer_attr(struct conn *c, u32 tag, struct pa_tsr *r)
{
    u32 idx, a, b, d, e;
    int adj = 0, early = 0;
    struct stream *s;
    struct pa_tsw t;

    if (tsr_u32(r, &idx) != 0) {
        violation(c, "bufattr-parse");
        return;
    }
    if (!c->authorized) {
        send_error(c, tag, PA_ERR_ACCESS);
        return;
    }
    s = stream_find(c, idx);
    if (s == NULL) {
        send_error(c, tag, PA_ERR_NOENTITY);
        return;
    }
    if (tsr_u32(r, &a) != 0 || tsr_u32(r, &b) != 0 || tsr_u32(r, &d) != 0 || tsr_u32(r, &e) != 0 || (c->version >= 13 && tsr_bool(r, &adj) != 0) ||
        (c->version >= 14 && tsr_bool(r, &early) != 0) || !tsr_eof(r)) {
        violation(c, "bufattr-parse");
        return;
    }
    s->adjust_latency = adj;
    s->early_requests = early;
    s->req_maxlength = a;
    s->req_tlength = b;
    s->req_prebuf = d;
    s->req_minreq = e;
    {
        struct attrs na;

        fix_buffer_attr(s, &na);
        bq_apply(s, &na, 0);                           /* pa_memblockq_apply_attr(): the same setters on the live queue */
    }
    reply_new(&t, tag);
    tsw_u32(&t, s->maxlength);
    tsw_u32(&t, s->tlength);
    tsw_u32(&t, s->prebuf);
    tsw_u32(&t, s->minreq);
    if (c->version >= 13)
        tsw_usec(&t, s->sink_latency_us);
    send_ts(c, &t);
    request_bytes(c, s);
}

static void cmd_update_rate(struct conn *c, u32 tag, struct pa_tsr *r)
{
    u32 idx, rate;
    struct stream *s;

    if (tsr_u32(r, &idx) != 0 || tsr_u32(r, &rate) != 0 || !tsr_eof(r)) {
        violation(c, "rate-parse");
        return;
    }
    if (!c->authorized) {
        send_error(c, tag, PA_ERR_ACCESS);
        return;
    }
    if (rate == 0 || rate > PA_RATE_MAX * 101u / 100u) {
        send_error(c, tag, PA_ERR_INVALID);
        return;
    }
    s = stream_find(c, idx);
    if (s == NULL) {
        send_error(c, tag, PA_ERR_NOENTITY);
        return;
    }
    s->rate = rate;                                     /* the byte rate the null sink consumes at */
    send_ack(c, tag);
}

static void cmd_auth(struct conn *c, u32 tag, struct pa_tsr *r)
{
    u32 version;
    const u8 *cookie;
    u32 clen;
    struct pa_tsw t;

    if (tsr_u32(r, &version) != 0 || tsr_arb(r, &cookie, &clen) != 0 || clen != PA_COOKIE_LENGTH || !tsr_eof(r)) {
        violation(c, "auth-parse");
        return;
    }
    if (G.die_at == DIE_AUTH)
        kill_self("die-at-auth");
    if (version < 8) {
        send_error(c, tag, PA_ERR_VERSION);
        return;
    }
    if ((version & PA_PROTOCOL_VERSION_MASK) >= 13)
        c->version = version & PA_PROTOCOL_VERSION_MASK;
    else
        c->version = version;
    if (G.refuse_auth) {
        G.auth_refused++;
        lg(c->id, "auth", ",\"version\":%u,\"flags\":\"0x%x\",\"result\":\"refused\"", c->version, (version & ~PA_PROTOCOL_VERSION_MASK) >> 16);
        if (!suppress_reply(c, NR_AUTH, "auth"))
            send_error(c, tag, PA_ERR_ACCESS);
        return;
    }
    c->authorized = 1;
    G.auth_ok++;
    lg(c->id, "auth", ",\"version\":%u,\"flags\":\"0x%x\",\"result\":\"ok\"", c->version, (version & ~PA_PROTOCOL_VERSION_MASK) >> 16);
    if (suppress_reply(c, NR_AUTH, "auth"))
        return;
    reply_new(&t, tag);
    tsw_u32(&t, PA_PROTOCOL_VERSION);                   /* no SHM (0x80000000) and no memfd (0x40000000) bits: the copy path */
    send_ts(c, &t);
}

static void name_prop(const char *key, const u8 *v, u32 len, void *user)
{
    struct conn *c = user;

    if (!strcmp(key, "application.name") && len > 0)
        snprintf(c->name, sizeof(c->name), "%.*s", (int)(len < sizeof(c->name) ? len : sizeof(c->name) - 1), (const char *)v);
}

static void cmd_set_client_name(struct conn *c, u32 tag, struct pa_tsr *r)
{
    struct pa_tsw t;
    char esc[300];

    if (c->version >= 13) {
        if (tsr_proplist(r, name_prop, c) != 0 || !tsr_eof(r)) {
            violation(c, "set-client-name-parse");
            return;
        }
    } else {
        const char *nm;

        if (tsr_str(r, &nm) != 0 || !tsr_eof(r)) {
            violation(c, "set-client-name-parse");
            return;
        }
        if (nm)
            snprintf(c->name, sizeof(c->name), "%s", nm);
    }
    json_escape(c->name, esc, sizeof(esc));
    lg(c->id, "name", ",\"name\":\"%s\"", esc);
    if (suppress_reply(c, NR_NAME, "name"))
        return;
    reply_new(&t, tag);
    if (c->version >= 13)
        tsw_u32(&t, c->client_index);
    send_ts(c, &t);
}

static void cmd_server_info(struct conn *c, u32 tag, struct pa_tsr *r)
{
    struct pa_tsw t;
    char host[64];
    static const u8 stereo[2] = { 1, 2 };

    if (!tsr_eof(r)) {
        violation(c, "server-info-parse");
        return;
    }
    if (!c->authorized) {
        send_error(c, tag, PA_ERR_ACCESS);
        return;
    }
    if (gethostname(host, sizeof(host)) != 0)
        snprintf(host, sizeof(host), "localhost");
    host[sizeof(host) - 1] = 0;
    reply_new(&t, tag);
    tsw_str(&t, "pulseaudio");
    tsw_str(&t, "17.0");
    tsw_str(&t, "pa_peer");
    tsw_str(&t, host);
    tsw_ss(&t, PA_SAMPLE_S16LE, 2, 44100);              /* the core's default sample spec of a stock pulseaudio (the null sink itself runs at 48 kHz) */
    tsw_str(&t, G.sink_name);
    {
        char mon[160];

        snprintf(mon, sizeof(mon), "%s.monitor", G.sink_name);
        tsw_str(&t, mon);
    }
    tsw_u32(&t, 0x50415045u);                           /* the server's cookie */
    if (c->version >= 15)
        tsw_cmap(&t, stereo, 2);
    send_ts(c, &t);
}

static void cmd_stat(struct conn *c, u32 tag, struct pa_tsr *r)
{
    struct pa_tsw t;

    if (!tsr_eof(r)) {
        violation(c, "stat-parse");
        return;
    }
    if (!c->authorized) {
        send_error(c, tag, PA_ERR_ACCESS);
        return;
    }
    reply_new(&t, tag);
    tsw_u32(&t, 0);
    tsw_u32(&t, 0);
    tsw_u32(&t, (u32)G.blocks_total);
    tsw_u32(&t, (u32)(G.bytes_total & 0xFFFFFFFFu));
    tsw_u32(&t, 0);
    send_ts(c, &t);
}

static void cmd_lookup(struct conn *c, u32 command, u32 tag, struct pa_tsr *r)
{
    const char *name;
    struct pa_tsw t;
    char mon[160];

    if (tsr_str(r, &name) != 0 || !tsr_eof(r)) {
        violation(c, "lookup-parse");
        return;
    }
    if (!c->authorized) {
        send_error(c, tag, PA_ERR_ACCESS);
        return;
    }
    snprintf(mon, sizeof(mon), "%s.monitor", G.sink_name);
    if (name == NULL || *name == 0) {
        send_error(c, tag, PA_ERR_INVALID);
        return;
    }
    if (!(command == PA_COMMAND_LOOKUP_SINK ? (!strcmp(name, G.sink_name) || !strcmp(name, "@DEFAULT_SINK@")) : (!strcmp(name, mon) || !strcmp(name, "@DEFAULT_SOURCE@")))) {
        send_error(c, tag, PA_ERR_NOENTITY);
        return;
    }
    reply_new(&t, tag);
    tsw_u32(&t, command == PA_COMMAND_LOOKUP_SINK ? 0 : 0);
    send_ts(c, &t);
}

static int is_server_to_client(u32 cmd)
{
    switch (cmd) {
    case PA_COMMAND_REQUEST: case PA_COMMAND_OVERFLOW: case PA_COMMAND_UNDERFLOW: case PA_COMMAND_PLAYBACK_STREAM_KILLED: case PA_COMMAND_RECORD_STREAM_KILLED:
    case PA_COMMAND_SUBSCRIBE_EVENT: case PA_COMMAND_PLAYBACK_STREAM_SUSPENDED: case PA_COMMAND_RECORD_STREAM_SUSPENDED: case PA_COMMAND_PLAYBACK_STREAM_MOVED:
    case PA_COMMAND_RECORD_STREAM_MOVED: case PA_COMMAND_STARTED: case PA_COMMAND_PLAYBACK_STREAM_EVENT: case PA_COMMAND_RECORD_STREAM_EVENT:
    case PA_COMMAND_PLAYBACK_BUFFER_ATTR_CHANGED: case PA_COMMAND_RECORD_BUFFER_ATTR_CHANGED: case PA_COMMAND_REPLY: case PA_COMMAND_ERROR: case PA_COMMAND_TIMEOUT:
        return 1;
    default:
        return 0;
    }
}

/* commands a real server accepts and that are harmless here: acknowledged with an empty reply */
static int is_ack_only(u32 cmd)
{
    switch (cmd) {
    case PA_COMMAND_SUBSCRIBE: case PA_COMMAND_SET_SINK_VOLUME: case PA_COMMAND_SET_SINK_INPUT_VOLUME: case PA_COMMAND_SET_SOURCE_VOLUME: case PA_COMMAND_SET_SINK_MUTE:
    case PA_COMMAND_SET_SOURCE_MUTE: case PA_COMMAND_SET_DEFAULT_SINK: case PA_COMMAND_SET_DEFAULT_SOURCE: case PA_COMMAND_SET_PLAYBACK_STREAM_NAME:
    case PA_COMMAND_SET_RECORD_STREAM_NAME: case PA_COMMAND_SET_SINK_INPUT_MUTE: case PA_COMMAND_SUSPEND_SINK: case PA_COMMAND_SUSPEND_SOURCE:
    case PA_COMMAND_UPDATE_PLAYBACK_STREAM_PROPLIST: case PA_COMMAND_UPDATE_CLIENT_PROPLIST: case PA_COMMAND_REMOVE_PLAYBACK_STREAM_PROPLIST:
    case PA_COMMAND_REMOVE_CLIENT_PROPLIST: case PA_COMMAND_SET_SINK_PORT: case PA_COMMAND_SET_SOURCE_PORT: case PA_COMMAND_SET_SOURCE_OUTPUT_VOLUME:
    case PA_COMMAND_SET_SOURCE_OUTPUT_MUTE: case PA_COMMAND_SET_PORT_LATENCY_OFFSET: case PA_COMMAND_EXTENSION: case PA_COMMAND_REGISTER_MEMFD_SHMID:
    case PA_COMMAND_DISABLE_SRBCHANNEL: case PA_COMMAND_ENABLE_SRBCHANNEL:
        return 1;
    default:
        return 0;
    }
}

static void dispatch(struct conn *c, const u8 *pkt, size_t n)
{
    struct pa_tsr r;
    u32 cmd, tag;

    tsr_init(&r, pkt, n);
    if (tsr_u32(&r, &cmd) != 0 || tsr_u32(&r, &tag) != 0) {
        violation(c, "packet-header");
        return;
    }
    G.cmds++;
    if (cmd >= PA_COMMAND_MAX || is_server_to_client(cmd)) {
        violation(c, "command-not-for-a-server");
        return;
    }
    if (!c->authorized && cmd != PA_COMMAND_AUTH && cmd != PA_COMMAND_EXIT && cmd != PA_COMMAND_SET_CLIENT_NAME) {
        send_error(c, tag, PA_ERR_ACCESS);
        return;
    }
    switch (cmd) {
    case PA_COMMAND_AUTH: cmd_auth(c, tag, &r); break;
    case PA_COMMAND_SET_CLIENT_NAME: cmd_set_client_name(c, tag, &r); break;
    case PA_COMMAND_CREATE_PLAYBACK_STREAM: cmd_create_playback(c, tag, &r); break;
    case PA_COMMAND_DELETE_PLAYBACK_STREAM: cmd_delete_playback(c, tag, &r); break;
    case PA_COMMAND_DRAIN_PLAYBACK_STREAM: cmd_drain(c, tag, &r); break;
    case PA_COMMAND_CORK_PLAYBACK_STREAM: case PA_COMMAND_FLUSH_PLAYBACK_STREAM: case PA_COMMAND_TRIGGER_PLAYBACK_STREAM: case PA_COMMAND_PREBUF_PLAYBACK_STREAM:
        cmd_cork_etc(c, cmd, tag, &r);
        break;
    case PA_COMMAND_GET_PLAYBACK_LATENCY: cmd_playback_latency(c, tag, &r); break;
    case PA_COMMAND_SET_PLAYBACK_STREAM_BUFFER_ATTR: cmd_buffer_attr(c, tag, &r); break;
    case PA_COMMAND_UPDATE_PLAYBACK_STREAM_SAMPLE_RATE: cmd_update_rate(c, tag, &r); break;
    case PA_COMMAND_GET_SERVER_INFO: cmd_server_info(c, tag, &r); break;
    case PA_COMMAND_STAT: cmd_stat(c, tag, &r); break;
    case PA_COMMAND_LOOKUP_SINK: case PA_COMMAND_LOOKUP_SOURCE: cmd_lookup(c, cmd, tag, &r); break;
    case PA_COMMAND_EXIT:
        lg(c->id, "script", ",\"action\":\"client-exit\"");
        conn_close(c, "exit");
        break;
    default:
        if (is_ack_only(cmd)) {
            send_ack(c, tag);
        } else {
            G.unsupported++;
            lg(c->id, "unsupported", ",\"cmd\":%u", cmd);
            if (G.strict)
                violation(c, "unsupported-command");
            else
                send_error(c, tag, PA_ERR_NOTIMPLEMENTED);
        }
        break;
    }
}

/* ---- PCM blocks ------------------------------------------------------------------------------------------------------------------------------------------- */

static void send_garbage(struct conn *c)
{
    u8 d[64];
    struct pa_tsw t;

    G.garbage_done = 1;
    G.garbage_sent++;
    lg(c->id, "garbage", ",\"kind\":%d,\"bytes\":%llu", G.garbage_kind, (unsigned long long)G.bytes_total);
    switch (G.garbage_kind) {
    case GARB_PACKET:
        memset(&t, 0, sizeof(t));
        tsw_cmd(&t, PA_COMMAND_REPLY, 0x7f7f7f7fu);
        tsw_raw(&t, "\x01\x02\x03\x04\x05\x06", 6);
        send_ts(c, &t);
        break;
    case GARB_REPLY:
        send_ack(c, 0x6d6d6d6du);
        break;
    case GARB_ZERO:
        memset(d, 0, 20);
        conn_queue(c, d, 20);
        break;
    default:
        pa_put_desc(d, 0x7fffffffu, 0x11223344u, 0, 0xdeadbeefu);       /* length far past FRAME_SIZE_MAX, nonsense channel and flags */
        memset(d + 20, 0xA5, 32);
        conn_queue(c, d, 52);
        break;
    }
}

static void memblock(struct conn *c, u32 channel, s64 offset, u32 seek, const u8 *data, size_t len)
{
    struct stream *s = stream_find(c, channel);
    s64 skip = 0;

    if (s == NULL) {
        G.unknown_channel++;
        lg(c->id, "unknown-channel", ",\"channel\":%u", channel);
        return;
    }
    if (G.die_at == DIE_DATA)
        kill_self("die-at-data");
    if (len % s->frame != 0) {
        s->misaligned++;
        G.misaligned++;
        lg(c->id, "misaligned", ",\"stream\":%u,\"len\":%zu,\"frame\":%u", channel, len, s->frame);
        return;
    }
    if (G.pace == PACE_STALL && !c->stalled_done) {
        c->stalled_done = 1;
        c->stall_until = now_ns() + (u64)G.stall_ms * 1000000ull;
        lg(c->id, "script", ",\"action\":\"stall\",\"ms\":%u", G.stall_ms);
    }
    if (seek != PA_SEEK_RELATIVE || offset != 0) {
        if (seek == PA_SEEK_RELATIVE && offset > 0)
            skip = offset;
        else {
            s->seeks_other++;
            G.seeks_other++;
            lg(c->id, "seek", ",\"stream\":%u,\"mode\":%u,\"offset\":%lld", channel, seek, (long long)offset);
        }
    }
    if (!s->first_data_logged) {
        s->first_data_logged = 1;
        lg(c->id, "first_data", ",\"stream\":%u,\"len\":%zu,\"queue\":%lld,\"outstanding\":%lld", channel, len, (long long)qlen(s), (long long)s->requested);
    }
    s->blocks++;
    G.blocks_total++;
    if (skip > 0) {                                    /* a hole: silence */
        u8 zeros[4096];
        s64 left = skip;

        memset(zeros, 0, sizeof(zeros));
        while (left > 0) {
            size_t part = left > (s64)sizeof(zeros) ? sizeof(zeros) : (size_t)left;

            pa_sha256_update(&s->sha, zeros, part);
            if (s->rec_fd >= 0 && write(s->rec_fd, zeros, part) < 0)
                lg(c->id, "violation", ",\"what\":\"record-write\",\"errno\":%d", errno);
            left -= (s64)part;
        }
        s->silence_in += (u64)skip;
        G.silence_total += (u64)skip;
        s->windex += skip;
        s->bytes_in += (u64)skip;
    }
    if (qlen(s) + (s64)len > (s64)s->maxlength) {      /* memblockq can_push() failed: OVERFLOW, the data is dropped, the write index moves */
        struct pa_tsw t;

        s->overflows++;
        G.overflows++;
        tsw_cmd(&t, PA_COMMAND_OVERFLOW, PA_INVALID_INDEX);
        tsw_u32(&t, s->index);
        send_ts(c, &t);
        lg(c->id, "overflow", ",\"stream\":%u,\"queue\":%lld,\"len\":%zu,\"maxlength\":%u", channel, (long long)qlen(s), len, s->maxlength);
        s->windex += (s64)len;
        s->requested -= (s64)len;
        return;
    }
    pa_sha256_update(&s->sha, data, len);
    if (s->rec_fd >= 0) {
        size_t off = 0;

        while (off < len) {
            ssize_t w = write(s->rec_fd, data + off, len - off);

            if (w < 0 && errno == EINTR)
                continue;
            if (w <= 0) {
                lg(c->id, "violation", ",\"what\":\"record-write\",\"errno\":%d", errno);
                break;
            }
            off += (size_t)w;
        }
    }
    s->bytes_in += len;
    s->windex += (s64)len;
    s->requested -= (s64)len;
    G.bytes_total += len;
    if ((u64)qlen(s) > G.max_queue)
        G.max_queue = (u64)qlen(s);
    if (G.kill_after_bytes && G.bytes_total >= G.kill_after_bytes)
        kill_self("kill-after-bytes");
    if (G.garbage_after && !G.garbage_done && G.bytes_total >= G.garbage_after)
        send_garbage(c);
    request_bytes(c, s);                               /* handle_seek -> playback_stream_request_bytes */
    pump(c, s, now_ns());
}

/* ---- connections ------------------------------------------------------------------------------------------------------------------------------------------ */

static void conn_close(struct conn *c, const char *why)
{
    u32 i;

    if (!c->live)
        return;
    c->live = 0;
    lg(c->id, "closed", ",\"why\":\"%s\",\"streams\":%u", why, c->nstreams);
    for (i = 0; i < MAX_STREAMS_HARD; i++)
        if (c->streams[i] != NULL)
            stream_finish(c, c->streams[i], why);      /* the memory is released by conn_reap: callers may still hold the pointers */
    close(c->fd);
    c->fd = -1;
    G.conns_live--;
}

static void conn_reap(void)
{
    int i;

    for (i = 0; i < MAX_CONN; i++)
        if (G.conns[i] != NULL && !G.conns[i]->live) {
            u32 k;

            for (k = 0; k < MAX_STREAMS_HARD; k++)
                free(G.conns[i]->streams[k]);
            free(G.conns[i]->rx);
            free(G.conns[i]->tx);
            free(G.conns[i]);
            G.conns[i] = NULL;
        }
}

/* the complete frames of the receive buffer (stops early when a stall begins: the rest stays buffered until the stall ends) */
static void conn_process(struct conn *c)
{
    size_t pos = 0;

    while (c->live && c->rxn - pos >= 20) {
        const u8 *d = c->rx + pos;
        u32 length = pa_get32(d), channel = pa_get32(d + 4), flags = pa_get32(d + 16);
        s64 offset = (s64)(((u64)pa_get32(d + 8) << 32) | pa_get32(d + 12));

        if (c->stall_until && now_ns() < c->stall_until)
            break;
        if (length > PA_FRAME_SIZE_MAX) {
            violation(c, "frame-too-large");
            return;
        }
        if (flags & PA_FLAG_SHMMASK) {
            violation(c, "shm-frame-without-shm");
            return;
        }
        if (c->rxn - pos < 20u + length)
            break;
        if (channel == PA_INVALID_INDEX)
            dispatch(c, d + 20, length);
        else
            memblock(c, channel, offset, flags & PA_FLAG_SEEKMASK, d + 20, length);
        pos += 20u + length;
    }
    if (!c->live)
        return;
    if (pos) {
        memmove(c->rx, c->rx + pos, c->rxn - pos);
        c->rxn -= pos;
    }
}

static void conn_input(struct conn *c)
{
    while (c->live && !(c->stall_until && now_ns() < c->stall_until)) {
        ssize_t r;

        if (c->rxn == c->rxcap) {
            size_t cap = c->rxcap ? c->rxcap * 2 : 65536;
            u8 *b = realloc(c->rx, cap);

            if (b == NULL) {
                conn_close(c, "oom");
                return;
            }
            c->rx = b;
            c->rxcap = cap;
        }
        r = recv(c->fd, c->rx + c->rxn, c->rxcap - c->rxn, 0);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;
        if (r <= 0) {
            conn_close(c, r == 0 ? "eof" : "recv-error");
            return;
        }
        c->rxn += (size_t)r;
        conn_process(c);
    }
}

static void accept_one(void)
{
    int fd = accept(G.lfd, NULL, NULL), i, fl;
    struct conn *c;

    if (fd < 0)
        return;
    for (i = 0; i < MAX_CONN && G.conns[i] != NULL; i++)
        ;
    if (i == MAX_CONN) {
        close(fd);
        return;
    }
    fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    c = calloc(1, sizeof(*c));
    if (c == NULL) {
        close(fd);
        return;
    }
    c->fd = fd;
    c->live = 1;
    c->id = (int)++G.next_conn_id;
    c->client_index = (u32)c->id;
    c->version = 8;                                     /* a connection speaks protocol 8 until AUTH says more */
    c->authorized = !G.refuse_auth;
    G.conns[i] = c;
    G.conns_total++;
    G.conns_live++;
    lg(c->id, "accept", NULL);
}

static void log_stats(void)
{
    char buf[4096];
    u64 live_bytes = 0;
    int i;
    u32 k;

    for (i = 0; i < MAX_CONN; i++)
        if (G.conns[i] != NULL && G.conns[i]->live)
            for (k = 0; k < MAX_STREAMS_HARD; k++)
                if (G.conns[i]->streams[k] != NULL)
                    live_bytes += G.conns[i]->streams[k]->bytes_in;
    snprintf(buf, sizeof(buf),
             ",\"conns_total\":%llu,\"conns_live\":%llu,\"streams_created\":%llu,\"streams_live\":%llu,\"streams_deleted\":%llu,\"bytes_total\":%llu,\"live_bytes\":%llu,"
             "\"silence_total\":%llu,\"consumed_total\":%llu,\"blocks_total\":%llu,\"requests_sent\":%llu,\"request_bytes_total\":%llu,\"started_sent\":%llu,"
             "\"underflows\":%llu,\"overflows\":%llu,\"drains\":%llu,\"drain_acks\":%llu,\"corks\":%llu,\"flushes\":%llu,\"cmds\":%llu,\"auth_ok\":%llu,"
             "\"auth_refused\":%llu,\"violations\":%llu,\"unsupported\":%llu,\"garbage_sent\":%llu,\"misaligned\":%llu,\"unknown_channel\":%llu,\"seeks_other\":%llu,"
             "\"tx_overflows\":%llu,\"max_queue\":%llu,\"max_outstanding\":%llu,\"last_bytes\":%llu,\"last_sha256\":\"%s\",\"last_file\":\"%s\"",
             (unsigned long long)G.conns_total, (unsigned long long)G.conns_live, (unsigned long long)G.streams_created, (unsigned long long)G.streams_live,
             (unsigned long long)G.streams_deleted, (unsigned long long)G.bytes_total, (unsigned long long)live_bytes, (unsigned long long)G.silence_total,
             (unsigned long long)G.consumed_total, (unsigned long long)G.blocks_total, (unsigned long long)G.requests_sent, (unsigned long long)G.request_bytes_total,
             (unsigned long long)G.started_sent, (unsigned long long)G.underflows, (unsigned long long)G.overflows, (unsigned long long)G.drains,
             (unsigned long long)G.drain_acks, (unsigned long long)G.corks, (unsigned long long)G.flushes, (unsigned long long)G.cmds, (unsigned long long)G.auth_ok,
             (unsigned long long)G.auth_refused, (unsigned long long)G.violations, (unsigned long long)G.unsupported, (unsigned long long)G.garbage_sent,
             (unsigned long long)G.misaligned, (unsigned long long)G.unknown_channel, (unsigned long long)G.seeks_other, (unsigned long long)G.tx_overflows,
             (unsigned long long)G.max_queue, (unsigned long long)G.max_outstanding, (unsigned long long)G.last_bytes, G.last_sha, G.last_file);
    lg(-1, "stats", "%s", buf);
}

static void on_signal(int sig)
{
    if (sig == SIGUSR1)
        got_usr1 = 1;
    else
        got_term = 1;
}

/* ---- offline tools ----------------------------------------------------------------------------------------------------------------------------------------- */

static int tool_check_tone(const char *file, u64 frames)
{
    FILE *f = fopen(file, "rb");
    u8 *buf = NULL;
    size_t cap = 0, n = 0, got;
    struct pa_tone_check res;
    struct pa_sha256 sh;
    char hex[65], esc[600];

    if (f == NULL) {
        printf("{\"fixture\":\"pa_peer\",\"event\":\"check_tone\",\"ok\":false,\"error\":\"open: %s\"}\n", strerror(errno));
        return 1;
    }
    for (;;) {
        if (n == cap) {
            cap = cap ? cap * 2 : (1u << 20);
            buf = realloc(buf, cap);
            if (buf == NULL)
                return 2;
        }
        got = fread(buf + n, 1, cap - n, f);
        if (got == 0)
            break;
        n += got;
    }
    fclose(f);
    pa_tone_check(buf ? buf : (const u8 *)"", n, frames, &res);
    pa_sha256_init(&sh);
    pa_sha256_update(&sh, buf, n);
    pa_sha256_hex(&sh, hex);
    json_escape(file, esc, sizeof(esc));
    printf("{\"fixture\":\"pa_peer\",\"event\":\"check_tone\",\"ok\":%s,\"file\":\"%s\",\"bytes\":%llu,\"aligned\":%s,\"found\":%s,\"lead_frames\":%llu,\"trail_frames\":%llu,"
           "\"tone_frames\":%llu,\"expect_frames\":%llu,\"mismatch_frame\":%lld,\"sha256\":\"%s\"}\n",
           res.ok ? "true" : "false", esc, (unsigned long long)n, res.aligned ? "true" : "false", res.found ? "true" : "false", (unsigned long long)res.lead_frames,
           (unsigned long long)res.trail_frames, (unsigned long long)res.tone_frames, (unsigned long long)frames, (long long)res.mismatch_frame, hex);
    free(buf);
    return res.ok ? 0 : 1;
}

/* --approx: a diagnostic for a capture that went through a sample-format converter (PipeWire's F32 graph): where the tone starts (first frame whose left sample exceeds
 * a quarter of the amplitude, minus the tone's own rise), and the largest and mean absolute difference to the oracle over the tone's frames at the best of 64 nearby offsets. */
static int tool_approx_tone(const char *file, u64 frames)
{
    FILE *f = fopen(file, "rb");
    u8 *buf = NULL;
    size_t cap = 0, n = 0, got;
    u64 nframes, first = 0, k, i, best_off = 0, best_max = ~0ull, best_exact = 0;
    double best_mean = 0;
    int found = 0;
    u64 first_nz = ~0ull, nz = 0, mm_count = 0;
    int maxabs = 0;
    long long mm_first = -1, mm_last = -1;

    if (f == NULL) {
        {   /* where the differences are at the best offset: first / last mismatching frame (relative to the tone start) and how many */
        u64 mm = 0;

        mm_first = -1; mm_last = -1;
        if (found && best_max != ~0ull) {
            for (i = 0; i < frames && best_off + i < nframes; i++) {
                int16_t el, er, gl = (int16_t)(buf[4 * (best_off + i)] | (buf[4 * (best_off + i) + 1] << 8)), gr = (int16_t)(buf[4 * (best_off + i) + 2] | (buf[4 * (best_off + i) + 3] << 8));

                pa_tone_frame(i, &el, &er);
                if (gl != el || gr != er) {
                    if (mm_first < 0) mm_first = (long long)i;
                    mm_last = (long long)i;
                    mm++;
                }
            }
        }
        mm_count = mm;
    }
    printf("{\"fixture\":\"pa_peer\",\"event\":\"approx_tone\",\"ok\":false,\"error\":\"open: %s\"}\n", strerror(errno));
        return 1;
    }
    for (;;) {
        if (n == cap) {
            cap = cap ? cap * 2 : (1u << 20);
            buf = realloc(buf, cap);
            if (buf == NULL)
                return 2;
        }
        got = fread(buf + n, 1, cap - n, f);
        if (got == 0)
            break;
        n += got;
    }
    fclose(f);
    nframes = n / 4;
    for (i = 0; i < nframes; i++) {
        int16_t l = (int16_t)(buf[4 * i] | (buf[4 * i + 1] << 8)), r = (int16_t)(buf[4 * i + 2] | (buf[4 * i + 3] << 8));
        int al = l < 0 ? -l : l, ar = r < 0 ? -r : r;

        if (al > maxabs) maxabs = al;
        if (ar > maxabs) maxabs = ar;
        if (al || ar) {
            nz++;
            if (first_nz == ~0ull) first_nz = i;
        }
    }
    for (i = 0; i < nframes; i++) {
        int16_t l = (int16_t)(buf[4 * i] | (buf[4 * i + 1] << 8));

        if (l > PA_TONE_AMP / 4 || l < -PA_TONE_AMP / 4) {
            first = i;
            found = 1;
            break;
        }
    }
    if (found && frames > 0 && first + frames <= nframes + 64) {
        for (k = first > 64 ? first - 64 : 0; k < first + 8 && k + frames <= nframes; k++) {
            u64 mx = 0, exact = 0, sum = 0;

            for (i = 0; i < frames; i++) {
                int16_t el, er, gl = (int16_t)(buf[4 * (k + i)] | (buf[4 * (k + i) + 1] << 8)), gr = (int16_t)(buf[4 * (k + i) + 2] | (buf[4 * (k + i) + 3] << 8));
                u64 dl, dr;

                pa_tone_frame(i, &el, &er);
                dl = (u64)(gl > el ? gl - el : el - gl);
                dr = (u64)(gr > er ? gr - er : er - gr);
                if (dl > mx) mx = dl;
                if (dr > mx) mx = dr;
                sum += dl + dr;
                exact += dl == 0 && dr == 0;
            }
            if (mx < best_max || (mx == best_max && exact > best_exact)) {
                best_max = mx;
                best_off = k;
                best_exact = exact;
                best_mean = (double)sum / (double)(2 * frames);
            }
        }
    }
    printf("{\"fixture\":\"pa_peer\",\"event\":\"approx_tone\",\"ok\":%s,\"bytes\":%llu,\"first_loud_frame\":%llu,\"best_offset\":%llu,\"max_abs_diff\":%lld,"
           "\"mean_abs_diff\":%.4f,\"exact_frames\":%llu,\"expect_frames\":%llu,\"max_abs_sample\":%d,\"nonzero_frames\":%llu,\"first_nonzero_frame\":%lld,\"mismatch_frames\":%llu,\"mismatch_first\":%lld,\"mismatch_last\":%lld}\n",
           found && best_max != ~0ull ? "true" : "false", (unsigned long long)n, (unsigned long long)first, (unsigned long long)best_off,
           best_max == ~0ull ? -1ll : (long long)best_max, best_mean, (unsigned long long)best_exact, (unsigned long long)frames, maxabs,
           (unsigned long long)nz, first_nz == ~0ull ? -1ll : (long long)first_nz, (unsigned long long)mm_count, mm_first, mm_last);
    free(buf);
    return found ? 0 : 1;
}

static int tool_write_tone(const char *file, int wav)
{
    FILE *f = fopen(file, "wb");
    static u8 pcm[PA_TONE_BYTES];
    u8 h[44];

    if (f == NULL) {
        perror(file);
        return 1;
    }
    pa_tone_fill(pcm, 0, PA_TONE_FRAMES);
    if (wav) {
        pa_wav_header(h, PA_TONE_BYTES);
        fwrite(h, 1, 44, f);
    }
    fwrite(pcm, 1, PA_TONE_BYTES, f);
    return fclose(f) != 0;
}

static void usage(void)
{
    fprintf(stderr, "usage: pa_peer --listen PATH [--log FILE] [--record DIR] [--pace realtime|fast|stall:MS] [--kill-after-bytes N] [--kill-after-played N]\n"
                    "       [--die-at auth|create|data|drain|delete] [--garbage-after N[,kind]] [--refuse-auth] [--no-reply what] [--underflow-at N[,MS]] [--killed-at N]\n"
                    "       [--suspend-at N[,MS]] [--move-at N] [--sink-latency-us N] [--sink-name NAME] [--tick-ms N] [--strict] [--max-streams N] [--mode OCTAL]\n"
                    "       pa_peer --check-tone FILE [--frames N] | --write-wav FILE | --write-raw FILE | --tone-sha256\n");
    exit(2);
}

int main(int argc, char **argv)
{
    int a;
    const char *check = NULL, *wav = NULL, *raw = NULL;
    int approx = 0;
    u64 frames = PA_TONE_FRAMES;
    struct sockaddr_un un;
    struct sigaction sa;
    char tmp[512];

    G.sink_name = "lkl";
    G.underflow_pause_ms = 100;
    G.suspend_ms = 200;
    for (a = 1; a < argc; a++) {
        const char *o = argv[a];
        int more = a + 1 < argc;

        if (more && !strcmp(o, "--listen")) {
            G.listen_path = argv[++a];
        } else if (more && !strcmp(o, "--log")) {
            G.logfile = argv[++a];
        } else if (more && !strcmp(o, "--record")) {
            G.record_dir = argv[++a];
        } else if (more && !strcmp(o, "--mode")) {
            G.mode = (u32)strtoul(argv[++a], NULL, 8);
        } else if (more && !strcmp(o, "--sink-name")) {
            G.sink_name = argv[++a];
        } else if (more && !strcmp(o, "--tick-ms")) {
            G.tick_ms = (u32)strtoul(argv[++a], NULL, 0);
            if (G.tick_ms == 0)
                G.tick_ms = 1;
        } else if (more && !strcmp(o, "--pace")) {
            const char *v = argv[++a];

            if (!strcmp(v, "realtime"))
                G.pace = PACE_REALTIME;
            else if (!strcmp(v, "fast"))
                G.pace = PACE_FAST;
            else if (!strncmp(v, "stall:", 6)) {
                G.pace = PACE_STALL;
                G.stall_ms = (u32)strtoul(v + 6, NULL, 0);
            } else
                usage();
        } else if (more && !strcmp(o, "--kill-after-bytes")) {
            G.kill_after_bytes = strtoull(argv[++a], NULL, 0);
        } else if (more && !strcmp(o, "--kill-after-played")) {
            G.kill_after_played = strtoull(argv[++a], NULL, 0);
        } else if (more && !strcmp(o, "--die-at")) {
            const char *v = argv[++a];

            G.die_at = !strcmp(v, "auth") ? DIE_AUTH : !strcmp(v, "create") ? DIE_CREATE : !strcmp(v, "data") ? DIE_DATA : !strcmp(v, "drain") ? DIE_DRAIN :
                       !strcmp(v, "delete") ? DIE_DELETE : -1;
            if (G.die_at < 0)
                usage();
        } else if (more && !strcmp(o, "--garbage-after")) {
            char *comma;

            snprintf(tmp, sizeof(tmp), "%s", argv[++a]);
            comma = strchr(tmp, ',');
            if (comma != NULL) {
                *comma++ = 0;
                G.garbage_kind = !strcmp(comma, "frame") ? GARB_FRAME : !strcmp(comma, "packet") ? GARB_PACKET : !strcmp(comma, "reply") ? GARB_REPLY :
                                 !strcmp(comma, "zero") ? GARB_ZERO : -1;
                if (G.garbage_kind < 0)
                    usage();
            }
            G.garbage_after = strtoull(tmp, NULL, 0);
            if (G.garbage_after == 0)
                G.garbage_after = 1;
        } else if (!strcmp(o, "--refuse-auth")) {
            G.refuse_auth = 1;
        } else if (more && !strcmp(o, "--no-reply")) {
            const char *v = argv[++a];

            G.no_reply |= !strcmp(v, "auth") ? NR_AUTH : !strcmp(v, "create") ? NR_CREATE : !strcmp(v, "name") ? NR_NAME : !strcmp(v, "drain") ? NR_DRAIN :
                          !strcmp(v, "delete") ? NR_DELETE : !strcmp(v, "all") ? (NR_AUTH | NR_CREATE | NR_NAME | NR_DRAIN | NR_DELETE) : 0;
            if (!strcmp(v, "auth") + !strcmp(v, "create") + !strcmp(v, "name") + !strcmp(v, "drain") + !strcmp(v, "delete") + !strcmp(v, "all") == 0)
                usage();
        } else if (more && (!strcmp(o, "--underflow-at") || !strcmp(o, "--suspend-at"))) {
            char *comma;

            snprintf(tmp, sizeof(tmp), "%s", argv[++a]);
            comma = strchr(tmp, ',');
            if (comma != NULL)
                *comma++ = 0;
            if (!strcmp(o, "--underflow-at")) {
                G.underflow_at = strtoull(tmp, NULL, 0);
                if (comma != NULL)
                    G.underflow_pause_ms = strtoull(comma, NULL, 0);
            } else {
                G.suspend_at = strtoull(tmp, NULL, 0);
                if (comma != NULL)
                    G.suspend_ms = strtoull(comma, NULL, 0);
            }
        } else if (more && !strcmp(o, "--killed-at")) {
            G.killed_at = strtoull(argv[++a], NULL, 0);
        } else if (more && !strcmp(o, "--move-at")) {
            G.move_at = strtoull(argv[++a], NULL, 0);
        } else if (more && !strcmp(o, "--sink-max-latency-us")) {
            G.sink_max_latency_us = strtoull(argv[++a], NULL, 0);
        } else if (more && !strcmp(o, "--sink-latency-us")) {
            G.sink_latency_override = (int64_t)strtoull(argv[++a], NULL, 0);
        } else if (!strcmp(o, "--strict")) {
            G.strict = 1;
        } else if (more && !strcmp(o, "--max-streams")) {
            G.max_streams = (u32)strtoul(argv[++a], NULL, 0);
            if (G.max_streams > MAX_STREAMS_HARD)
                G.max_streams = MAX_STREAMS_HARD;
        } else if (more && !strcmp(o, "--check-tone")) {
            check = argv[++a];
        } else if (!strcmp(o, "--approx")) {
            approx = 1;
        } else if (more && !strcmp(o, "--frames")) {
            frames = strtoull(argv[++a], NULL, 0);
        } else if (more && !strcmp(o, "--write-wav")) {
            wav = argv[++a];
        } else if (more && !strcmp(o, "--write-raw")) {
            raw = argv[++a];
        } else if (!strcmp(o, "--tone-sha256")) {
            static u8 pcm[PA_TONE_BYTES];
            struct pa_sha256 sh;
            char hex[65];

            pa_tone_fill(pcm, 0, PA_TONE_FRAMES);
            pa_sha256_init(&sh);
            pa_sha256_update(&sh, pcm, sizeof(pcm));
            pa_sha256_hex(&sh, hex);
            printf("%s\n", hex);
            return 0;
        } else {
            usage();
        }
    }
    if (check != NULL)
        return approx ? tool_approx_tone(check, frames) : tool_check_tone(check, frames);
    if (wav != NULL)
        return tool_write_tone(wav, 1);
    if (raw != NULL)
        return tool_write_tone(raw, 0);
    if (G.listen_path == NULL)
        usage();
    if (G.logfile != NULL) {
        G.log = fopen(G.logfile, "w");
        if (G.log == NULL) {
            perror(G.logfile);
            return 1;
        }
    }
    G.start_ms = now_ms();
    G.start_ns = now_ns();
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    if (strlen(G.listen_path) >= sizeof(un.sun_path)) {
        fprintf(stderr, "socket path too long\n");
        return 1;
    }
    strcpy(un.sun_path, G.listen_path);
    {
        char dir[512], *slash, *p;

        snprintf(dir, sizeof(dir), "%s", G.listen_path);
        slash = strrchr(dir, '/');
        if (slash != NULL && slash != dir) {
            *slash = 0;
            for (p = dir + 1; ; p++) {                  /* mkdir -p */
                char save = *p;

                if (save == '/' || save == 0) {
                    *p = 0;
                    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
                        perror(dir);
                        return 1;
                    }
                    *p = save;
                }
                if (save == 0)
                    break;
            }
        }
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    unlink(G.listen_path);
    G.lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (G.lfd < 0 || bind(G.lfd, (struct sockaddr *)&un, sizeof(un)) != 0 || listen(G.lfd, 64) != 0) {
        perror(G.listen_path);
        return 1;
    }
    fcntl(G.lfd, F_SETFL, fcntl(G.lfd, F_GETFL, 0) | O_NONBLOCK);
    chmod(G.listen_path, (mode_t)G.mode);
    printf("{\"fixture\":\"pa_peer\",\"event\":\"listening\",\"path\":\"%s\",\"pid\":%ld,\"pace\":%d,\"protocol\":%u}\n", G.listen_path, (long)getpid(), G.pace, PA_PROTOCOL_VERSION);
    fflush(stdout);
    lg(-1, "listening", ",\"pid\":%ld", (long)getpid());
    while (!got_term) {
        struct pollfd pfd[MAX_CONN + 1];
        int owner[MAX_CONN + 1], n = 0, i, timeout_ms = 100;
        u64 now = now_ns();

        if (got_usr1) {
            got_usr1 = 0;
            log_stats();
        }
        pfd[n].fd = G.lfd;
        pfd[n].events = POLLIN;
        owner[n++] = -1;
        for (i = 0; i < MAX_CONN; i++) {
            struct conn *c = G.conns[i];
            u32 k;

            if (c == NULL || !c->live)
                continue;
            pfd[n].fd = c->fd;
            pfd[n].events = (c->stall_until && now < c->stall_until) ? 0 : POLLIN;
            if (c->txoff < c->txn)
                pfd[n].events |= POLLOUT;
            owner[n++] = i;
            for (k = 0; k < MAX_STREAMS_HARD; k++) {
                struct stream *s = c->streams[k];

                if (s != NULL && s->live && !s->corked && (qlen(s) > 0 || s->drain_request || s->suspended))
                    timeout_ms = (int)G.tick_ms < timeout_ms ? (int)G.tick_ms : timeout_ms;
            }
            if (c->stall_until && now < c->stall_until) {
                u64 left = (c->stall_until - now) / 1000000ull + 1;

                if ((u64)timeout_ms > left)
                    timeout_ms = (int)left;
            }
        }
        if (poll(pfd, (nfds_t)n, timeout_ms) < 0 && errno != EINTR)
            break;
        now = now_ns();
        for (i = 0; i < n; i++) {
            struct conn *c;

            if (pfd[i].revents == 0)
                continue;
            if (owner[i] < 0) {
                accept_one();
                continue;
            }
            c = G.conns[owner[i]];
            if (c == NULL || !c->live)
                continue;
            if (pfd[i].revents & POLLOUT)
                if (conn_flush(c) != 0) {
                    conn_close(c, "send-error");
                    continue;
                }
            if (pfd[i].revents & (POLLIN | POLLHUP | POLLERR))
                conn_input(c);
        }
        for (i = 0; i < MAX_CONN; i++) {
            struct conn *c = G.conns[i];
            u32 k;

            if (c == NULL || !c->live)
                continue;
            if (c->stall_until && now >= c->stall_until) {
                c->stall_until = 0;
                conn_process(c);                        /* what piled up while the peer was not reading */
                if (!c->live)
                    continue;
            }
            for (k = 0; k < MAX_STREAMS_HARD && c->live; k++) {
                struct stream *s = c->streams[k];

                if (s != NULL && s->live)
                    pump(c, s, now_ns());
            }
        }
        conn_reap();
    }
    {
        int i;

        for (i = 0; i < MAX_CONN; i++)
            if (G.conns[i] != NULL && G.conns[i]->live)
                conn_close(G.conns[i], "term");
        conn_reap();
    }
    log_stats();
    unlink(G.listen_path);
    return 0;
}
