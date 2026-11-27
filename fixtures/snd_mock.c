/*
 * snd_mock.c - test-only LD_PRELOAD shim that gives fixtures/snd_probe.c (built dynamically for this test) a fake ALSA PCM on a workstation without a sound card:
 * `open("/dev/snd/pcmC0D0p")` returns a descriptor whose SNDRV_PCM_IOCTL_* are answered here.  It models what the probe relies on, nothing more:
 *   a playback PCM that does S16_LE / 48000 / 2 only (everything else is EINVAL), RW_INTERLEAVED, period and buffer as asked (at least 16 frames, buffer = 2..256 periods),
 *   a ring that drains at real time once the stream runs (explicit START, or the start threshold reached), blocking writes, XRUN when the ring ran dry (EPIPE until PREPARE),
 *   DRAIN waiting for the ring, DROP -> SETUP, HW_FREE -> OPEN; every written frame is appended to $SND_MOCK_PCM (truncated by PREPARE);
 *   "the server is down": while the file $SND_MOCK_DOWN exists PREPARE, START, WRITEI_FRAMES and DRAIN fail with EIO (what the core's device does when its PulseAudio peer is gone).
 * Also /proc/asound/{cards,pcm,devices} (open() of those paths returns fake text).  Build: cc -shared -fPIC -o snd_mock.so snd_mock.c -ldl
 *
 * With $SND_MOCK_PA=SOCKET the PCM is backed by a miniature of the core's device (core/dev/dev_snd*.c) instead of a bare ring: PREPARE connects to the PulseAudio
 * server at SOCKET and creates a playback stream (AUTH 35, SET_CLIENT_NAME, CREATE_PLAYBACK_STREAM with tlength = the ALSA buffer, minreq = prebuf = the period, maxlength = twice the
 * buffer), a write is a memblock stream limited by the server's REQUEST credit (a write blocks when there is none, which paces the application like the real device), DRAIN sends
 * DRAIN_PLAYBACK_STREAM, HW_FREE / close wait (briefly) for the drain acknowledgement and DELETE the stream.  A lost server (EOF, error, a malformed frame, PLAYBACK_STREAM_KILLED) or
 * an UNDERFLOW while running is an XRUN; PREPARE reconnects, and fails with EIO while the server is down.  $SND_MOCK_STATS (a file) receives one JSON line of this process's counters
 * (the names of struct lkl_snd_stats) when the PCM is closed.  This is what lets the whole of scripts/core-snd.py run on a workstation (fixtures/snd_gate_local.py).
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sound/asound.h>

#include "pa_proto.h"

#define RATE 48000u

static int fake_fd = -1;
static int state;
static unsigned period, buffer, start_threshold;
static uint64_t written, t_start_ns;
static int started;
static FILE *out;

static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int down(void)
{
    const char *p = getenv("SND_MOCK_DOWN");

    return p != NULL && access(p, F_OK) == 0;
}

static uint64_t consumed(void)
{
    uint64_t c;

    if (!started)
        return 0;
    c = (now_ns() - t_start_ns) * RATE / 1000000000ull;
    return c < written ? c : written;
}

/* the lazily evaluated state machine: RUNNING with an empty ring is an XRUN */
static void update(void)
{
    if (state == SNDRV_PCM_STATE_RUNNING && started && consumed() >= written)
        state = SNDRV_PCM_STATE_XRUN;
}

static int mask_has(const struct snd_mask *m, unsigned v)
{
    return (m->bits[v >> 5] >> (v & 31)) & 1u;
}

static void mask_only(struct snd_mask *m, unsigned v)
{
    memset(m, 0, sizeof(*m));
    m->bits[v >> 5] |= 1u << (v & 31);
}

static int iv_overlap(const struct snd_interval *i, unsigned lo, unsigned hi)
{
    return !(i->max < lo || i->min > hi);
}

static void iv_set(struct snd_interval *i, unsigned lo, unsigned hi)
{
    i->min = lo;
    i->max = hi;
    i->openmin = i->openmax = 0;
    i->integer = lo == hi;
}

static int hw(struct snd_pcm_hw_params *p, int params)
{
    struct snd_interval *per = &p->intervals[SNDRV_PCM_HW_PARAM_PERIOD_SIZE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
    struct snd_interval *buf = &p->intervals[SNDRV_PCM_HW_PARAM_BUFFER_SIZE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
    unsigned pf, bf;

    if (!mask_has(&p->masks[SNDRV_PCM_HW_PARAM_ACCESS - SNDRV_PCM_HW_PARAM_FIRST_MASK], SNDRV_PCM_ACCESS_RW_INTERLEAVED) ||
        !mask_has(&p->masks[SNDRV_PCM_HW_PARAM_FORMAT - SNDRV_PCM_HW_PARAM_FIRST_MASK], SNDRV_PCM_FORMAT_S16_LE) ||
        !iv_overlap(&p->intervals[SNDRV_PCM_HW_PARAM_CHANNELS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], 2, 2) ||
        !iv_overlap(&p->intervals[SNDRV_PCM_HW_PARAM_RATE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], RATE, RATE))
        return -EINVAL;
    if (!iv_overlap(per, 16, 262144) || !iv_overlap(buf, 32, 262144))
        return -EINVAL;
    pf = per->min < 16 ? 4800 : per->min;                        /* the first choice: what was asked for, else 100 ms */
    bf = buf->min < 32 ? pf * 4 : buf->min;
    if (!params) {                                               /* refine: the ranges */
        mask_only(&p->masks[SNDRV_PCM_HW_PARAM_ACCESS - SNDRV_PCM_HW_PARAM_FIRST_MASK], SNDRV_PCM_ACCESS_RW_INTERLEAVED);
        mask_only(&p->masks[SNDRV_PCM_HW_PARAM_FORMAT - SNDRV_PCM_HW_PARAM_FIRST_MASK], SNDRV_PCM_FORMAT_S16_LE);
        iv_set(&p->intervals[SNDRV_PCM_HW_PARAM_CHANNELS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], 2, 2);
        iv_set(&p->intervals[SNDRV_PCM_HW_PARAM_RATE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], RATE, RATE);
        iv_set(per, per->min > 16 ? per->min : 16, per->max < 262144 ? per->max : 262144);
        iv_set(buf, buf->min > 32 ? buf->min : 32, buf->max < 262144 ? buf->max : 262144);
        iv_set(&p->intervals[SNDRV_PCM_HW_PARAM_PERIOD_BYTES - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], 64, 1u << 20);
        iv_set(&p->intervals[SNDRV_PCM_HW_PARAM_PERIODS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], 2, 256);
        iv_set(&p->intervals[SNDRV_PCM_HW_PARAM_BUFFER_BYTES - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], 128, 1u << 20);
        return 0;
    }
    if (bf % pf != 0 || bf / pf < 2 || bf / pf > 256 || bf * 4u > (1u << 20))
        return -EINVAL;
    period = pf;
    buffer = bf;
    mask_only(&p->masks[SNDRV_PCM_HW_PARAM_ACCESS - SNDRV_PCM_HW_PARAM_FIRST_MASK], SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    mask_only(&p->masks[SNDRV_PCM_HW_PARAM_FORMAT - SNDRV_PCM_HW_PARAM_FIRST_MASK], SNDRV_PCM_FORMAT_S16_LE);
    iv_set(&p->intervals[SNDRV_PCM_HW_PARAM_CHANNELS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], 2, 2);
    iv_set(&p->intervals[SNDRV_PCM_HW_PARAM_RATE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], RATE, RATE);
    iv_set(per, pf, pf);
    iv_set(buf, bf, bf);
    iv_set(&p->intervals[SNDRV_PCM_HW_PARAM_PERIODS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], bf / pf, bf / pf);
    state = SNDRV_PCM_STATE_SETUP;
    return 0;
}

static void begin_run(void)
{
    if (!started) {
        started = 1;
        t_start_ns = now_ns();
    }
    state = SNDRV_PCM_STATE_RUNNING;
}

/* ---- the PulseAudio-backed device ---------------------------------------------------------------------------------------------------------------------- */

static const char *pa_path;                       /* $SND_MOCK_PA, resolved at first use */
static int pa_fd = -1, pa_stream_ok, pa_lost, pa_underflow, pa_dirty, pa_drain_sent, pa_drain_acked, pa_checked;
static uint32_t pa_next_tag = 1, pa_channel, pa_drain_tag;
static int64_t pa_credit;
static uint8_t pa_rx[70000];
static size_t pa_rxn;
static uint8_t *hold;                             /* PCM written while PREPARED (the ring before START) */
static uint64_t hold_frames;
static struct { uint64_t pa_bytes_out, pa_streams_created, pa_streams_lost, tx_io_err, pa_underflows, pa_requests, pa_connect_failures, pa_connects; } cnt;
static uint32_t reply_tag = 0xFFFFFFFFu, reply_cmd;
static uint8_t reply_buf[8192];
static size_t reply_len;

static uint64_t mono_ms(void)
{
    return now_ns() / 1000000ull;
}

static void pa_mark_lost(void)
{
    if (!pa_lost && pa_stream_ok)
        cnt.pa_streams_lost++;
    pa_lost = 1;
}

/* read what is there for up to `ms` and handle every complete frame */
static void pa_pump(int ms)
{
    struct pollfd pf;
    ssize_t n;

    if (pa_fd < 0 || pa_lost)
        return;
    pf.fd = pa_fd;
    pf.events = POLLIN;
    if (poll(&pf, 1, ms) > 0) {
        n = recv(pa_fd, pa_rx + pa_rxn, sizeof(pa_rx) - pa_rxn, MSG_DONTWAIT);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
            pa_mark_lost();
            return;
        }
        if (n > 0)
            pa_rxn += (size_t)n;
    }
    while (pa_rxn >= 20) {
        uint32_t len = pa_get32(pa_rx), channel = pa_get32(pa_rx + 4), flags = pa_get32(pa_rx + 16);
        struct pa_tsr r;
        uint32_t cmd = 0, tag = 0, idx = 0, v = 0;

        if (len > 8192 || len < 10 || flags != 0 || pa_get32(pa_rx + 8) != 0 || pa_get32(pa_rx + 12) != 0 || channel != PA_INVALID_INDEX) {
            pa_mark_lost();                       /* the core's client treats every such frame as a protocol violation */
            return;
        }
        if (pa_rxn < 20u + len)
            break;
        tsr_init(&r, pa_rx + 20, len);
        if (tsr_u32(&r, &cmd) || tsr_u32(&r, &tag)) {
            pa_mark_lost();
            return;
        }
        if (cmd == PA_COMMAND_REPLY || cmd == PA_COMMAND_ERROR) {
            reply_cmd = cmd;
            reply_tag = tag;
            reply_len = len < sizeof(reply_buf) ? len : sizeof(reply_buf);
            memcpy(reply_buf, pa_rx + 20, reply_len);
            if (pa_drain_sent && tag == pa_drain_tag)
                pa_drain_acked = 1;
            else if (tag != pa_next_tag - 1 && !pa_drain_sent)
                pa_mark_lost();                   /* an unexpected reply */
        } else if (cmd == PA_COMMAND_REQUEST) {
            if (tsr_u32(&r, &idx) == 0 && tsr_u32(&r, &v) == 0 && idx == pa_channel) {
                pa_credit += v;
                cnt.pa_requests++;
            } else {
                pa_mark_lost();
            }
        } else if (cmd == PA_COMMAND_UNDERFLOW) {
            pa_underflow = 1;
            cnt.pa_underflows++;
        } else if (cmd == PA_COMMAND_PLAYBACK_STREAM_KILLED) {
            pa_mark_lost();
        }
        memmove(pa_rx, pa_rx + 20 + len, pa_rxn - 20 - len);
        pa_rxn -= 20 + len;
        if (pa_lost)
            return;
    }
}

static int pa_send(const void *data, size_t n)
{
    const uint8_t *p = data;
    uint64_t deadline = mono_ms() + 5000;

    while (n && !pa_lost) {
        ssize_t r = send(pa_fd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);

        if (r > 0) {
            p += r;
            n -= (size_t)r;
            continue;
        }
        if (r < 0 && (errno == EAGAIN || errno == EINTR)) {
            struct pollfd pf = { pa_fd, POLLOUT, 0 };

            if (mono_ms() > deadline) {
                pa_mark_lost();
                return -1;
            }
            poll(&pf, 1, 50);
            pa_pump(0);
            continue;
        }
        pa_mark_lost();
        return -1;
    }
    return pa_lost ? -1 : 0;
}

static int pa_send_cmd(const struct pa_tsw *t)
{
    uint8_t d[20];

    pa_put_desc(d, (uint32_t)t->n, PA_INVALID_INDEX, 0, 0);
    return pa_send(d, 20) || pa_send(t->d, t->n) ? -1 : 0;
}

/* waits for the REPLY to `tag`: 0, or -1 (error reply, loss, 5 s without one) */
static int pa_wait_reply(uint32_t tag)
{
    uint64_t deadline = mono_ms() + 5000;

    reply_tag = 0xFFFFFFFFu;
    while (!pa_lost && mono_ms() < deadline) {
        pa_pump(50);
        if (reply_tag == tag)
            return reply_cmd == PA_COMMAND_REPLY ? 0 : -1;
    }
    pa_mark_lost();
    return -1;
}

static void pa_close_conn(void)
{
    if (pa_fd >= 0)
        close(pa_fd);
    pa_fd = -1;
    pa_stream_ok = 0;
    pa_lost = 0;
    pa_underflow = 0;
    pa_dirty = pa_drain_sent = pa_drain_acked = 0;
    pa_credit = 0;
    pa_rxn = 0;
}

/* RELEASE: a stream that was written to is drained first (the tail of a clip is not cut), then deleted */
static void pa_release(void)
{
    if (pa_fd < 0)
        return;
    if (pa_stream_ok && !pa_lost) {
        struct pa_tsw t;

        if (pa_dirty && !pa_drain_sent) {
            tsw_cmd(&t, PA_COMMAND_DRAIN_PLAYBACK_STREAM, pa_drain_tag = pa_next_tag++);
            tsw_u32(&t, pa_channel);
            pa_drain_sent = 1;
            pa_send_cmd(&t);
        }
        if (pa_drain_sent) {
            uint64_t deadline = mono_ms() + 6000;

            while (!pa_drain_acked && !pa_lost && mono_ms() < deadline)
                pa_pump(50);
        }
        if (!pa_lost) {
            tsw_cmd(&t, PA_COMMAND_DELETE_PLAYBACK_STREAM, pa_next_tag++);
            tsw_u32(&t, pa_channel);
            pa_send_cmd(&t);
        }
    }
    pa_close_conn();
}

static int pa_connect_stream(void)
{
    struct sockaddr_un un;
    struct pa_tsw t;
    struct pa_tsr r;
    uint8_t cookie[PA_COOKIE_LENGTH], map[2] = { 1, 2 };
    uint32_t tag, missing = 0, sink_input = 0;

    pa_close_conn();
    pa_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    snprintf(un.sun_path, sizeof(un.sun_path), "%s", pa_path);
    if (pa_fd < 0 || connect(pa_fd, (struct sockaddr *)&un, sizeof(un)) != 0) {
        cnt.pa_connect_failures++;
        pa_close_conn();
        return -EIO;
    }
    cnt.pa_connects++;
    fcntl(pa_fd, F_SETFL, fcntl(pa_fd, F_GETFL, 0) | O_NONBLOCK);
    memset(cookie, 0, sizeof(cookie));
    tsw_cmd(&t, PA_COMMAND_AUTH, tag = pa_next_tag++);
    tsw_u32(&t, PA_PROTOCOL_VERSION);
    tsw_arb(&t, cookie, sizeof(cookie));
    if (pa_send_cmd(&t) || pa_wait_reply(tag))
        goto fail;
    tsw_cmd(&t, PA_COMMAND_SET_CLIENT_NAME, tag = pa_next_tag++);
    tsw_pl_begin(&t);
    tsw_pl_str(&t, "application.name", "LKL virtio-snd");
    tsw_pl_str(&t, "application.id", "org.lkl.virtio-snd");
    tsw_pl_end(&t);
    if (pa_send_cmd(&t) || pa_wait_reply(tag))
        goto fail;
    tsw_cmd(&t, PA_COMMAND_CREATE_PLAYBACK_STREAM, tag = pa_next_tag++);
    tsw_ss(&t, PA_SAMPLE_S16LE, 2, 48000);
    tsw_cmap(&t, map, 2);
    tsw_u32(&t, PA_INVALID_INDEX);
    tsw_str(&t, NULL);
    tsw_u32(&t, 2 * buffer * 4);
    tsw_bool(&t, 0);
    tsw_u32(&t, buffer * 4);
    tsw_u32(&t, period * 4);
    tsw_u32(&t, period * 4);
    tsw_u32(&t, 0);
    tsw_cvol(&t, 2, PA_VOLUME_NORM);
    tsw_bool(&t, 0); tsw_bool(&t, 0); tsw_bool(&t, 0); tsw_bool(&t, 0); tsw_bool(&t, 0); tsw_bool(&t, 0); tsw_bool(&t, 0);
    tsw_bool(&t, 0);
    tsw_bool(&t, 0);
    tsw_pl_begin(&t);
    tsw_pl_str(&t, "media.name", "LKL virtio-snd playback");
    tsw_pl_str(&t, "media.role", "music");
    tsw_pl_end(&t);
    tsw_bool(&t, 0); tsw_bool(&t, 0);
    tsw_bool(&t, 0); tsw_bool(&t, 0); tsw_bool(&t, 0);
    tsw_bool(&t, 0);
    tsw_bool(&t, 0);
    tsw_u8(&t, 0);
    if (pa_send_cmd(&t) || pa_wait_reply(tag))
        goto fail;
    tsr_init(&r, reply_buf, reply_len);
    {
        uint32_t c, c2;

        if (tsr_u32(&r, &c) || tsr_u32(&r, &c2))   /* command, tag */
            goto fail;
    }
    if (tsr_u32(&r, &pa_channel) || tsr_u32(&r, &sink_input) || tsr_u32(&r, &missing))
        goto fail;
    pa_credit = missing;
    pa_stream_ok = 1;
    cnt.pa_streams_created++;
    return 0;
fail:
    cnt.pa_connect_failures++;
    pa_close_conn();
    return -EIO;
}

/* all of `n` bytes into the stream, as the server's credit allows; 0 or -EIO */
static int pa_write(const uint8_t *p, size_t n)
{
    uint64_t progress = mono_ms();

    while (n) {
        size_t chunk;

        pa_pump(0);
        if (pa_lost || !pa_stream_ok)
            return -EIO;
        if (pa_credit < 4) {
            if (mono_ms() - progress > 5000) {
                pa_mark_lost();
                return -EIO;
            }
            pa_pump(20);
            continue;
        }
        chunk = n < (size_t)pa_credit ? n : (size_t)pa_credit;
        if (chunk > 32768)
            chunk = 32768;
        chunk &= ~(size_t)3;
        {
            uint8_t d[20];

            pa_put_desc(d, (uint32_t)chunk, pa_channel, 0, 0);
            if (pa_send(d, 20) || pa_send(p, chunk)) {
                cnt.tx_io_err++;
                return -EIO;
            }
        }
        pa_credit -= (int64_t)chunk;
        cnt.pa_bytes_out += chunk;
        pa_dirty = 1;
        p += chunk;
        n -= chunk;
        progress = mono_ms();
    }
    return 0;
}

static void pa_update(void)
{
    if (pa_fd >= 0)
        pa_pump(0);
    if (state == SNDRV_PCM_STATE_RUNNING && (pa_lost || pa_underflow))
        state = SNDRV_PCM_STATE_XRUN;
    pa_underflow = 0;
}

static int pa_run(void)                           /* START: the held ring goes to the server */
{
    int e = 0;

    state = SNDRV_PCM_STATE_RUNNING;
    if (pa_lost || !pa_stream_ok) {
        state = SNDRV_PCM_STATE_XRUN;
        return -EIO;
    }
    if (hold_frames) {
        e = pa_write(hold, hold_frames * 4);
        hold_frames = 0;
        if (e)
            state = SNDRV_PCM_STATE_XRUN;
    }
    return e;
}

static void pa_write_stats(void)
{
    const char *f = getenv("SND_MOCK_STATS");
    FILE *s;

    if (f == NULL || (s = fopen(f, "a")) == NULL)
        return;
    fprintf(s, "{\"pa_bytes_out\":%llu,\"pa_streams_created\":%llu,\"pa_streams_lost\":%llu,\"tx_io_err\":%llu,\"pa_underflows\":%llu,\"pa_requests\":%llu,"
               "\"pa_connect_failures\":%llu,\"pa_connects\":%llu}\n", (unsigned long long)cnt.pa_bytes_out, (unsigned long long)cnt.pa_streams_created,
            (unsigned long long)cnt.pa_streams_lost, (unsigned long long)cnt.tx_io_err, (unsigned long long)cnt.pa_underflows, (unsigned long long)cnt.pa_requests,
            (unsigned long long)cnt.pa_connect_failures, (unsigned long long)cnt.pa_connects);
    fclose(s);
    memset(&cnt, 0, sizeof(cnt));
}

/* the PA-backed handlers of the requests that differ from the bare ring; *handled = 0 leaves the rest to the generic code */
static int pa_ioctl(unsigned long req, void *arg, int *handled)
{
    *handled = 1;
    if (!pa_checked) {
        pa_checked = 1;
    }
    pa_update();
    if (req == SNDRV_PCM_IOCTL_HW_FREE) {
        pa_release();
        free(hold);
        hold = NULL;
        hold_frames = 0;
        state = SNDRV_PCM_STATE_OPEN;
        return 0;
    }
    if (req == SNDRV_PCM_IOCTL_STATUS) {
        struct snd_pcm_status *st = arg;

        memset(st, 0, sizeof(*st));
        st->state = (snd_pcm_state_t)state;
        st->avail = buffer;
        return 0;
    }
    if (req == SNDRV_PCM_IOCTL_PREPARE) {
        int e;

        if (state < SNDRV_PCM_STATE_SETUP || state == SNDRV_PCM_STATE_RUNNING)
            return state == SNDRV_PCM_STATE_RUNNING ? -EBUSY : -EBADFD;
        free(hold);
        hold = malloc((size_t)buffer * 4);
        hold_frames = 0;
        written = 0;
        e = pa_connect_stream();                  /* a NEW connection and a new server stream; the old one is retired */
        if (e)
            return e;
        state = SNDRV_PCM_STATE_PREPARED;
        return 0;
    }
    if (req == SNDRV_PCM_IOCTL_START) {
        if (state != SNDRV_PCM_STATE_PREPARED)
            return -EBADFD;
        return pa_run();
    }
    if (req == SNDRV_PCM_IOCTL_DROP) {
        if (state < SNDRV_PCM_STATE_PREPARED)
            return -EBADFD;
        hold_frames = 0;
        if (pa_dirty && !pa_lost && pa_stream_ok && !pa_drain_sent) {          /* STOP: DRAIN_PLAYBACK_STREAM when PCM was written, fire and forget */
            struct pa_tsw t;

            tsw_cmd(&t, PA_COMMAND_DRAIN_PLAYBACK_STREAM, pa_drain_tag = pa_next_tag++);
            tsw_u32(&t, pa_channel);
            pa_drain_sent = 1;
            pa_send_cmd(&t);
        }
        state = SNDRV_PCM_STATE_SETUP;
        return 0;
    }
    if (req == SNDRV_PCM_IOCTL_DRAIN) {
        int e = 0;

        if (state == SNDRV_PCM_STATE_XRUN)
            return -EPIPE;
        if (state == SNDRV_PCM_STATE_PREPARED && written > 0)
            e = pa_run();
        if (e)
            return e;
        if (state != SNDRV_PCM_STATE_RUNNING)
            return -EBADFD;
        if (pa_lost) {
            state = SNDRV_PCM_STATE_XRUN;
            return -EIO;
        }
        if (pa_dirty && !pa_drain_sent) {
            struct pa_tsw t;

            tsw_cmd(&t, PA_COMMAND_DRAIN_PLAYBACK_STREAM, pa_drain_tag = pa_next_tag++);
            tsw_u32(&t, pa_channel);
            pa_drain_sent = 1;
            pa_send_cmd(&t);
        }
        state = SNDRV_PCM_STATE_SETUP;
        return 0;
    }
    if (req == SNDRV_PCM_IOCTL_WRITEI_FRAMES) {
        struct snd_xferi *x = arg;
        uint64_t done = 0;

        if (state == SNDRV_PCM_STATE_XRUN)
            return -EPIPE;
        if (state != SNDRV_PCM_STATE_PREPARED && state != SNDRV_PCM_STATE_RUNNING)
            return -EBADFD;
        while (done < x->frames) {
            uint64_t n = x->frames - done;

            if (state == SNDRV_PCM_STATE_PREPARED) {
                uint64_t room = buffer - hold_frames;

                if (n > room)
                    n = room;
                memcpy(hold + hold_frames * 4, (const char *)x->buf + done * 4, n * 4);
                hold_frames += n;
                written += n;
                done += n;
                if (written >= start_threshold || hold_frames >= buffer) {
                    int e = pa_run();

                    if (e)
                        return done ? (x->result = (snd_pcm_sframes_t)done, 0) : e;
                }
            } else {
                int e = pa_write((const uint8_t *)x->buf + done * 4, n * 4);

                if (e) {
                    state = SNDRV_PCM_STATE_XRUN;
                    return done ? (x->result = (snd_pcm_sframes_t)done, 0) : e;
                }
                done += n;
                written += n;
            }
        }
        x->result = (snd_pcm_sframes_t)done;
        return 0;
    }
    *handled = 0;
    return 0;
}

static void __attribute__((constructor)) mock_init(void)
{
    pa_path = getenv("SND_MOCK_PA");
}

static int pcm_ioctl(unsigned long req, void *arg)
{
    int handled = 0, r;

    if (pa_path != NULL) {
        r = pa_ioctl(req, arg, &handled);
        if (handled)
            return r;
    }
    if (req == SNDRV_PCM_IOCTL_PVERSION) {
        *(int *)arg = SNDRV_PCM_VERSION;
        return 0;
    }
    if (req == SNDRV_PCM_IOCTL_INFO) {
        struct snd_pcm_info *i = arg;

        memset(i, 0, sizeof(*i));
        i->stream = SNDRV_PCM_STREAM_PLAYBACK;
        i->subdevices_count = 1;
        i->subdevices_avail = 1;
        strcpy((char *)i->id, "virtio-snd");
        strcpy((char *)i->name, "VirtIO PCM");
        return 0;
    }
    if (req == SNDRV_PCM_IOCTL_HW_REFINE)
        return hw(arg, 0);
    if (req == SNDRV_PCM_IOCTL_HW_PARAMS)
        return hw(arg, 1);
    if (req == SNDRV_PCM_IOCTL_HW_FREE) {
        state = SNDRV_PCM_STATE_OPEN;
        return 0;
    }
    if (req == SNDRV_PCM_IOCTL_SW_PARAMS) {
        struct snd_pcm_sw_params *s = arg;

        if (state < SNDRV_PCM_STATE_SETUP || s->avail_min == 0)
            return -EBADFD;
        start_threshold = (unsigned)s->start_threshold;
        s->boundary = (snd_pcm_uframes_t)buffer * 1024;
        return 0;
    }
    if (req == SNDRV_PCM_IOCTL_STATUS) {
        struct snd_pcm_status *st = arg;

        update();
        memset(st, 0, sizeof(*st));
        st->state = (snd_pcm_state_t)state;
        st->avail = buffer - (written - consumed());
        return 0;
    }
    if (req == SNDRV_PCM_IOCTL_PREPARE) {
        if (state < SNDRV_PCM_STATE_SETUP || state == SNDRV_PCM_STATE_RUNNING)
            return state == SNDRV_PCM_STATE_RUNNING ? -EBUSY : -EBADFD;
        if (down())
            return -EIO;
        written = 0;
        started = 0;
        state = SNDRV_PCM_STATE_PREPARED;
        if (out != NULL)
            fclose(out);
        out = getenv("SND_MOCK_PCM") ? fopen(getenv("SND_MOCK_PCM"), "wb") : NULL;
        return 0;
    }
    if (req == SNDRV_PCM_IOCTL_START) {
        if (state != SNDRV_PCM_STATE_PREPARED)
            return -EBADFD;
        if (down())
            return -EIO;
        begin_run();
        return 0;
    }
    if (req == SNDRV_PCM_IOCTL_DROP) {
        if (state < SNDRV_PCM_STATE_PREPARED)
            return -EBADFD;
        state = SNDRV_PCM_STATE_SETUP;
        written = 0;
        started = 0;
        return 0;
    }
    if (req == SNDRV_PCM_IOCTL_DRAIN) {
        if (state == SNDRV_PCM_STATE_PREPARED && written > 0)
            begin_run();
        update();
        if (state == SNDRV_PCM_STATE_XRUN)
            return -EPIPE;
        if (state != SNDRV_PCM_STATE_RUNNING)
            return -EBADFD;
        if (down())
            return -EIO;
        while (consumed() < written) {
            if (down()) {
                state = SNDRV_PCM_STATE_XRUN;
                return -EIO;
            }
            usleep(2000);
        }
        state = SNDRV_PCM_STATE_SETUP;
        return 0;
    }
    if (req == SNDRV_PCM_IOCTL_WRITEI_FRAMES) {
        struct snd_xferi *x = arg;
        uint64_t done = 0;

        update();
        if (state == SNDRV_PCM_STATE_XRUN)
            return -EPIPE;
        if (state != SNDRV_PCM_STATE_PREPARED && state != SNDRV_PCM_STATE_RUNNING)
            return -EBADFD;
        if (down())
            return -EIO;
        while (done < x->frames) {
            uint64_t free_frames = buffer - (written - consumed()), n = x->frames - done;

            if (down()) {
                state = SNDRV_PCM_STATE_XRUN;
                return -EIO;
            }
            if (free_frames == 0) {
                if (state == SNDRV_PCM_STATE_PREPARED)
                    begin_run();                                /* a full ring starts the stream: the start threshold is at most the buffer */
                usleep(2000);
                update();
                if (state == SNDRV_PCM_STATE_XRUN)
                    return done ? (int)0 : -EPIPE;
                continue;
            }
            if (n > free_frames)
                n = free_frames;
            if (out != NULL)
                fwrite((const char *)x->buf + done * 4, 4, n, out);
            if (out != NULL)
                fflush(out);
            written += n;
            done += n;
            if (state == SNDRV_PCM_STATE_PREPARED && written >= start_threshold)
                begin_run();
        }
        x->result = (snd_pcm_sframes_t)done;
        return 0;
    }
    return -ENOTTY;
}

/* ---- interposed libc ---------------------------------------------------------------------------------------------------------------------------------------- */

static const char *const proc_text[][2] = {
    { "/proc/asound/cards", " 0 [virtio_snd    ]: virtio_snd - VirtIO SoundCard\n                      VirtIO SoundCard\n" },
    { "/proc/asound/pcm", "00-00: VirtIO PCM : VirtIO PCM : playback 1\n" },
    { "/proc/asound/devices", "  2: [ 0]   : control\n 16: [ 0- 0]: digital audio playback\n 33:         : timer\n" },
};

int open(const char *path, int flags, ...)
{
    int (*real)(const char *, int, ...) = dlsym(RTLD_NEXT, "open");
    mode_t mode = 0;
    unsigned i;

    if (flags & O_CREAT) {
        va_list ap;

        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (!strcmp(path, "/dev/snd/pcmC0D0p")) {
        if (fake_fd >= 0) {
            errno = EBUSY;
            return -1;
        }
        fake_fd = real("/dev/null", O_RDWR);
        state = SNDRV_PCM_STATE_OPEN;
        written = 0;
        started = 0;
        return fake_fd;
    }
    for (i = 0; i < sizeof(proc_text) / sizeof(proc_text[0]); i++)
        if (!strcmp(path, proc_text[i][0])) {
            int fd = (int)syscall(SYS_memfd_create, "mock", 0);

            if (write(fd, proc_text[i][1], strlen(proc_text[i][1])) < 0)
                return -1;
            lseek(fd, 0, SEEK_SET);
            return fd;
        }
    return real(path, flags, mode);
}

int open64(const char *path, int flags, ...)
{
    mode_t mode = 0;

    if (flags & O_CREAT) {
        va_list ap;

        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    return open(path, flags, mode);
}

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    void *arg;
    int (*real)(int, unsigned long, ...) = dlsym(RTLD_NEXT, "ioctl");

    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);
    if (fd >= 0 && fd == fake_fd) {
        int e = pcm_ioctl(req, arg);

        if (e < 0) {
            errno = -e;
            return -1;
        }
        return 0;
    }
    return real(fd, req, arg);
}

int close(int fd)
{
    int (*real)(int) = dlsym(RTLD_NEXT, "close");

    if (fd >= 0 && fd == fake_fd) {
        fake_fd = -1;
        pa_release();
        pa_write_stats();
        if (out != NULL) {
            fclose(out);
            out = NULL;
        }
    }
    return real(fd);
}
