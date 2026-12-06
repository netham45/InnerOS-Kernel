/*
 * snd_probe.c - Linux guest fixture for the core's virtio-snd device: drives the ALSA PCM character device /dev/snd/pcmC0D0p with the raw SNDRV_PCM_IOCTL_*
 * (no alsa-lib), mmap-free (WRITEI_FRAMES).  Static x86-64.  One JSON line per run: {"fixture":"snd_probe","mode":...,...,"ok":true|false,"failed":[...]}; exit
 * status 0 iff ok.  The server behind the device is fixtures/pa_peer.c; the tone is the bit-exact oracle of fixtures/pa_proto.h (S16LE stereo 48 kHz 997 Hz).
 *
 *   snd_probe cards                       /proc/asound/{cards,pcm,devices} and /dev/snd: a card must be there
 *   snd_probe info                        PVERSION, PCM INFO and the refined hardware parameter space: a playback PCM that can do S16_LE/48000/2
 *   snd_probe params                      HW_PARAMS S16_LE/48000/2 is accepted (with SW_PARAMS), every other format, rate and channel count is refused (EINVAL)
 *   snd_probe tone [SECONDS] [--period-frames N] [--buffer-frames N] [--chunk-frames N] [--no-drain] [--start-after-frames N]
 *                                         PREPARE, SECONDS (default 2) of the tone in chunks, START, DRAIN: xruns and errors counted, the wall time is the pacing
 *   snd_probe tryplay BOUND_MS            one short tone, every step timed: ok iff everything ended (either way) within BOUND_MS; all_ok says whether all succeeded
 *   snd_probe xrun                        start, stop writing: the stream must report an XRUN (state) within a bounded time, writes then fail with EPIPE,
 *                                         PREPARE recovers and a new tone plays
 *   snd_probe drop                        start, DROP mid-stream (bounded), PREPARE, play again
 *   snd_probe loop N                      N x (open, HW_PARAMS, PREPARE, write, START, DROP, close): stream setup/teardown leaks nothing, never fails
 *   snd_probe hot KIND                    KIND = idle | streaming | starting | draining.  Sets the situation up and prints {"event":"ready"}; the controller kills
 *                                         the server; `snd_probe go` (the server is down) lets the probe record what the old stream and a new start do, `snd_probe
 *                                         go2` (the server is back) lets it recover: PREPARE on the same descriptor, then a fresh open
 *   snd_probe go | go2                    creates /tmp/snd.go | /tmp/snd.go2
 *   snd_probe mmap-timed [--frames N] [--period-frames N] [--buffer-frames N] [--ahead N]
 *                                         a PipeWire-shaped writer: MMAP_INTERLEAVED S16_LE 48000/2, period 512, buffer 8192 (defaults); N (5) periods of tone are prefilled,
 *                                         START, then exactly ONE period is copied into the mmap'd buffer and committed every period of wall time (clock_nanosleep to absolute
 *                                         deadlines), the available space is checked after every commit (an XRUN state or a pointer that passed appl_ptr is a failure and is
 *                                         reported with its time), N frames (96000) of the oracle tone in all, then DRAIN.  hw_ptr must advance with PLAYBACK, not in a burst.
 *   snd_probe wav FILE                    writes the 2 s tone as a WAV file
 * Options for every mode: --dev PATH (default /dev/snd/pcmC0D0p; created with mknod 116:16 when missing), --ioctl-ms N (watchdog per blocking ioctl, default 30000).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <sound/asound.h>

#include "pa_proto.h"

typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;
typedef uint8_t u8;

#define GO_FILE "/tmp/snd.go"
#define GO2_FILE "/tmp/snd.go2"
#define RATE 48000u
#define CHANNELS 2u

/* ---- result line ---------------------------------------------------------------------------------------------------------------------------------------- */

static char jbuf[32768];
static size_t jlen;
static char failed[2048];
static int nfailed;

static void jraw(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void jraw(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(jbuf + jlen, sizeof(jbuf) - jlen, fmt, ap);
    va_end(ap);
    if (n > 0 && (size_t)n < sizeof(jbuf) - jlen)
        jlen += (size_t)n;
}

#define JI(k, v) jraw(",\"%s\":%lld", (k), (long long)(v))
#define JS(k, v) jraw(",\"%s\":\"%s\"", (k), (v))

static void jstr(const char *key, const char *text)
{
    jraw(",\"%s\":\"", key);
    for (; *text; text++) {
        unsigned char ch = (unsigned char)*text;

        if (ch == '"' || ch == '\\')
            jraw("\\%c", ch);
        else if (ch == '\n')
            jraw("\\n");
        else if (ch < 0x20 || ch >= 0x7f)
            jraw("\\u%04x", ch);
        else
            jraw("%c", ch);
    }
    jraw("\"");
}

static void chk(int cond, const char *name)
{
    if (cond)
        return;
    nfailed++;
    snprintf(failed + strlen(failed), sizeof(failed) - strlen(failed), "%s\"%s\"", failed[0] ? "," : "", name);
}

static u64 now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000u + (u64)ts.tv_nsec / 1000000u;
}

/* ---- the device ----------------------------------------------------------------------------------------------------------------------------------------- */

static const char *dev_path = "/dev/snd/pcmC0D0p";
static int dev_given;               /* --dev was passed: no card auto-selection */
static unsigned ioctl_ms = 30000;
static volatile sig_atomic_t alarmed;

static void on_alarm(int sig)
{
    (void)sig;
    alarmed = 1;
}

static void install_watchdog(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_alarm;                  /* no SA_RESTART: a blocked ioctl returns EINTR */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, NULL);
}

/* ioctl with a watchdog: 0, or -errno; -ETIMEDOUT when the watchdog fired. */
static int ioc_t(int fd, unsigned long req, void *arg, unsigned ms)
{
    struct itimerval it, off;
    int r;

    memset(&off, 0, sizeof(off));
    it.it_interval.tv_sec = 0;
    it.it_interval.tv_usec = 0;
    it.it_value.tv_sec = ms / 1000;
    it.it_value.tv_usec = (ms % 1000) * 1000;
    alarmed = 0;
    setitimer(ITIMER_REAL, &it, NULL);
    do
        r = ioctl(fd, req, arg);
    while (r < 0 && errno == EINTR && !alarmed);
    setitimer(ITIMER_REAL, &off, NULL);
    if (r < 0 && alarmed)
        return -ETIMEDOUT;
    return r < 0 ? -errno : 0;
}

static int ioc(int fd, unsigned long req, void *arg)
{
    return ioc_t(fd, req, arg, ioctl_ms);
}

static void mount_proc(void)
{
    struct stat st;

    if (stat("/proc/asound", &st) != 0 && stat("/proc/self", &st) != 0) {
        mkdir("/proc", 0555);
        mount("proc", "/proc", "proc", 0, NULL);
    }
}

/* The guest has other sound cards (snd-aloop is card 0, the in-LKL oracle): unless --dev is given, the PCM is the one of the card whose /proc/asound/cards line says "virtio-snd".
 * The controller's init mounts a tmpfs on /dev, so the node may be missing: it is made with the ALSA numbers (major 116, minor card * 32 + 16 + device = playback). */
static int read_file(const char *path, char *buf, size_t cap);

static void select_card(void)
{
    static char path[48];
    char cards[2048], *line, *save = NULL;
    int card = -1, n;

    if (dev_given)
        return;
    n = read_file("/proc/asound/cards", cards, sizeof(cards));
    if (n < 0) {
        mount("proc", "/proc", "proc", 0, NULL);
        n = read_file("/proc/asound/cards", cards, sizeof(cards));
    }
    if (n < 0)
        return;
    for (line = strtok_r(cards, "\n", &save); line != NULL; line = strtok_r(NULL, "\n", &save)) {
        unsigned idx;

        if (sscanf(line, " %u [", &idx) == 1 && strstr(line, "virtio-snd") != NULL) {
            card = (int)idx;
            break;
        }
    }
    if (card >= 0) {
        snprintf(path, sizeof(path), "/dev/snd/pcmC%dD0p", card);
        dev_path = path;
    }
}

static int open_dev(int flags)
{
    int fd;
    unsigned card, dev;

    select_card();
    fd = open(dev_path, flags | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT && sscanf(dev_path, "/dev/snd/pcmC%uD%up", &card, &dev) == 2) {
        mkdir("/dev/snd", 0755);
        if (mknod(dev_path, S_IFCHR | 0660, makedev(116, card * 32 + 16 + dev)) != 0 && errno != EEXIST)
            return -errno;
        fd = open(dev_path, flags | O_CLOEXEC);
    }
    return fd < 0 ? -errno : fd;
}

static int read_file(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    ssize_t n;

    if (fd < 0)
        return -errno;
    n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0)
        return -errno;
    buf[n] = 0;
    return (int)n;
}

/* ---- hardware parameters (alsa-lib's snd_pcm_hw_params_any and friends, by hand) ------------------------------------------------------------------------- */

static struct snd_mask *mask_of(struct snd_pcm_hw_params *p, int param)
{
    return &p->masks[param - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}

static struct snd_interval *iv_of(struct snd_pcm_hw_params *p, int param)
{
    return &p->intervals[param - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

static void hw_any(struct snd_pcm_hw_params *p)
{
    int i;

    memset(p, 0, sizeof(*p));
    for (i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_MASK - SNDRV_PCM_HW_PARAM_FIRST_MASK; i++)
        memset(&p->masks[i], 0xff, sizeof(p->masks[i]));
    for (i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; i++) {
        p->intervals[i].min = 0;
        p->intervals[i].max = ~0u;
    }
    p->rmask = ~0u;
    p->cmask = 0;
    p->info = ~0u;
}

static void mask_only(struct snd_pcm_hw_params *p, int param, unsigned val)
{
    struct snd_mask *m = mask_of(p, param);

    memset(m, 0, sizeof(*m));
    m->bits[val >> 5] |= 1u << (val & 31);
}

static int mask_has(struct snd_pcm_hw_params *p, int param, unsigned val)
{
    return (mask_of(p, param)->bits[val >> 5] >> (val & 31)) & 1u;
}

static void iv_range(struct snd_pcm_hw_params *p, int param, unsigned lo, unsigned hi)
{
    struct snd_interval *i = iv_of(p, param);

    i->min = lo;
    i->max = hi;
    i->openmin = i->openmax = 0;
    i->integer = lo == hi;
}

struct cfg {
    unsigned format, channels, rate, period_frames, buffer_frames, periods;
    int pversion;
};

/* HW_PARAMS for a configuration; period/buffer hints of 0 are left to the driver. 0 or -errno */
static unsigned hw_access = SNDRV_PCM_ACCESS_RW_INTERLEAVED;     /* the access type of set_hw: mmap-timed uses MMAP_INTERLEAVED */

static int set_hw(int fd, unsigned format, unsigned channels, unsigned rate, unsigned period_hint, unsigned buffer_hint, struct cfg *out, int refine_only)
{
    struct snd_pcm_hw_params p;
    int e;

    hw_any(&p);
    mask_only(&p, SNDRV_PCM_HW_PARAM_ACCESS, hw_access);
    mask_only(&p, SNDRV_PCM_HW_PARAM_FORMAT, format);
    mask_only(&p, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
    iv_range(&p, SNDRV_PCM_HW_PARAM_CHANNELS, channels, channels);
    iv_range(&p, SNDRV_PCM_HW_PARAM_RATE, rate, rate);
    if (period_hint)
        iv_range(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, period_hint, period_hint);
    if (buffer_hint)
        iv_range(&p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, buffer_hint, buffer_hint);
    e = ioc(fd, refine_only ? SNDRV_PCM_IOCTL_HW_REFINE : SNDRV_PCM_IOCTL_HW_PARAMS, &p);
    if (e)
        return e;
    if (out != NULL) {
        out->format = format;
        out->channels = channels;
        out->rate = rate;
        out->period_frames = iv_of(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->min;
        out->buffer_frames = iv_of(&p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE)->min;
        out->periods = iv_of(&p, SNDRV_PCM_HW_PARAM_PERIODS)->min;
    }
    return 0;
}

/* S16_LE/48000/2 with aplay's habits (buffer 500 ms, period a quarter of it) when the driver takes them, else whatever it offers */
static int set_hw_base(int fd, unsigned period_hint, unsigned buffer_hint, struct cfg *out)
{
    int e = set_hw(fd, SNDRV_PCM_FORMAT_S16_LE, CHANNELS, RATE, period_hint, buffer_hint, out, 0);

    if (e == -EINVAL)
        e = set_hw(fd, SNDRV_PCM_FORMAT_S16_LE, CHANNELS, RATE, 0, 0, out, 0);
    return e;
}

static unsigned stop_mult = 1;      /* stop_threshold = stop_mult * buffer_frames: 1 = ALSA's strict underrun detection (aplay-like), a larger value tolerates a device that completes buffers ahead of the audio */

static unsigned long sw_boundary;                              /* what the last SW_PARAMS returned */

static int set_sw(int fd, const struct cfg *c, unsigned start_threshold)
{
    struct snd_pcm_sw_params s;
    int pv = 0, e;

    ioc(fd, SNDRV_PCM_IOCTL_PVERSION, &pv);
    memset(&s, 0, sizeof(s));
    s.tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
    s.period_step = 1;
    s.avail_min = c->period_frames ? c->period_frames : 1;
    s.xfer_align = 1;
    s.start_threshold = start_threshold ? start_threshold : c->buffer_frames;
    s.stop_threshold = c->buffer_frames * stop_mult;
    s.silence_threshold = 0;
    s.silence_size = 0;
    s.proto = (unsigned)pv;
    s.tstamp_type = SNDRV_PCM_TSTAMP_TYPE_GETTIMEOFDAY;
    e = ioc(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &s);
    if (e == 0)
        sw_boundary = s.boundary;
    return e;
}

static int pcm_state(int fd)
{
    struct snd_pcm_status st;
    int e;

    memset(&st, 0, sizeof(st));
    e = ioc(fd, SNDRV_PCM_IOCTL_STATUS, &st);
    return e ? e : (int)st.state;
}

static const char *state_name(int s)
{
    static const char *const names[] = { "OPEN", "SETUP", "PREPARED", "RUNNING", "XRUN", "DRAINING", "PAUSED", "SUSPENDED", "DISCONNECTED" };

    if (s < 0)
        return "ERROR";
    return (unsigned)s < sizeof(names) / sizeof(names[0]) ? names[s] : "?";
}

/* ---- writing -------------------------------------------------------------------------------------------------------------------------------------------- */

struct wstat {
    u64 frames, xruns, errors, first_error_ms, writes, start_errors;
    int last_errno, start_errno, first_errno;
    u64 t_first_write, t_last_write;
    int started;
};

/*
 * Writes `frames` oracle frames starting at oracle frame `first` in chunks.  The stream is started explicitly once `start_after` frames are in (the start
 * threshold is the buffer size, so a short tone needs the START).  EPIPE (xrun) is recovered like an application would, with PREPARE, and counted.
 * Returns 0, or the first unrecoverable -errno.
 */
static int write_tone(int fd, u64 first, u64 frames, unsigned chunk, u64 start_after, struct wstat *w)
{
    static u8 buf[1 << 20];
    u64 done = 0;

    if (chunk == 0 || chunk * 4u > sizeof(buf))
        chunk = 1024;
    while (done < frames) {
        u64 n = frames - done;
        struct snd_xferi x;
        int e;

        if (n > chunk)
            n = chunk;
        pa_tone_fill(buf, first + done, n);
        memset(&x, 0, sizeof(x));
        x.buf = buf;
        x.frames = (snd_pcm_uframes_t)n;
        if (w->writes == 0)
            w->t_first_write = now_ms();
        e = ioc(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x);
        w->writes++;
        w->t_last_write = now_ms();
        if (e == -EPIPE) {                     /* xrun: recover with PREPARE, like snd_pcm_recover() */
            w->xruns++;
            if (!w->first_errno)
                w->first_errno = EPIPE;
            e = ioc(fd, SNDRV_PCM_IOCTL_PREPARE, NULL);
            if (e) {
                w->last_errno = -e;
                return e;
            }
            w->started = 0;
            continue;
        }
        if (e) {
            w->errors++;
            w->last_errno = -e;
            if (!w->first_errno)
                w->first_errno = -e;
            if (!w->first_error_ms)
                w->first_error_ms = now_ms();
            return e;
        }
        if (x.result > 0)
            done += (u64)x.result, w->frames += (u64)x.result;
        if (!w->started && w->frames >= start_after) {
            e = ioc(fd, SNDRV_PCM_IOCTL_START, NULL);
            if (e && e != -EBADFD) {           /* EBADFD: the kernel already started it (start threshold reached) */
                w->start_errors++;
                w->start_errno = -e;
                return e;
            }
            w->started = 1;
        }
    }
    return 0;
}

/* ---- modes ---------------------------------------------------------------------------------------------------------------------------------------------- */

static void mode_cards(void)
{
    static char text[8192];
    DIR *d;
    struct dirent *e;
    char names[1024] = "";

    mount_proc();
    jstr("cards", read_file("/proc/asound/cards", text, sizeof(text)) > 0 ? text : "");
    chk(strstr(text, "[") != NULL && text[0] != 0, "card-present");
    jstr("pcm", read_file("/proc/asound/pcm", text, sizeof(text)) > 0 ? text : "");
    chk(strstr(text, "playback") != NULL, "pcm-playback");
    jstr("devices", read_file("/proc/asound/devices", text, sizeof(text)) > 0 ? text : "");
    d = opendir("/dev/snd");
    while (d != NULL && (e = readdir(d)) != NULL)
        if (e->d_name[0] != '.')
            snprintf(names + strlen(names), sizeof(names) - strlen(names), "%s ", e->d_name);
    if (d != NULL)
        closedir(d);
    jstr("dev_snd", names);
    {
        int fd = open_dev(O_RDWR);

        JI("open_errno", fd < 0 ? -fd : 0);
        chk(fd >= 0, "open");
        if (fd >= 0)
            close(fd);
    }
}

static void mode_info(void)
{
    int fd = open_dev(O_RDWR), e, pv = 0;
    struct snd_pcm_info info;
    struct snd_pcm_hw_params p;

    JI("open_errno", fd < 0 ? -fd : 0);
    chk(fd >= 0, "open");
    if (fd < 0)
        return;
    e = ioc(fd, SNDRV_PCM_IOCTL_PVERSION, &pv);
    chk(e == 0, "pversion");
    JI("pversion", pv);
    memset(&info, 0, sizeof(info));
    e = ioc(fd, SNDRV_PCM_IOCTL_INFO, &info);
    chk(e == 0, "info");
    if (e == 0) {
        JI("card", info.card);
        JI("device", info.device);
        JI("subdevice", info.subdevice);
        JI("stream", info.stream);
        JS("id", (const char *)info.id);
        JS("name", (const char *)info.name);
        JS("subname", (const char *)info.subname);
        JI("subdevices_count", info.subdevices_count);
        JI("subdevices_avail", info.subdevices_avail);
        chk(info.stream == SNDRV_PCM_STREAM_PLAYBACK, "playback-stream");
    }
    hw_any(&p);
    e = ioc(fd, SNDRV_PCM_IOCTL_HW_REFINE, &p);
    chk(e == 0, "refine");
    if (e == 0) {
        struct snd_interval *r = iv_of(&p, SNDRV_PCM_HW_PARAM_RATE), *c = iv_of(&p, SNDRV_PCM_HW_PARAM_CHANNELS);

        JI("format_mask0", mask_of(&p, SNDRV_PCM_HW_PARAM_FORMAT)->bits[0]);
        JI("format_mask1", mask_of(&p, SNDRV_PCM_HW_PARAM_FORMAT)->bits[1]);
        JI("access_mask", mask_of(&p, SNDRV_PCM_HW_PARAM_ACCESS)->bits[0]);
        JI("rate_min", r->min);
        JI("rate_max", r->max);
        JI("channels_min", c->min);
        JI("channels_max", c->max);
        JI("period_bytes_min", iv_of(&p, SNDRV_PCM_HW_PARAM_PERIOD_BYTES)->min);
        JI("period_bytes_max", iv_of(&p, SNDRV_PCM_HW_PARAM_PERIOD_BYTES)->max);
        JI("period_size_min", iv_of(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->min);
        JI("period_size_max", iv_of(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->max);
        JI("periods_min", iv_of(&p, SNDRV_PCM_HW_PARAM_PERIODS)->min);
        JI("periods_max", iv_of(&p, SNDRV_PCM_HW_PARAM_PERIODS)->max);
        JI("buffer_bytes_max", iv_of(&p, SNDRV_PCM_HW_PARAM_BUFFER_BYTES)->max);
        JI("buffer_size_max", iv_of(&p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE)->max);
        chk(mask_has(&p, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE), "format-s16le");
        chk(mask_has(&p, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED), "access-rw-interleaved");
        chk(r->min <= RATE && RATE <= r->max, "rate-48000");
        chk(c->min <= CHANNELS && CHANNELS <= c->max, "channels-2");
    }
    e = set_hw(fd, SNDRV_PCM_FORMAT_S16_LE, CHANNELS, RATE, 0, 0, NULL, 1);
    chk(e == 0, "refine-s16le-48000-2");
    close(fd);
}

static void mode_params(void)
{
    static const struct { const char *name; unsigned format, channels, rate; } cases[] = {
        { "format-u8", SNDRV_PCM_FORMAT_U8, 2, 48000 },
        { "format-s8", SNDRV_PCM_FORMAT_S8, 2, 48000 },
        { "format-s16be", SNDRV_PCM_FORMAT_S16_BE, 2, 48000 },
        { "format-s24le", SNDRV_PCM_FORMAT_S24_LE, 2, 48000 },
        { "format-s32le", SNDRV_PCM_FORMAT_S32_LE, 2, 48000 },
        { "format-float", SNDRV_PCM_FORMAT_FLOAT_LE, 2, 48000 },
        { "rate-8000", SNDRV_PCM_FORMAT_S16_LE, 2, 8000 },
        { "rate-22050", SNDRV_PCM_FORMAT_S16_LE, 2, 22050 },
        { "rate-44100", SNDRV_PCM_FORMAT_S16_LE, 2, 44100 },
        { "rate-96000", SNDRV_PCM_FORMAT_S16_LE, 2, 96000 },
        { "rate-192000", SNDRV_PCM_FORMAT_S16_LE, 2, 192000 },
        { "channels-1", SNDRV_PCM_FORMAT_S16_LE, 1, 48000 },
        { "channels-6", SNDRV_PCM_FORMAT_S16_LE, 6, 48000 },
        { "channels-8", SNDRV_PCM_FORMAT_S16_LE, 8, 48000 },
    };
    int fd = open_dev(O_RDWR), e;
    struct cfg c;
    unsigned i, refused = 0, wrong = 0;
    char names[512] = "";

    chk(fd >= 0, "open");
    if (fd < 0) {
        JI("open_errno", -fd);
        return;
    }
    e = set_hw_base(fd, 0, 0, &c);
    JI("base_errno", -e);
    chk(e == 0, "base-accepted");
    if (e == 0) {
        JI("period_frames", c.period_frames);
        JI("buffer_frames", c.buffer_frames);
        JI("periods", c.periods);
        JI("state_after_hw_params", pcm_state(fd));
        chk(pcm_state(fd) == SNDRV_PCM_STATE_SETUP, "state-setup");
        e = set_sw(fd, &c, 0);
        JI("sw_params_errno", -e);
        chk(e == 0, "sw-params");
        e = ioc(fd, SNDRV_PCM_IOCTL_PREPARE, NULL);
        JI("prepare_errno", -e);
        chk(e == 0, "prepare");
        chk(pcm_state(fd) == SNDRV_PCM_STATE_PREPARED, "state-prepared");
        e = ioc(fd, SNDRV_PCM_IOCTL_HW_FREE, NULL);
        JI("hw_free_errno", -e);
        chk(e == 0, "hw-free");
    }
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        e = set_hw(fd, cases[i].format, cases[i].channels, cases[i].rate, 0, 0, NULL, 0);
        if (e == -EINVAL) {
            refused++;
        } else {
            wrong++;
            snprintf(names + strlen(names), sizeof(names) - strlen(names), "%s:%d ", cases[i].name, e);
        }
    }
    JI("cases", (int)(sizeof(cases) / sizeof(cases[0])));
    JI("refused", refused);
    jstr("not_refused", names);
    chk(wrong == 0, "others-refused-with-EINVAL");
    e = set_hw_base(fd, 0, 0, &c);
    chk(e == 0, "base-accepted-after-refusals");
    close(fd);
}

static void jwstat(const struct wstat *w)
{
    JI("frames_written", w->frames);
    JI("xruns", w->xruns);
    JI("write_errors", w->errors);
    JI("last_errno", w->last_errno);
    JI("writes", w->writes);
}

static void mode_tone(int argc, char **argv)
{
    double seconds = 2.0;
    unsigned period = 0, buffer = 0, chunk = 0, drain = 1;
    u64 start_after = 0, frames, t0, t_open, t_drain = 0;
    int a, fd, e;
    struct cfg c;
    struct wstat w;

    for (a = 0; a < argc; a++) {
        if (a + 1 < argc && !strcmp(argv[a], "--period-frames"))
            period = (unsigned)strtoul(argv[++a], NULL, 0);
        else if (a + 1 < argc && !strcmp(argv[a], "--buffer-frames"))
            buffer = (unsigned)strtoul(argv[++a], NULL, 0);
        else if (a + 1 < argc && !strcmp(argv[a], "--chunk-frames"))
            chunk = (unsigned)strtoul(argv[++a], NULL, 0);
        else if (a + 1 < argc && !strcmp(argv[a], "--start-after-frames"))
            start_after = strtoull(argv[++a], NULL, 0);
        else if (!strcmp(argv[a], "--no-drain"))
            drain = 0;
        else
            seconds = atof(argv[a]);
    }
    if (!period && !buffer) {
        period = RATE / 8;                     /* aplay's defaults: buffer 500 ms, period a quarter of it */
        buffer = RATE / 2;
    }
    frames = (u64)(seconds * RATE + 0.5);
    memset(&w, 0, sizeof(w));
    t0 = now_ms();
    fd = open_dev(O_RDWR);
    chk(fd >= 0, "open");
    if (fd < 0) {
        JI("open_errno", -fd);
        return;
    }
    t_open = now_ms();
    e = set_hw_base(fd, period, buffer, &c);
    JI("hw_params_errno", -e);
    chk(e == 0, "hw-params");
    if (e)
        return;
    JI("period_frames", c.period_frames);
    JI("buffer_frames", c.buffer_frames);
    if (!chunk)
        chunk = c.period_frames ? c.period_frames : 1024;
    if (!start_after)
        start_after = frames < c.buffer_frames ? frames : c.buffer_frames;
    e = set_sw(fd, &c, 0);
    JI("sw_params_errno", -e);
    chk(e == 0, "sw-params");
    e = ioc(fd, SNDRV_PCM_IOCTL_PREPARE, NULL);
    JI("prepare_errno", -e);
    chk(e == 0, "prepare");
    if (e)
        return;
    e = write_tone(fd, 0, frames, chunk, start_after, &w);
    JI("write_errno", -e);
    chk(e == 0, "write");
    JI("write_ms", w.t_last_write - w.t_first_write);
    jwstat(&w);
    chk(w.xruns == 0, "no-xruns");
    if (e == 0 && drain) {
        t_drain = now_ms();
        e = ioc_t(fd, SNDRV_PCM_IOCTL_DRAIN, NULL, (unsigned)(c.buffer_frames * 1000ull / RATE) + 20000);
        JI("drain_errno", -e);
        JI("drain_ms", now_ms() - t_drain);
        chk(e == 0, "drain");
    }
    JI("wall_ms", now_ms() - t_open);
    JI("total_ms", now_ms() - t0);
    JI("state_end", pcm_state(fd));
    e = ioc(fd, SNDRV_PCM_IOCTL_HW_FREE, NULL);
    chk(e == 0 || e == -EBADFD, "hw-free");
    close(fd);
}

/* One short tone, every step timed; returns 0 when everything worked, else the first -errno.  `steps` receives a text of the step errnos. */
static int try_once(u64 frames, unsigned bound_ms, char *steps, size_t cap, struct wstat *w, u64 *elapsed)
{
    u64 t0 = now_ms();
    int fd = open_dev(O_RDWR), e = 0, first = 0;
    struct cfg c;

#define STEP(name, expr) do { e = (expr); snprintf(steps + strlen(steps), cap - strlen(steps), "%s:%d ", name, e); if (e && !first) first = e; if (e) goto out; } while (0)
    steps[0] = 0;
    if (fd < 0) {
        snprintf(steps, cap, "open:%d ", fd);
        *elapsed = now_ms() - t0;
        return fd;
    }
    STEP("hw_params", set_hw_base(fd, RATE / 50, RATE / 10, &c));
    STEP("sw_params", set_sw(fd, &c, 0));
    STEP("prepare", ioc_t(fd, SNDRV_PCM_IOCTL_PREPARE, NULL, bound_ms));
    STEP("write", write_tone(fd, 0, frames, c.period_frames ? c.period_frames : 960, frames < c.buffer_frames ? frames : c.buffer_frames, w));
    STEP("drain", ioc_t(fd, SNDRV_PCM_IOCTL_DRAIN, NULL, bound_ms));
out:
    if (e)
        ioc_t(fd, SNDRV_PCM_IOCTL_DROP, NULL, 5000);
    close(fd);
    *elapsed = now_ms() - t0;
    return first;
#undef STEP
}

static void mode_tryplay(int argc, char **argv)
{
    unsigned bound = argc > 0 ? (unsigned)strtoul(argv[0], NULL, 0) : 10000;
    char steps[512];
    struct wstat w;
    u64 elapsed = 0;
    int e;

    memset(&w, 0, sizeof(w));
    e = try_once(RATE / 10, bound, steps, sizeof(steps), &w, &elapsed);
    JI("first_errno", -e);
    JI("elapsed_ms", elapsed);
    JI("all_ok", e == 0);
    jstr("steps", steps);
    jwstat(&w);
    chk(elapsed <= bound, "bounded");
}

static void mode_xrun(void)
{
    int fd = open_dev(O_RDWR), e, st = 0;
    struct cfg c;
    struct wstat w;
    u64 t0, written_at, limit;
    struct snd_xferi x;
    static u8 buf[4096];

    chk(fd >= 0, "open");
    if (fd < 0)
        return;
    memset(&w, 0, sizeof(w));
    e = set_hw_base(fd, RATE / 50, RATE / 10, &c);       /* 20 ms periods, 100 ms buffer: an xrun comes quickly */
    chk(e == 0, "hw-params");
    if (e)
        return;
    JI("period_frames", c.period_frames);
    JI("buffer_frames", c.buffer_frames);
    e = set_sw(fd, &c, c.period_frames);
    chk(e == 0, "sw-params");
    e = ioc(fd, SNDRV_PCM_IOCTL_PREPARE, NULL);
    chk(e == 0, "prepare");
    e = write_tone(fd, 0, c.buffer_frames, c.period_frames, c.period_frames, &w);     /* a buffer of tone, started, then no more writes */
    chk(e == 0, "first-writes");
    written_at = now_ms();
    limit = written_at + (u64)c.buffer_frames * 1000u / RATE + 4000;
    t0 = written_at;
    while (now_ms() < limit) {
        st = pcm_state(fd);
        if (st == SNDRV_PCM_STATE_XRUN)
            break;
        usleep(10000);
    }
    JI("xrun_after_ms", now_ms() - t0);
    JS("state_at_end_of_wait", state_name(st));
    chk(st == SNDRV_PCM_STATE_XRUN, "xrun-reported");
    memset(&x, 0, sizeof(x));
    pa_tone_fill(buf, 0, c.period_frames);
    x.buf = buf;
    x.frames = c.period_frames;
    e = ioc(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x);
    JI("write_in_xrun_errno", -e);
    chk(e == -EPIPE, "write-in-xrun-is-EPIPE");
    e = ioc(fd, SNDRV_PCM_IOCTL_PREPARE, NULL);
    JI("recover_prepare_errno", -e);
    chk(e == 0, "recover-prepare");
    memset(&w, 0, sizeof(w));
    e = write_tone(fd, 0, RATE / 5, c.period_frames, c.buffer_frames < RATE / 5 ? c.buffer_frames : RATE / 5, &w);
    chk(e == 0, "play-after-recover");
    e = ioc_t(fd, SNDRV_PCM_IOCTL_DRAIN, NULL, 20000);
    JI("drain_after_recover_errno", -e);
    chk(e == 0, "drain-after-recover");
    jwstat(&w);
    close(fd);
}

static void mode_drop(void)
{
    int fd = open_dev(O_RDWR), e;
    struct cfg c;
    struct wstat w;
    u64 t0;

    chk(fd >= 0, "open");
    if (fd < 0)
        return;
    memset(&w, 0, sizeof(w));
    e = set_hw_base(fd, RATE / 20, RATE / 2, &c);
    chk(e == 0, "hw-params");
    if (e)
        return;
    stop_mult = 8;                          /* this mode tests DROP, not underrun detection: the device completes a burst that fits the server's credit at once (the guest then sees an empty ring while the audio still plays) */
    set_sw(fd, &c, c.period_frames);        /* start after one period: fewer frames than the default start threshold (a whole buffer) are written */
    e = ioc(fd, SNDRV_PCM_IOCTL_PREPARE, NULL);
    chk(e == 0, "prepare");
    e = write_tone(fd, 0, RATE / 4, c.period_frames, c.period_frames, &w);
    chk(e == 0, "write");
    usleep(100000);
    JS("state_before_drop", state_name(pcm_state(fd)));
    chk(pcm_state(fd) == SNDRV_PCM_STATE_RUNNING, "running");
    t0 = now_ms();
    e = ioc_t(fd, SNDRV_PCM_IOCTL_DROP, NULL, 10000);
    JI("drop_ms", now_ms() - t0);
    JI("drop_errno", -e);
    chk(e == 0 && now_ms() - t0 < 5000, "drop-bounded");
    JS("state_after_drop", state_name(pcm_state(fd)));
    chk(pcm_state(fd) == SNDRV_PCM_STATE_SETUP, "state-setup-after-drop");
    e = ioc(fd, SNDRV_PCM_IOCTL_PREPARE, NULL);
    chk(e == 0, "prepare-again");
    memset(&w, 0, sizeof(w));
    e = write_tone(fd, 0, RATE / 5, c.period_frames, c.period_frames, &w);
    chk(e == 0, "play-again");
    e = ioc_t(fd, SNDRV_PCM_IOCTL_DRAIN, NULL, 20000);
    chk(e == 0, "drain-again");
    close(fd);
}

static void mode_loop(int argc, char **argv)
{
    int n = argc > 0 ? atoi(argv[0]) : 100, i, bad = 0, first_bad = -1, first_errno = 0;
    u64 t0 = now_ms(), worst = 0;

    for (i = 0; i < n; i++) {
        u64 t1 = now_ms();
        int fd = open_dev(O_RDWR), e = 0;
        struct cfg c;
        struct wstat w;

        memset(&w, 0, sizeof(w));
        if (fd < 0) {
            e = fd;
        } else {
            e = set_hw_base(fd, RATE / 50, RATE / 10, &c);
            if (!e)
                e = set_sw(fd, &c, 0);
            if (!e)
                e = ioc(fd, SNDRV_PCM_IOCTL_PREPARE, NULL);
            if (!e)
                e = write_tone(fd, 0, c.period_frames * 2, c.period_frames, c.period_frames, &w);
            if (!e)
                e = ioc_t(fd, SNDRV_PCM_IOCTL_DROP, NULL, 10000);
            if (!e)
                e = ioc(fd, SNDRV_PCM_IOCTL_HW_FREE, NULL);
            close(fd);
        }
        if (e) {
            bad++;
            if (first_bad < 0) {
                first_bad = i;
                first_errno = -e;
            }
        }
        if (now_ms() - t1 > worst)
            worst = now_ms() - t1;
    }
    JI("cycles", n);
    JI("failed_cycles", bad);
    JI("first_failed_cycle", first_bad);
    JI("first_errno", first_errno);
    JI("worst_cycle_ms", worst);
    JI("elapsed_ms", now_ms() - t0);
    chk(bad == 0, "no-failed-cycle");
}

static int file_present(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0;
}

static int wait_file(const char *path, unsigned ms)
{
    u64 end = now_ms() + ms;

    while (now_ms() < end) {
        if (file_present(path))
            return 1;
        usleep(10000);
    }
    return file_present(path);
}

/* The recovery after the server is back: PREPARE on the old descriptor, a short tone; then a new descriptor. */
static void recover(int fd, const struct cfg *c)
{
    struct wstat w;
    int e;
    u64 t0 = now_ms();

    memset(&w, 0, sizeof(w));
    e = ioc_t(fd, SNDRV_PCM_IOCTL_DROP, NULL, 10000);
    JI("recover_drop_errno", -e);
    e = ioc_t(fd, SNDRV_PCM_IOCTL_PREPARE, NULL, 20000);
    JI("recover_prepare_errno", -e);
    if (e == 0)
        e = write_tone(fd, 0, RATE / 5, c->period_frames, c->period_frames, &w);
    JI("recover_write_errno", -e);
    if (e == 0)
        e = ioc_t(fd, SNDRV_PCM_IOCTL_DRAIN, NULL, 20000);
    JI("recover_drain_errno", -e);
    JI("recover_same_fd_ok", e == 0);
    JI("recover_same_fd_ms", now_ms() - t0);
    chk(e == 0, "recover-same-fd");
    close(fd);
    {
        char steps[512];
        struct wstat w2;
        u64 elapsed = 0;
        int e2;

        memset(&w2, 0, sizeof(w2));
        e2 = try_once(RATE / 5, 20000, steps, sizeof(steps), &w2, &elapsed);
        JI("recover_new_fd_ok", e2 == 0);
        JI("recover_new_fd_ms", elapsed);
        jstr("recover_new_fd_steps", steps);
        chk(e2 == 0, "recover-new-fd");
    }
}

static void mode_hot(int argc, char **argv)
{
    const char *kind = argc > 0 ? argv[0] : "idle";
    int streaming = !strcmp(kind, "streaming"), starting = !strcmp(kind, "starting"), draining = !strcmp(kind, "draining"), reopen = argc > 1 && !strcmp(argv[1], "reopen"), e, fd;
    struct cfg c;
    struct wstat w;
    u64 t0, next_frame = 0, ready_at = 0, down_t0;

    memset(&w, 0, sizeof(w));
    unlink(GO_FILE);
    unlink(GO2_FILE);
    fd = open_dev(O_RDWR);
    chk(fd >= 0, "open");
    if (fd < 0) {
        JI("open_errno", -fd);
        return;
    }
    e = set_hw_base(fd, RATE / 20, RATE / 2, &c);       /* 50 ms periods, a 500 ms buffer */
    chk(e == 0, "hw-params");
    if (e)
        return;
    set_sw(fd, &c, 0);
    if (!starting) {
        e = ioc(fd, SNDRV_PCM_IOCTL_PREPARE, NULL);
        chk(e == 0, "prepare");
        if (e)
            return;
    }
    if (streaming) {
        e = write_tone(fd, 0, c.buffer_frames, c.period_frames, c.period_frames, &w);
        chk(e == 0, "stream-start");
        next_frame = c.buffer_frames;
    } else if (draining) {
        e = write_tone(fd, 0, c.buffer_frames, c.period_frames, c.buffer_frames, &w);
        chk(e == 0, "fill-buffer");
        next_frame = c.buffer_frames;
    }
    JI("period_frames", c.period_frames);
    JI("buffer_frames", c.buffer_frames);
    t0 = now_ms();
    if (streaming) {                                    /* keep the stream running for a while before announcing */
        while (now_ms() - t0 < 400) {
            e = write_tone(fd, next_frame, c.period_frames, c.period_frames, 1, &w);
            if (e) {
                chk(0, "stream-steady");
                break;
            }
            next_frame += c.period_frames;
        }
    }
    printf("{\"fixture\":\"snd_probe\",\"event\":\"ready\",\"mode\":\"hot\",\"kind\":\"%s\"}\n", kind);
    fflush(stdout);
    ready_at = now_ms();
    if (draining) {                                     /* the server is killed while this blocks (peer --kill-after-played) */
        u64 t1 = now_ms();

        e = ioc_t(fd, SNDRV_PCM_IOCTL_DRAIN, NULL, 20000);
        JI("drain_errno", -e);
        JI("drain_ms", now_ms() - t1);
        chk(e != -ETIMEDOUT, "drain-bounded");
    }
    /* phase 1: until the controller says the server is down (a streaming probe keeps writing and records the first error) */
    {
        u64 first_err_ms = 0, deadline = now_ms() + 60000;
        int first_err = 0;

        while (!file_present(GO_FILE) && now_ms() < deadline) {
            if (streaming) {
                e = write_tone(fd, next_frame, c.period_frames, c.period_frames, 1, &w);
                if (e == 0) {
                    next_frame += c.period_frames;
                } else {
                    if (!first_err) {
                        first_err = -e;
                        first_err_ms = now_ms() - ready_at;
                    }
                    usleep(20000);
                    ioc_t(fd, SNDRV_PCM_IOCTL_PREPARE, NULL, 5000);     /* an application would try to recover; with the server down this must fail, not hang */
                }
            } else {
                usleep(10000);
            }
        }
        chk(file_present(GO_FILE), "go-arrived");
        JI("first_error_errno", first_err);
        JI("first_error_after_ready_ms", first_err_ms);
        jwstat(&w);
    }
    down_t0 = now_ms();
    memset(&w, 0, sizeof(w));
    /* phase 2: the server is down: the old stream and a new start fail or finish, never hang */
    {
        int st = pcm_state(fd);

        JS("state_when_down", state_name(st));
        if (starting) {                                 /* the PCM was only parametrized: its PREPARE (the connection and the server stream) races the server's death (peer --die-at create) or finds it dead */
            u64 t1 = now_ms();

            e = ioc_t(fd, SNDRV_PCM_IOCTL_PREPARE, NULL, 25000);
            JI("starting_prepare_errno", -e);
            if (e == 0)
                e = write_tone(fd, 0, c.period_frames * 2, c.period_frames, c.period_frames, &w);
            JI("starting_errno", -e);
            JI("starting_ms", now_ms() - t1);
            chk(e != -ETIMEDOUT && now_ms() - t1 < 25000, "starting-bounded");
        }
        e = ioc_t(fd, SNDRV_PCM_IOCTL_DROP, NULL, 15000);
        JI("down_drop_errno", -e);
        chk(e != -ETIMEDOUT, "down-drop-bounded");
        e = ioc_t(fd, SNDRV_PCM_IOCTL_PREPARE, NULL, 15000);
        JI("down_prepare_errno", -e);
        chk(e != -ETIMEDOUT, "down-prepare-bounded");
        if (e == 0) {
            u64 t1 = now_ms();

            e = write_tone(fd, 0, c.period_frames * 2, c.period_frames, c.period_frames, &w);
            JI("down_start_errno", -e);
            JI("down_start_ms", now_ms() - t1);
            chk(now_ms() - t1 < 15000, "down-start-bounded");
        }
        if (reopen) {                                   /* variant: close the old PCM, then a NEW stream must fail (or finish) in bounded time while the server is down */
            char steps[512];
            struct wstat w2;
            u64 elapsed = 0;
            int e2;

            close(fd);
            memset(&w2, 0, sizeof(w2));
            e2 = try_once(RATE / 10, 15000, steps, sizeof(steps), &w2, &elapsed);
            JI("down_new_stream_errno", -e2);
            JI("down_new_stream_ms", elapsed);
            jstr("down_new_stream_steps", steps);
            chk(elapsed < 15000 + 2000, "down-new-stream-bounded");
        }
        JI("reopened", reopen);
        JI("down_phase_ms", now_ms() - down_t0);
        printf("{\"fixture\":\"snd_probe\",\"event\":\"down_done\",\"mode\":\"hot\",\"kind\":\"%s\"}\n", kind);
        fflush(stdout);
    }
    /* phase 3: the server is back */
    chk(wait_file(GO2_FILE, 120000), "go2-arrived");
    if (reopen) {                                       /* the descriptor that survived the outage was closed: the recovery runs on a new one (the PCM has one substream) */
        fd = open_dev(O_RDWR);
        chk(fd >= 0, "reopen");
        if (fd < 0)
            return;
        e = set_hw_base(fd, RATE / 20, RATE / 2, &c);
        chk(e == 0, "reopen-hw-params");
        if (e)
            return;
        set_sw(fd, &c, 0);
    }
    recover(fd, &c);
}

/* ---- mmap-timed: a PipeWire-shaped writer ----------------------------------------------------------------------------------------------------------------- */

/* appl_ptr / hw_ptr go through SNDRV_PCM_IOCTL_SYNC_PTR (what alsa-lib falls back to when the status/control pages cannot be mapped).  The flags of that ioctl are INVERTED with respect to
 * their names (sound/core/pcm_native.c snd_pcm_sync_ptr): SNDRV_PCM_SYNC_PTR_APPL set means "do NOT take appl_ptr from me, return the kernel's", SNDRV_PCM_SYNC_PTR_AVAIL_MIN likewise for
 * avail_min; clear means "apply mine".  So publishing appl_ptr is flags 0 (plus HWSYNC to also refresh hw_ptr), and a pure read is HWSYNC | APPL | AVAIL_MIN.  The buffer itself is mmap'd
 * (SNDRV_PCM_MMAP_OFFSET_DATA), the commit is a plain copy into it (snd_pcm_mmap_begin / snd_pcm_mmap_commit). */
static int sync_ptr(int fd, int publish_appl, unsigned long appl, unsigned avail_min, unsigned long *hw, unsigned long *appl_out, int *state)
{
    struct snd_pcm_sync_ptr sp;
    int e;

    memset(&sp, 0, sizeof(sp));
    sp.flags = SNDRV_PCM_SYNC_PTR_HWSYNC | (publish_appl ? 0 : SNDRV_PCM_SYNC_PTR_APPL) | SNDRV_PCM_SYNC_PTR_AVAIL_MIN;
    sp.c.control.appl_ptr = appl;
    sp.c.control.avail_min = avail_min;
    if (publish_appl)
        sp.flags &= ~(unsigned)SNDRV_PCM_SYNC_PTR_AVAIL_MIN;      /* publish appl_ptr and avail_min together, like alsa-lib's commit */
    e = ioc(fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sp);
    if (e)
        return e;
    if (hw != NULL)
        *hw = sp.s.status.hw_ptr;
    if (appl_out != NULL)
        *appl_out = sp.c.control.appl_ptr;
    if (state != NULL)
        *state = (int)sp.s.status.state;
    return 0;
}

static void mode_mmap_timed(int argc, char **argv)
{
    u64 frames_total = 96000, t0, t_start_ms, t_drain, last_progress;
    unsigned period = 512, buffer = 8192, ahead = 8, chunk = 0, restart_count = 1, a, tick = 0;
    int fd, e, state = 0, sync_err = 0;
    struct cfg c;
    unsigned long appl = 0, hw = 0, boundary;
    u64 written = 0, ticks = 0, short_avail = 0, xruns = 0, first_fail_tick = 0, first_fail_ms = 0, max_late_us = 0;
    unsigned long last_hw = 0;
    int stalled = 0;
    long min_avail = 1l << 30;
    int first_fail_state = 0, failed_state = 0;
    enum { NO_RESTART, DROP_RESTART, XRUN_RESTART } restart = NO_RESTART;
    unsigned long restart_pending = 0;
    u64 restart_periods = 0, restart_partial = 0;
    u8 *map, tmp[4096 * 4];
    long long period_ns, t_start_ns;
    struct timespec ts;

    for (a = 0; (int)a < argc; a++) {
        if ((int)a + 1 < argc && !strcmp(argv[a], "--frames"))
            frames_total = strtoull(argv[++a], NULL, 0);
        else if ((int)a + 1 < argc && !strcmp(argv[a], "--period-frames"))
            period = (unsigned)strtoul(argv[++a], NULL, 0);
        else if ((int)a + 1 < argc && !strcmp(argv[a], "--buffer-frames"))
            buffer = (unsigned)strtoul(argv[++a], NULL, 0);
        else if ((int)a + 1 < argc && !strcmp(argv[a], "--ahead"))
            ahead = (unsigned)strtoul(argv[++a], NULL, 0);
        else if ((int)a + 1 < argc && !strcmp(argv[a], "--chunk-frames"))
            chunk = (unsigned)strtoul(argv[++a], NULL, 0);
        else if (!strcmp(argv[a], "--restart-drop"))
            restart = DROP_RESTART;
        else if (!strcmp(argv[a], "--restart-xrun"))
            restart = XRUN_RESTART;
        else if ((int)a + 1 < argc && !strcmp(argv[a], "--restart-count"))
            restart_count = (unsigned)strtoul(argv[++a], NULL, 0);
    }
    if (period == 0 || period > 4096 || buffer < 2 * period || ahead == 0 || restart_count == 0 || restart_count > 8)
        period = 512, buffer = 8192, ahead = 8;
    if (chunk > 4096) {
        chk(0, "chunk-size");
        return;
    }
    t0 = now_ms();
    hw_access = SNDRV_PCM_ACCESS_MMAP_INTERLEAVED;
    fd = open_dev(O_RDWR);
    chk(fd >= 0, "open");
    if (fd < 0) {
        JI("open_errno", -fd);
        return;
    }
    e = set_hw(fd, SNDRV_PCM_FORMAT_S16_LE, CHANNELS, RATE, period, buffer, &c, 0);
    JI("hw_params_errno", -e);
    chk(e == 0, "hw-params");
    if (e)
        return;
    JI("period_frames", c.period_frames);
    JI("buffer_frames", c.buffer_frames);
    chk(c.period_frames == period && c.buffer_frames == buffer, "geometry");
    period = c.period_frames;
    buffer = c.buffer_frames;
    if (chunk == 0)
        chunk = period;
    e = set_sw(fd, &c, buffer);                         /* no automatic start: the probe starts explicitly; stop_threshold = buffer_size, the ALSA default */
    JI("sw_params_errno", -e);
    chk(e == 0, "sw-params");
    if (e)
        return;
    boundary = sw_boundary ? sw_boundary : (unsigned long)buffer * 1024ul;
    e = ioc(fd, SNDRV_PCM_IOCTL_PREPARE, NULL);
    JI("prepare_errno", -e);
    chk(e == 0, "prepare");
    if (e)
        return;
    map = mmap(NULL, (size_t)buffer * 4u, PROT_READ | PROT_WRITE, MAP_SHARED, fd, SNDRV_PCM_MMAP_OFFSET_DATA);
    JI("mmap_errno", map == MAP_FAILED ? errno : 0);
    chk(map != MAP_FAILED, "mmap");
    if (map == MAP_FAILED)
        return;
#define COMMIT(n) do { \
        unsigned long off_ = appl % buffer; u64 first_ = written; unsigned long k_ = (n), part_; \
        pa_tone_fill(tmp, first_, k_); \
        part_ = off_ + k_ > buffer ? buffer - off_ : k_; \
        memcpy(map + off_ * 4u, tmp, part_ * 4u); \
        if (part_ < k_) memcpy(map, tmp + part_ * 4u, (k_ - part_) * 4u); \
        appl = (appl + k_) % boundary; written += k_; \
        sync_err = sync_ptr(fd, 1, appl, period, &hw, NULL, &state); \
    } while (0)
    for (unsigned int run = 0; ; ++run) {
        /* A 512-frame write into 480-frame periods leaves a short old-stream
         * tail at every restart. The stock driver's XRUN ioctl forces the
         * stop on the retained descriptor even though that tail cannot drain. */
        const unsigned prefill = restart != NO_RESTART ? chunk : period;
        for (a = 0; a < ahead && written + prefill <= frames_total && written + prefill <= buffer; a++) {
            COMMIT(prefill);
            if (sync_err)
                break;
        }
        chk(sync_err == 0, "prefill");
        unsigned long kappl = ~0ul;
        if (sync_ptr(fd, 0, appl, period, &hw, &kappl, &state) == 0)
            chk(kappl == appl, "appl-ptr-published");
        e = ioc(fd, SNDRV_PCM_IOCTL_START, NULL);
        chk(e == 0, "start");
        if (run == restart_count || restart == NO_RESTART || e || sync_err)
            break;
        restart_periods = written / period;
        restart_partial = written % period;
        sync_err = sync_ptr(fd, 0, appl, period, &hw, NULL, &state);
        if (sync_err)
            break;
        restart_pending = appl - hw;
        chk(state == SNDRV_PCM_STATE_RUNNING && restart_pending >= period && restart_pending <= buffer,
                "restart-with-pending-periods");
        if (restart == DROP_RESTART) {
            e = ioc_t(fd, SNDRV_PCM_IOCTL_DROP, NULL, 1000);
            chk(!e, "restart-drop");
        } else {
            e = ioc_t(fd, SNDRV_PCM_IOCTL_XRUN, NULL, 1000);
            chk(!e && pcm_state(fd) == SNDRV_PCM_STATE_XRUN, "restart-xrun");
        }
        if (e)
            break;
        e = ioc_t(fd, SNDRV_PCM_IOCTL_PREPARE, NULL, 1000);
        chk(!e, "restart-prepare");
        if (e)
            break;
        appl = hw = written = 0;
    }
    JI("start_errno", -e);
    JI("restart_periods", restart_periods);
    JI("restart_partial_frames", restart_partial);
    JI("restart_pending_frames", restart_pending);
    JI("restart_count", restart == NO_RESTART ? 0 : restart_count);
    clock_gettime(CLOCK_MONOTONIC, &ts);
    t_start_ns = (long long)ts.tv_sec * 1000000000ll + ts.tv_nsec;
    t_start_ms = now_ms();
    last_progress = t_start_ms;
    period_ns = (long long)chunk * 1000000000ll / (long long)RATE;
    while (sync_err == 0 && e == 0 && written < frames_total) {
        long long deadline = t_start_ns + (long long)(++tick) * period_ns, nowns;
        unsigned long avail_f;
        long av;
        u64 n;

        ts.tv_sec = deadline / 1000000000ll;
        ts.tv_nsec = deadline % 1000000000ll;
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
            ;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        nowns = (long long)ts.tv_sec * 1000000000ll + ts.tv_nsec;
        if (nowns - deadline > (long long)max_late_us * 1000ll)
            max_late_us = (u64)((nowns - deadline) / 1000);
        sync_err = sync_ptr(fd, 0, appl, period, &hw, NULL, &state);
        if (sync_err)
            break;
        if (last_hw != hw) {
            last_hw = hw;
            last_progress = now_ms();
        } else if (now_ms() - last_progress >= 600) {
            /* Stay RUNNING long enough for the native TX ring snapshot, but
             * return the PCM cursors rather than being killed by timeout(1). */
            stalled = 1;
            break;
        }
        av = (long)hw + (long)buffer - (long)appl;                    /* playback avail, modulo the boundary */
        if (av < 0)
            av += (long)boundary;
        if ((unsigned long)av >= boundary)
            av -= (long)boundary;
        avail_f = (unsigned long)av;
        if (state == SNDRV_PCM_STATE_XRUN || avail_f > buffer) {      /* hw_ptr caught up with (or passed) appl_ptr */
            xruns++;
            if (!first_fail_tick) {
                first_fail_tick = tick;
                first_fail_ms = now_ms() - t_start_ms;
                first_fail_state = state;
            }
            failed_state = state;
            break;
        }
        if ((long)avail_f < min_avail)
            min_avail = (long)avail_f;
        n = frames_total - written < chunk ? frames_total - written : chunk;
        if (avail_f < n) {                                            /* no room: the application would have waited */
            short_avail++;
            continue;
        }
        COMMIT(n);
        ticks++;
        if (sync_err)
            break;
        sync_err = sync_ptr(fd, 0, appl, period, &hw, NULL, &state);   /* "check snd_pcm_avail after each commit" */
        if (sync_err)
            break;
        av = (long)hw + (long)buffer - (long)appl;
        if (av < 0)
            av += (long)boundary;
        if (state == SNDRV_PCM_STATE_XRUN || (unsigned long)av > buffer) {
            xruns++;
            if (!first_fail_tick) {
                first_fail_tick = tick;
                first_fail_ms = now_ms() - t_start_ms;
                first_fail_state = state;
            }
            failed_state = state;
            break;
        }
    }
    /* The stock virtio-snd driver sends whole periods only: a sub-period tail is copied into its buffer but never handed to the device, hw_ptr never reaches appl_ptr and snd_pcm_drain() times out with
     * EIO (and the tail is lost).  Real writers pad the last period with silence (aplay does; so do PipeWire / PulseAudio, which always write whole periods). */
    {
        unsigned long pad = 0;

        if (!stalled && sync_err == 0 && xruns == 0 && written == frames_total && written % period != 0) {
            unsigned long off_ = appl % buffer, part_;

            pad = period - written % period;
            memset(tmp, 0, (size_t)pad * 4u);
            part_ = off_ + pad > buffer ? buffer - off_ : pad;
            memcpy(map + off_ * 4u, tmp, part_ * 4u);
            if (part_ < pad)
                memcpy(map, tmp + part_ * 4u, (pad - part_) * 4u);
            appl = (appl + pad) % boundary;
            sync_err = sync_ptr(fd, 1, appl, period, &hw, NULL, &state);
        }
        JI("pad_frames", pad);
    }
    JI("sync_errno", -sync_err);
    JI("frames_written", written);
    JI("ticks", ticks);
    JI("short_avail", short_avail);
    JI("xruns", xruns);
    JI("stalled", stalled);
    JI("appl_ptr_before_drain", appl);
    JI("hw_ptr_before_drain", hw);
    JI("first_fail_tick", first_fail_tick);
    JI("first_fail_ms", first_fail_ms);
    JI("first_fail_state", first_fail_state);
    JI("fail_state", failed_state);
    JI("min_avail_frames", min_avail == (1l << 30) ? -1 : min_avail);
    JI("max_late_us", max_late_us);
    JI("periods_played_before_drain", hw / period);
    JI("write_ms", now_ms() - t_start_ms);
    chk(sync_err == 0, "sync-ptr");
    chk(xruns == 0, "no-xruns");
    chk(!stalled, "hw-ptr-progress");
    chk(written == frames_total, "all-frames-written");
    if (!stalled && sync_err == 0 && xruns == 0 && e == 0 && written == frames_total) {
        const unsigned int drain_ms = restart == NO_RESTART ? (unsigned int)(buffer * 1000ull / RATE) + 20000 : 1000;

        t_drain = now_ms();
        e = ioc_t(fd, SNDRV_PCM_IOCTL_DRAIN, NULL, drain_ms);
        JI("drain_errno", -e);
        JI("drain_ms", now_ms() - t_drain);
        chk(e == 0, "drain");
    }
    JI("wall_ms", now_ms() - t0);
    JI("state_end", pcm_state(fd));
    if (stalled || nfailed)
        (void)ioc_t(fd, SNDRV_PCM_IOCTL_DROP, NULL, 1000);
    munmap(map, (size_t)buffer * 4u);
    e = ioc_t(fd, SNDRV_PCM_IOCTL_HW_FREE, NULL, 1000);
    chk(e == 0 || e == -EBADFD, "hw-free");
    close(fd);
}

static void mode_wav(int argc, char **argv)
{
    static u8 pcm[PA_TONE_BYTES];
    u8 h[44];
    FILE *f;

    if (argc < 1) {
        chk(0, "path");
        return;
    }
    f = fopen(argv[0], "wb");
    chk(f != NULL, "open");
    if (f == NULL)
        return;
    pa_tone_fill(pcm, 0, PA_TONE_FRAMES);
    pa_wav_header(h, PA_TONE_BYTES);
    chk(fwrite(h, 1, 44, f) == 44 && fwrite(pcm, 1, sizeof(pcm), f) == sizeof(pcm), "write");
    chk(fclose(f) == 0, "close");
    JI("bytes", 44 + PA_TONE_BYTES);
}

static void touch(const char *mode, const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT, 0644);

    if (fd >= 0)
        close(fd);
    printf("{\"fixture\":\"snd_probe\",\"mode\":\"%s\",\"ok\":%s,\"failed\":[]}\n", mode, fd >= 0 ? "true" : "false");
}

int main(int argc, char **argv)
{
    const char *mode;
    int a, n = 0, ok;
    char *rest[16];

    if (argc < 2) {
        fprintf(stderr, "usage: snd_probe {cards|info|params|tone|mmap-timed|tryplay|xrun|drop|loop|hot|go|go2|wav} [args] [--dev PATH] [--ioctl-ms N]\n");
        return 2;
    }
    mode = argv[1];
    for (a = 2; a < argc; a++) {
        if (a + 1 < argc && !strcmp(argv[a], "--dev")) {
            dev_path = argv[++a];
            dev_given = 1;
        }
        else if (a + 1 < argc && !strcmp(argv[a], "--ioctl-ms"))
            ioctl_ms = (unsigned)strtoul(argv[++a], NULL, 0);
        else if (n < 16)
            rest[n++] = argv[a];
    }
    install_watchdog();
    if (!strcmp(mode, "go")) {
        touch("go", GO_FILE);
        return 0;
    }
    if (!strcmp(mode, "go2")) {
        touch("go2", GO2_FILE);
        return 0;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    jraw("{\"fixture\":\"snd_probe\",\"mode\":\"%s\"", mode);
    if (!strcmp(mode, "cards"))
        mode_cards();
    else if (!strcmp(mode, "info"))
        mode_info();
    else if (!strcmp(mode, "params"))
        mode_params();
    else if (!strcmp(mode, "tone"))
        mode_tone(n, rest);
    else if (!strcmp(mode, "tryplay"))
        mode_tryplay(n, rest);
    else if (!strcmp(mode, "xrun"))
        mode_xrun();
    else if (!strcmp(mode, "drop"))
        mode_drop();
    else if (!strcmp(mode, "loop"))
        mode_loop(n, rest);
    else if (!strcmp(mode, "hot"))
        mode_hot(n, rest);
    else if (!strcmp(mode, "mmap-timed"))
        mode_mmap_timed(n, rest);
    else if (!strcmp(mode, "wav"))
        mode_wav(n, rest);
    else {
        fprintf(stderr, "unknown mode %s\n", mode);
        return 2;
    }
    ok = nfailed == 0;
    jraw(",\"ok\":%s,\"failed\":[%s]}", ok ? "true" : "false", failed);
    puts(jbuf);
    return ok ? 0 : 1;
}
