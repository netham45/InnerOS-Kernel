/*
 * dev_snd_pa.c - the FreeBSD-side PulseAudio native-protocol CLIENT of the virtio-snd device.  See dev_snd.h for the contract; the device logic is in dev_snd.c.
 *
 * ============================================================================================================================================================
 * WIRE FORMAT  (what this client SENDS and EXPECTS: the reference for a fake peer.  Source: PulseAudio 17.0 pulsecore/native-common.h, protocol-native.c, pstream.c, tagstruct.c)
 * ============================================================================================================================================================
 * Transport: AF_UNIX SOCK_STREAM, connectat(dirfd, cfg.socket_name), no SCM_CREDS, no shared memory (the AUTH version carries no SHM/MEMFD flag bits).
 * Frame = 20-byte descriptor (five big-endian u32: LENGTH, CHANNEL, OFFSET_HI, OFFSET_LO, FLAGS) + LENGTH payload bytes.
 *   control packet: CHANNEL = 0xFFFFFFFF, OFFSET_HI = OFFSET_LO = FLAGS = 0, payload = a tagstruct.
 *   memblock (client -> server only): CHANNEL = the stream's channel (index) from the CREATE reply, OFFSET_HI = OFFSET_LO = 0, FLAGS = 0 (seek mode RELATIVE, no SHM bits), LENGTH = PCM bytes
 *   (a multiple of the 4-byte frame, at most 32768, never more than the outstanding REQUEST credit).  The server never sends memblocks to this client: one is a protocol violation.
 * Tagstruct items (big-endian): 'L' u32 | 'B' u8 | 'r' s64 | 'U' u64 usec | 't' NUL-terminated string | 'N' null string | '1'/'0' boolean | 'x' u32 length + bytes |
 *   'a' sample spec {u8 format, u8 channels, u32 rate} | 'm' channel map {u8 channels, u8 position[channels]} | 'v' cvolume {u8 channels, u32 volume[channels]} |
 *   'P' proplist: repeated {'t' key, 'L' length, 'x' length + data}, terminated by 'N' | 'f' format info {'B' encoding, 'P' proplist}.
 * Every command starts with 'L' command, 'L' tag.  Replies: 'L' REPLY(2), 'L' tag (echo) + fields; errors: 'L' ERROR(0), 'L' tag, 'L' error code.  Notifications carry tag 0xFFFFFFFF.
 *
 * CLIENT -> SERVER (in this order, one request at a time during setup; each reply is awaited, at most cfg.io_timeout_ms for the whole reply):
 *   1. AUTH (8):                 'L' 8, 'L' tag, 'L' 35 (protocol version, no flag bits), 'x' 256 (a cookie of zeros; the server runs auth-anonymous=1)
 *      reply:                    'L' REPLY, 'L' tag, 'L' server version (low 16 bits must be >= 21; the flag bits are ignored: no SHM is ever used)
 *   2. SET_CLIENT_NAME (9):      'L' 9, 'L' tag, 'P' {application.name = "InnerOS Audio", application.id = "org.lkl.virtio-snd"}
 *      reply:                    'L' REPLY, 'L' tag, 'L' client index
 *   3. CREATE_PLAYBACK_STREAM (3): 'L' 3, 'L' tag, 'a' {S16LE=3, 2, 48000}, 'm' {2, FRONT_LEFT=1, FRONT_RIGHT=2}, 'L' sink index 0xFFFFFFFF, 'N' (sink name: the default sink),
 *                                'L' maxlength, '0' corked=false, 'L' tlength, 'L' prebuf, 'L' minreq, 'L' syncid 0, 'v' {2, 0x10000, 0x10000},
 *                                then (version >= 12) seven booleans all '0' (no_remap, no_remix, fix_format, fix_rate, fix_channels, no_move, variable_rate),
 *                                (>= 13) '0' muted, '0' adjust_latency, 'P' {media.name = "InnerOS Audio playback", media.role = "music"},
 *                                (>= 14) '0' volume_set, '0' early_requests, (>= 15) '0' muted_set, '0' dont_inhibit_auto_suspend, '0' fail_on_suspend,
 *                                (>= 17) '0' relative_volume, (>= 18) '0' passthrough, (>= 21) 'B' 0 (no formats)
 *      reply:                    'L' REPLY, 'L' tag, 'L' channel (the stream index: the memblock CHANNEL), 'L' sink input index, 'L' missing (the initial REQUEST credit in bytes),
 *                                'L' maxlength, 'L' tlength, 'L' prebuf, 'L' minreq (the granted attributes), 'a' sample spec (must equal the request), 'm' channel map,
 *                                'L' sink index, 't' sink name, bool suspended, 'U' sink latency usec, 'f' format info.  Any item missing, malformed or out of bounds loses the stream.
 *   4. memblock frames (see above), only up to the credit.
 *   5. DRAIN_PLAYBACK_STREAM (12): 'L' 12, 'L' tag, 'L' channel.  Fire and forget; the reply (REPLY or ERROR with that tag) is accepted at any time and clears the drain.
 *   6. FLUSH_PLAYBACK_STREAM (42), optionally PREBUF_PLAYBACK_STREAM (60) after a DRAIN: 'L' command, 'L' tag, 'L' channel.  Replies are tracked without waiting; the stream and connection stay alive across a PCM restart.
 *   7. DELETE_PLAYBACK_STREAM (4): 'L' 4, 'L' tag, 'L' channel.  Fire and forget: the connection is closed right after.
 *
 * SERVER -> CLIENT accepted at any time after the AUTH reply (anything else, an unexpected reply tag, a memblock, a descriptor with a non-zero offset/flags, a payload longer than 8192 bytes or
 * shorter than 10 loses the stream):
 *   REQUEST (61)                 'L' 61, 'L' tag, 'L' channel, 'L' nbytes: flow-control credit += nbytes (channel must be ours; credit beyond 4 * maxlength + 1 MiB is a violation)
 *   UNDERFLOW (63)               'L' 63, 'L' tag, 'L' channel [, 'r' write index]
 *   OVERFLOW (62)                'L' 62, 'L' tag, 'L' channel
 *   PLAYBACK_STREAM_KILLED (64)  'L' 64, 'L' tag, 'L' channel: the stream is lost
 *   STARTED (86), PLAYBACK_STREAM_SUSPENDED (76), PLAYBACK_STREAM_MOVED (78), PLAYBACK_BUFFER_ATTR_CHANGED (94), PLAYBACK_STREAM_EVENT (92): 'L' cmd, 'L' tag, 'L' channel, ...: validated and ignored
 *   CLIENT_EVENT (91)            'L' 91, 'L' tag, 't' event, 'P': ignored
 * Nothing else: in particular no SHM commands (REGISTER_MEMFD_SHMID 103, ENABLE_SRBCHANNEL 101) and no SUBSCRIBE_EVENT.
 *
 * Reading: the handshake reads frames with blocking receives (a slice at a time) and an ABSOLUTE deadline per reply; the steady state reads only the bytes kevent says are there (spa_read).  A
 * frame must be complete within io_timeout_ms of its first byte (the device checks p->rx_since_ms), so a slow-drip server loses the stream.
 * ============================================================================================================================================================
 */
#include "dev_snd.h"
#include "fd_acct.h"
#include "lkl_ft.h"
#include "lkl_mw.h"

#define KB (dev_kabi)

struct fb_iovec { void *base; unsigned long len; };
struct fb_msghdr {
    void *name;
    unsigned namelen, pad0;
    struct fb_iovec *iov;
    int iovlen, pad1;
    void *control;
    unsigned controllen;
    int flags;
};
_Static_assert(sizeof(struct fb_msghdr) == 48 && sizeof(struct fb_iovec) == 16, "amd64 msghdr/iovec");
struct fb_sockaddr_un {
    u8 len, family;
    char path[104];
};
_Static_assert(sizeof(struct fb_sockaddr_un) == 106, "FreeBSD sockaddr_un");
struct fb_timeval { lkl_s64 sec, usec; };

#define SPA_CMD_ERROR           0u
#define SPA_CMD_REPLY           2u
#define SPA_CMD_CREATE_PLAYBACK 3u
#define SPA_CMD_DELETE_PLAYBACK 4u
#define SPA_CMD_AUTH            8u
#define SPA_CMD_SET_CLIENT_NAME 9u
#define SPA_CMD_DRAIN_PLAYBACK  12u
#define SPA_CMD_FLUSH_PLAYBACK  42u
#define SPA_CMD_PREBUF_PLAYBACK 60u
#define SPA_CMD_REQUEST         61u
#define SPA_CMD_OVERFLOW        62u
#define SPA_CMD_UNDERFLOW       63u
#define SPA_CMD_KILLED          64u
#define SPA_CMD_SUSPENDED       76u
#define SPA_CMD_MOVED           78u
#define SPA_CMD_STARTED         86u
#define SPA_CMD_CLIENT_EVENT    91u
#define SPA_CMD_STREAM_EVENT    92u
#define SPA_CMD_ATTR_CHANGED    94u
#define SPA_VERSION             35u
#define SPA_VERSION_MIN         21u
#define SPA_COOKIE_LEN          256u
#define SPA_INVALID             0xffffffffu
#define SPA_SAMPLE_S16LE        3u
#define SPA_RATE                48000u
#define SPA_VOLUME_NORM         0x10000u
#define SPA_SOCKBUF             (64 * 1024)
#define SPA_READ_MAX            (64u * 1024u)        /* bytes one spa_read consumes: the rest is picked up by the re-armed registration */
#define SB_EACCES               13

/* ---- time, deadlines --------------------------------------------------------------------------------------------------------------------------------------------- */

u64
snd_now_ms(void)
{
    struct { lkl_s64 sec, nsec; } ts;

    DK(nanouptime)(&ts);
    return (u64)ts.sec * 1000u + (u64)ts.nsec / 1000000u;
}

static long
td_rv0(void *td)
{
    return *(volatile long *)((char *)td + KB->thread_td_retval);
}

/* A step that could not make progress: SB_ECANCELED when the device stops or the core is DEAD, SB_ETIMEDOUT when the deadline passed, else 0 (keep waiting). */
static int
spa_expired(struct snd_dev *d, u64 deadline)
{
    if (snd_should_abort(d))
        return SB_ECANCELED;
    if (snd_now_ms() >= deadline) {
        SST_ADD(io_timeouts, 1);
        return SB_ETIMEDOUT;
    }
    return 0;
}

static u64
spa_deadline(struct snd_dev *d)
{
    return snd_now_ms() + d->cfg.io_timeout_ms;
}

/* ---- tagstruct writer / reader ---------------------------------------------------------------------------------------------------------------------------------- */

static u32
be32(const u8 *b)
{
    return ((u32)b[0] << 24) | ((u32)b[1] << 16) | ((u32)b[2] << 8) | b[3];
}

struct spa_w { u8 *b; u32 cap, len; int err; };

static void
w_raw(struct spa_w *w, const void *p, u32 n)
{
    if (w->err || n > w->cap - w->len) {
        w->err = 1;
        return;
    }
    dev_memcpy(w->b + w->len, p, n);
    w->len += n;
}

static void
w_be32(struct spa_w *w, u32 v)
{
    u8 b[4] = { (u8)(v >> 24), (u8)(v >> 16), (u8)(v >> 8), (u8)v };

    w_raw(w, b, 4);
}

static void w_u8raw(struct spa_w *w, u8 v) { w_raw(w, &v, 1); }
static void w_u32(struct spa_w *w, u32 v) { w_u8raw(w, 'L'); w_be32(w, v); }
static void w_u8(struct spa_w *w, u8 v) { w_u8raw(w, 'B'); w_u8raw(w, v); }
static void w_bool(struct spa_w *w, int v) { w_u8raw(w, v ? '1' : '0'); }

static void
w_str(struct spa_w *w, const char *s)
{
    u32 n = 0;

    if (s == NULL) {
        w_u8raw(w, 'N');
        return;
    }
    while (s[n] != '\0')
        n++;
    w_u8raw(w, 't');
    w_raw(w, s, n + 1);
}

static void
w_arb(struct spa_w *w, const void *p, u32 n)
{
    w_u8raw(w, 'x');
    w_be32(w, n);
    w_raw(w, p, n);
}

static void
w_prop(struct spa_w *w, const char *key, const char *val)
{
    u32 n = 0;

    while (val[n] != '\0')
        n++;
    w_str(w, key);
    w_u32(w, n + 1);
    w_arb(w, val, n + 1);
}

static void
w_command(struct spa_w *w, u8 *buf, u32 cap, u32 cmd, u32 tag)
{
    w->b = buf;
    w->cap = cap;
    w->len = SPA_DESC_LEN;
    w->err = 0;
    w_u32(w, cmd);
    w_u32(w, tag);
}

/* Fill the descriptor of a control packet and return the total length to send (0 on a writer error). */
static u32
w_finish_control(struct spa_w *w)
{
    u32 pl = w->len - SPA_DESC_LEN, i;
    u32 d[5] = { pl, SPA_INVALID, 0, 0, 0 };

    if (w->err)
        return 0;
    for (i = 0; i < 5; i++) {
        w->b[4 * i] = (u8)(d[i] >> 24);
        w->b[4 * i + 1] = (u8)(d[i] >> 16);
        w->b[4 * i + 2] = (u8)(d[i] >> 8);
        w->b[4 * i + 3] = (u8)d[i];
    }
    return w->len;
}

struct spa_ts { const u8 *d; u32 len, pos; };

static int
t_tag(struct spa_ts *t, u8 tag)
{
    if (t->pos >= t->len || t->d[t->pos] != tag)
        return -1;
    t->pos++;
    return 0;
}

static int
t_u32(struct spa_ts *t, u32 *v)
{
    if (t->len - t->pos < 5 || t->d[t->pos] != 'L')
        return -1;
    *v = ((u32)t->d[t->pos + 1] << 24) | ((u32)t->d[t->pos + 2] << 16) | ((u32)t->d[t->pos + 3] << 8) | t->d[t->pos + 4];
    t->pos += 5;
    return 0;
}

static int
t_u8(struct spa_ts *t, u8 *v)
{
    if (t->len - t->pos < 2 || t->d[t->pos] != 'B')
        return -1;
    *v = t->d[t->pos + 1];
    t->pos += 2;
    return 0;
}

static int
t_bool(struct spa_ts *t, int *v)
{
    if (t->pos >= t->len || (t->d[t->pos] != '1' && t->d[t->pos] != '0'))
        return -1;
    *v = t->d[t->pos] == '1';
    t->pos++;
    return 0;
}

static int
t_skip64(struct spa_ts *t, u8 tag)                  /* 'U' usec, 'R' u64, 'r' s64, 'T' timeval needs 9 / 9 / 9 / 9 bytes */
{
    if (t->len - t->pos < 9 || t->d[t->pos] != tag)
        return -1;
    t->pos += 9;
    return 0;
}

static int
t_usec(struct spa_ts *t, u64 *v)
{
    if (t->len - t->pos < 9 || t->d[t->pos] != 'U')
        return -1;
    *v = ((u64)be32(t->d + t->pos + 1) << 32) | be32(t->d + t->pos + 5);
    t->pos += 9;
    return 0;
}

/* A string: 't' bytes NUL, or 'N'.  At most `max` bytes (without the NUL). */
static int
t_str(struct spa_ts *t, u32 max, int *isnull)
{
    u32 i;

    if (t->pos >= t->len)
        return -1;
    if (t->d[t->pos] == 'N') {
        t->pos++;
        if (isnull != NULL)
            *isnull = 1;
        return 0;
    }
    if (t->d[t->pos] != 't')
        return -1;
    if (isnull != NULL)
        *isnull = 0;
    for (i = t->pos + 1; i < t->len && i - (t->pos + 1) <= max; i++)
        if (t->d[i] == '\0') {
            t->pos = i + 1;
            return 0;
        }
    return -1;
}

static int
t_sample_spec(struct spa_ts *t, u8 *fmt, u8 *ch, u32 *rate)
{
    if (t->len - t->pos < 7 || t->d[t->pos] != 'a')
        return -1;
    *fmt = t->d[t->pos + 1];
    *ch = t->d[t->pos + 2];
    *rate = ((u32)t->d[t->pos + 3] << 24) | ((u32)t->d[t->pos + 4] << 16) | ((u32)t->d[t->pos + 5] << 8) | t->d[t->pos + 6];
    t->pos += 7;
    return 0;
}

static int
t_channel_map(struct spa_ts *t)
{
    u8 n;

    if (t->len - t->pos < 2 || t->d[t->pos] != 'm')
        return -1;
    n = t->d[t->pos + 1];
    if (n > 32 || t->len - t->pos - 2 < n)
        return -1;
    t->pos += 2u + n;
    return 0;
}

/* 'P' then {'t' key, 'L' length, 'x' length + data}* then 'N'. */
static int
t_proplist(struct spa_ts *t)
{
    u32 entries = 0;

    if (t_tag(t, 'P') != 0)
        return -1;
    for (;;) {
        int isnull = 0;
        u32 len, alen;

        if (t_str(t, 1024, &isnull) != 0)
            return -1;
        if (isnull)
            return 0;
        if (++entries > 128 || t_u32(t, &len) != 0 || t_tag(t, 'x') != 0 || t->len - t->pos < 4)
            return -1;
        alen = ((u32)t->d[t->pos] << 24) | ((u32)t->d[t->pos + 1] << 16) | ((u32)t->d[t->pos + 2] << 8) | t->d[t->pos + 3];
        t->pos += 4;
        if (alen != len || alen > t->len - t->pos)
            return -1;
        t->pos += alen;
    }
}

static int
t_format_info(struct spa_ts *t)
{
    u8 enc;

    if (t_tag(t, 'f') != 0 || t_u8(t, &enc) != 0)
        return -1;
    return t_proplist(t);
}

/* ---- descriptors, the socket ------------------------------------------------------------------------------------------------------------------------------------- */

void
spa_init(struct snd_pa *p)
{
    dev_memset(p, 0, sizeof(*p));
    p->fd = -1;
}

void
spa_close(struct snd_dev *d, struct snd_pa *p)
{
    void *td = dev_curthread();

    (void)d;
    if (p->fd >= 0) {
        (void)DK(kern_close)(td, p->fd);
        SST_SUB(native_fds, 1);
        lkl_fd_acct_close(LKL_FA_SND);
    }
    if (p->fp != NULL)
        (void)DK(fdrop)(p->fp, td);
    spa_init(p);
}

int
spa_connect(struct snd_dev *d, struct snd_pa *p)
{
    void *td = dev_curthread();
    struct fb_sockaddr_un sa;
    struct fb_timeval tv;
    unsigned long nl = 0;
    int e, fd, v;

    spa_init(p);
    SST_ADD(pa_connects, 1);
    while (nl < sizeof(d->cfg.socket_name) && d->cfg.socket_name[nl] != '\0')
        nl++;
    if (nl == 0 || nl >= sizeof(sa.path))
        return SB_EINVAL;
    dev_memset(&sa, 0, sizeof(sa));
    sa.family = SB_AF_UNIX;
    sa.len = (u8)(2 + nl + 1);
    dev_memcpy(sa.path, d->cfg.socket_name, nl);
    e = DK(kern_socket)(td, SB_AF_UNIX, SB_SOCK_STREAM, 0);
    if (e != 0)
        return e;
    fd = (int)td_rv0(td);
    SST_ADD(native_fds, 1);
    lkl_fd_acct_open(LKL_FA_SND);
    p->fd = fd;
    tv.sec = SND_SLICE_MS / 1000u;
    tv.usec = (SND_SLICE_MS % 1000u) * 1000;
    e = DK(kern_setsockopt)(td, fd, SB_SOL_SOCKET, SB_SO_RCVTIMEO, &tv, (int)KB->k_UIO_SYSSPACE, sizeof(tv));
    if (e == 0)
        e = DK(kern_setsockopt)(td, fd, SB_SOL_SOCKET, SB_SO_SNDTIMEO, &tv, (int)KB->k_UIO_SYSSPACE, sizeof(tv));
    if (e != 0)
        goto fail;                                      /* without timeouts a blocked step could never notice stop/DEAD */
    v = SPA_SOCKBUF;
    (void)DK(kern_setsockopt)(td, fd, SB_SOL_SOCKET, SB_SO_SNDBUF, &v, (int)KB->k_UIO_SYSSPACE, sizeof(v));
    (void)DK(kern_setsockopt)(td, fd, SB_SOL_SOCKET, SB_SO_RCVBUF, &v, (int)KB->k_UIO_SYSSPACE, sizeof(v));
    e = DK(kern_connectat)(td, d->dir_fd, fd, &sa);
    if (e == 0)
        e = DK(fget)(td, fd, NULL, &p->fp);
    if (e != 0) {
        p->fp = NULL;
        goto fail;
    }
    p->so = *(void **)((char *)p->fp + KB->file_f_data);
    p->next_tag = 1;
    return 0;
fail:
    spa_close(d, p);
    return e;
}

/* Send `len` bytes: the whole frame within io_timeout_ms (a slice at a time, so stop/DEAD is noticed). */
static int
spa_send(struct snd_dev *d, struct snd_pa *p, const void *buf, u32 len)
{
    void *td = dev_curthread();
    const u8 *b = buf;
    u64 deadline = spa_deadline(d);

    while (len != 0) {
        struct fb_iovec iov;
        struct fb_msghdr mh;
        int e;

        iov.base = (void *)b;
        iov.len = len;
        dev_memset(&mh, 0, sizeof(mh));
        mh.iov = &iov;
        mh.iovlen = 1;
        e = DK(kern_sendit)(td, p->fd, &mh, SB_MSG_NOSIGNAL, NULL, (int)KB->k_UIO_SYSSPACE);
        if (e == 0) {
            long n = td_rv0(td);

            if (n <= 0 || (u32)n > len)
                return SB_EPIPE;
            b += n;
            len -= (u32)n;
            continue;
        }
        if (e == SB_EAGAIN || e == SB_EINTR || e == DEV_B_ERESTART) {
            int x = spa_expired(d, deadline);

            if (x != 0)
                return x;
            continue;
        }
        return e;
    }
    return 0;
}

/* One soreceive of at most `want` bytes (blocking up to a slice).  0 with *got > 0, SB_EAGAIN on a slice timeout, SB_ECONNRESET on EOF, or the error. */
static int
spa_recv_some(struct snd_dev *d, struct snd_pa *p, void *buf, u32 want, u32 *got)
{
    void *td = dev_curthread();
    u8 uiob[160] __attribute__((aligned(8)));
    struct fb_iovec iov;
    int flags = 0, e;
    long resid;

    (void)d;
    iov.base = buf;
    iov.len = want;
    dev_memset(uiob, 0, sizeof(uiob));
    *(void **)(uiob + KB->uio_uio_iov) = &iov;
    *(int *)(uiob + KB->uio_uio_iovcnt) = 1;
    *(long long *)(uiob + KB->uio_uio_offset) = 0;
    *(long *)(uiob + KB->uio_uio_resid) = (long)want;
    *(int *)(uiob + KB->uio_uio_segflg) = (int)KB->k_UIO_SYSSPACE;
    *(int *)(uiob + KB->uio_uio_rw) = 0;                /* UIO_READ */
    *(void **)(uiob + KB->uio_uio_td) = td;
    {   /* a blocking receive of the PulseAudio socket (SO_RCVTIMEO = one slice): the time it slept, and whether the slice ran out (EAGAIN); the kernel's sbwait owns the wake, so no missed wake is claimed */
        lkl_u64 w0 = lkl_mw_now(), w1;

        e = DK(soreceive)(p->so, NULL, uiob, NULL, NULL, &flags);
        w1 = lkl_mw_now();
        lkl_mw_wait_done(LKL_MW_SITE("snd.pa_recv"), w1 >= w0 ? w1 - w0 : 0, e == SB_EAGAIN);
    }
    if (e != 0)
        return e;
    resid = *(long *)(uiob + KB->uio_uio_resid);
    if (resid < 0 || (u32)resid > want)
        return SB_EPROTO;
    *got = want - (u32)resid;
    if (*got == 0)
        return SB_ECONNRESET;                           /* EOF: the server closed its end */
    return 0;
}

/* ---- the incremental parser ----------------------------------------------------------------------------------------------------------------------------------------- */

u32
spa_need(const struct snd_pa *p)
{
    u32 n = p->rx_stage == 0 ? SPA_DESC_LEN - p->rx_have : p->pl_len - p->rx_have;

    return n == 0 ? 1 : n;
}

static int
spa_chan_ok(const struct snd_pa *p, u32 chan)
{
    return p->stream != 0 && chan == p->channel;
}

static u64
spa_credit_cap(const struct snd_pa *p)
{
    return 4ull * p->maxlength + (1u << 20);
}

/* One complete control packet (p->pl, p->pl_len). */
static int
spa_dispatch(struct snd_dev *d, struct snd_pa *p, u32 *events)
{
    struct spa_ts t = { p->pl, p->pl_len, 0 };
    u32 cmd, tag, chan, n;

    (void)d;
    if (t_u32(&t, &cmd) != 0 || t_u32(&t, &tag) != 0)
        return SB_EPROTO;
    switch (cmd) {
    case SPA_CMD_REPLY:
    case SPA_CMD_ERROR: {
        u32 i;

        if (p->wait_tag != 0 && tag == p->wait_tag) {
            p->have_reply = 1;
            p->reply_cmd = cmd;
            p->reply_tag = tag;
            p->reply_len = p->pl_len;
            return 0;
        }
        for (i = 0; i < p->ndrain; i++)
            if (p->drain_tags[i] == tag) {
                p->drain_tags[i] = p->drain_tags[--p->ndrain];
                if (p->ndrain == 0)
                    *events |= SPA_EV_DRAIN_ACK;
                return 0;
            }
        for (i = 0; i < p->nreset; i++)
            if (p->reset_tags[i] == tag) {
                p->reset_tags[i] = p->reset_tags[--p->nreset];
                return cmd == SPA_CMD_REPLY ? 0 : SB_EPROTO;
            }
        return SB_EPROTO;                                   /* a reply nobody asked for */
    }
    case SPA_CMD_REQUEST:
        if (t_u32(&t, &chan) != 0 || t_u32(&t, &n) != 0 || t.pos != t.len || !spa_chan_ok(p, chan))
            return SB_EPROTO;
        SST_ADD(pa_requests, 1);
        p->credit += n;
        p->requested_total += n;
        p->req_batch += n;
        if (p->credit > spa_credit_cap(p))
            return SB_EPROTO;
        if (n != 0)
            *events |= SPA_EV_REQUEST;
        return 0;
    case SPA_CMD_UNDERFLOW:
        if (t_u32(&t, &chan) != 0 || !spa_chan_ok(p, chan))
            return SB_EPROTO;
        if (t.pos != t.len && (t_skip64(&t, 'r') != 0 || t.pos != t.len))
            return SB_EPROTO;
        SST_ADD(pa_underflows, 1);
        *events |= SPA_EV_UNDERFLOW;
        return 0;
    case SPA_CMD_OVERFLOW:
        if (t_u32(&t, &chan) != 0 || t.pos != t.len || !spa_chan_ok(p, chan))
            return SB_EPROTO;
        return 0;
    case SPA_CMD_KILLED:
        if (t_u32(&t, &chan) != 0 || t.pos != t.len || !spa_chan_ok(p, chan))
            return SB_EPROTO;
        return SB_ECONNRESET;                               /* the server removed our stream */
    case SPA_CMD_STARTED:
    case SPA_CMD_SUSPENDED:
    case SPA_CMD_MOVED:
    case SPA_CMD_ATTR_CHANGED:
    case SPA_CMD_STREAM_EVENT:
        if (t_u32(&t, &chan) != 0 || !spa_chan_ok(p, chan))
            return SB_EPROTO;
        return 0;
    case SPA_CMD_CLIENT_EVENT:
        if (t_str(&t, 1024, NULL) != 0)
            return SB_EPROTO;
        return 0;
    default:
        return SB_EPROTO;
    }
}

int
spa_push(struct snd_dev *d, struct snd_pa *p, const u8 *b, u32 n, u32 *events)
{
    while (n != 0) {
        u32 take;

        if (p->rx_stage == 0) {
            take = SPA_DESC_LEN - p->rx_have;
            if (take > n)
                take = n;
            if (p->rx_have == 0)
                p->rx_since_ms = snd_now_ms();
            dev_memcpy(p->desc + p->rx_have, b, take);
            p->rx_have += take;
            b += take;
            n -= take;
            if (p->rx_have == SPA_DESC_LEN) {
                u32 len = be32(p->desc), chan = be32(p->desc + 4), hi = be32(p->desc + 8), lo = be32(p->desc + 12), fl = be32(p->desc + 16);

                if (len < 10 || len > SPA_MAX_PAYLOAD || chan != SPA_INVALID || hi != 0 || lo != 0 || fl != 0)
                    return SB_EPROTO;               /* a memblock, an SHM frame, an empty or an oversized packet */
                p->pl_len = len;
                p->rx_stage = 1;
                p->rx_have = 0;
            }
        } else {
            int e;

            take = p->pl_len - p->rx_have;
            if (take > n)
                take = n;
            dev_memcpy(p->pl + p->rx_have, b, take);
            p->rx_have += take;
            b += take;
            n -= take;
            if (p->rx_have == p->pl_len) {
                p->rx_stage = 0;
                p->rx_have = 0;
                p->rx_since_ms = 0;
                e = spa_dispatch(d, p, events);
                if (e != 0)
                    return e;
            }
        }
    }
    return 0;
}

int
spa_read(struct snd_dev *d, struct snd_pa *p, u32 avail, u32 *events)
{
    u8 tmp[256];
    u32 total = 0;
    int retries = 0;

    while (avail != 0 && total < SPA_READ_MAX) {
        u32 want = spa_need(p), got = 0;
        int e;

        if (want > avail)
            want = avail;
        if (want > sizeof(tmp))
            want = sizeof(tmp);
        e = spa_recv_some(d, p, tmp, want, &got);
        if (e == SB_EINTR || e == DEV_B_ERESTART) {
            if (++retries > 8)
                return e;
            continue;
        }
        if (e != 0)
            return e;
        avail = got > avail ? 0 : avail - got;
        total += got;
        e = spa_push(d, p, tmp, got, events);
        if (e != 0)
            return e;
        if (p->have_reply)                  /* a setup reply: taken before what follows overwrites it */
            break;
    }
    return 0;
}

/* Block (a slice at a time, ABSOLUTE deadline: a slow drip cannot extend it) until the reply to `tag` is complete.  p->pl then holds it. */
static int
spa_wait_reply_io(struct snd_dev *d, struct snd_pa *p, u32 tag)
{
    u64 deadline = spa_deadline(d);
    u32 ignored = 0;

    p->wait_tag = tag;
    p->have_reply = 0;
    while (!p->have_reply) {
        u8 tmp[256];
        u32 want = spa_need(p), got = 0;
        int e;

        if (want > sizeof(tmp))
            want = sizeof(tmp);
        e = spa_recv_some(d, p, tmp, want, &got);
        if (e == 0) {
            e = spa_push(d, p, tmp, got, &ignored);
            if (e != 0) {
                p->wait_tag = 0;
                return e;
            }
            if (!p->have_reply) {                       /* an unrelated frame in between, a partial frame: the deadline is still the absolute one */
                e = spa_expired(d, deadline);
                if (e != 0) {
                    p->wait_tag = 0;
                    return e;
                }
            }
            continue;
        }
        if (e == SB_EAGAIN || e == SB_EINTR || e == DEV_B_ERESTART) {
            int x = spa_expired(d, deadline);

            if (x != 0) {
                p->wait_tag = 0;
                return x;
            }
            continue;
        }
        p->wait_tag = 0;
        return e;
    }
    return 0;
}

/* Function timers: the wait for the server's reply to a control transaction (blocking receive slices). */
static int
spa_wait_reply(struct snd_dev *d, struct snd_pa *p, u32 tag)
{
    lkl_u64 ft0 = lkl_ft_tsc();
    int e = spa_wait_reply_io(d, p, tag);

    LKL_FT_END("snd.pa_wait", ft0);
    return e;
}

static u32
spa_tag(struct snd_pa *p)
{
    u32 t = p->next_tag++;

    if (p->next_tag == 0 || p->next_tag == SPA_INVALID)
        p->next_tag = 1;
    if (t == 0 || t == SPA_INVALID)
        t = 1;
    return t;
}

/* Send a command whose reply is expected (p->wait_tag). */
static int
spa_request(struct snd_dev *d, struct snd_pa *p, struct spa_w *w, u32 tag)
{
    u32 total = w_finish_control(w);

    if (total == 0)
        return SB_EINVAL;
    p->wait_tag = tag;
    p->have_reply = 0;
    return spa_send(d, p, w->b, total);
}

int
spa_auth_send(struct snd_dev *d, struct snd_pa *p)
{
    u8 buf[SPA_DESC_LEN + 360];
    u8 cookie[SPA_COOKIE_LEN];
    struct spa_w w;
    u32 tag;

    dev_memset(cookie, 0, sizeof(cookie));
    tag = spa_tag(p);
    w_command(&w, buf, sizeof(buf), SPA_CMD_AUTH, tag);
    w_u32(&w, SPA_VERSION);
    w_arb(&w, cookie, sizeof(cookie));
    p->open_stage = SPA_OPEN_AUTH;
    return spa_request(d, p, &w, tag);
}

static int
spa_name_send(struct snd_dev *d, struct snd_pa *p)
{
    u8 buf[SPA_DESC_LEN + 360];
    struct spa_w w;
    u32 tag = spa_tag(p);

    w_command(&w, buf, sizeof(buf), SPA_CMD_SET_CLIENT_NAME, tag);
    w_u8raw(&w, 'P');
    w_prop(&w, "application.name", "InnerOS Audio");
    w_prop(&w, "application.id", "org.lkl.virtio-snd");
    w_str(&w, NULL);
    p->open_stage = SPA_OPEN_NAME;
    return spa_request(d, p, &w, tag);
}

static int
spa_create_send(struct snd_dev *d, struct snd_pa *p, const struct spa_attr *a)
{
    u8 buf[SPA_DESC_LEN + 512];
    struct spa_w w;
    u32 tag;
    int b;

    tag = spa_tag(p);
    w_command(&w, buf, sizeof(buf), SPA_CMD_CREATE_PLAYBACK, tag);
    w_u8raw(&w, 'a'); w_u8raw(&w, SPA_SAMPLE_S16LE); w_u8raw(&w, 2); w_be32(&w, SPA_RATE);
    w_u8raw(&w, 'm'); w_u8raw(&w, 2); w_u8raw(&w, 1); w_u8raw(&w, 2);          /* FRONT_LEFT, FRONT_RIGHT */
    w_u32(&w, SPA_INVALID);                                                      /* sink index: by name */
    w_str(&w, NULL);                                                             /* the default sink */
    w_u32(&w, a->maxlength);
    w_bool(&w, 0);                                                               /* corked */
    w_u32(&w, a->tlength);
    w_u32(&w, a->prebuf);
    w_u32(&w, a->minreq);
    w_u32(&w, 0);                                                                /* syncid */
    w_u8raw(&w, 'v'); w_u8raw(&w, 2); w_be32(&w, SPA_VOLUME_NORM); w_be32(&w, SPA_VOLUME_NORM);
    for (b = 0; b < 7; b++)                                                      /* no_remap no_remix fix_format fix_rate fix_channels no_move variable_rate */
        w_bool(&w, 0);
    w_bool(&w, 0);                                                               /* muted */
    w_bool(&w, 0);                                                               /* adjust_latency */
    w_u8raw(&w, 'P');
    w_prop(&w, "media.name", "InnerOS Audio playback");
    w_prop(&w, "media.role", "music");
    w_str(&w, NULL);
    w_bool(&w, 0);                                                               /* volume_set */
    w_bool(&w, 0);                                                               /* early_requests */
    w_bool(&w, 0);                                                               /* muted_set */
    w_bool(&w, 0);                                                               /* dont_inhibit_auto_suspend */
    w_bool(&w, 0);                                                               /* fail_on_suspend */
    w_bool(&w, 0);                                                               /* relative_volume */
    w_bool(&w, 0);                                                               /* passthrough */
    w_u8(&w, 0);                                                                 /* n_formats */
    p->open_stage = SPA_OPEN_CREATE;
    return spa_request(d, p, &w, tag);
}

int
spa_open_step(struct snd_dev *d, struct snd_pa *p, const struct spa_attr *a)
{
    struct spa_ts ts = { p->pl, p->reply_len, 0 }, *t = &ts;
    u32 cmd, rtag, ver, chan, sink_input, missing, maxl, tl, pre, mr, sink_idx, rate;
    u64 lat_us;
    u8 fmt, ch;
    int b;

    p->have_reply = 0;
    if (t_u32(t, &cmd) != 0 || t_u32(t, &rtag) != 0 || rtag != p->wait_tag)
        return SB_EPROTO;
    p->wait_tag = 0;
    if (p->reply_cmd == SPA_CMD_ERROR) {
        u32 code = 0;

        (void)t_u32(t, &code);
        return code == 1 /* PA_ERR_ACCESS */ || code == 9 /* PA_ERR_AUTHKEY */ ? SB_EACCES : SB_EPROTO;
    }
    switch (p->open_stage) {
    case SPA_OPEN_AUTH:
        if (t_u32(t, &ver) != 0 || (ver & 0xffffu) < SPA_VERSION_MIN)
            return SB_EPROTO;
        return spa_name_send(d, p);
    case SPA_OPEN_NAME:
        if (t_u32(t, &ver) != 0)                        /* the client index */
            return SB_EPROTO;
        if (a != NULL)
            return spa_create_send(d, p, a);
        p->open_stage = 0;
        return 0;
    case SPA_OPEN_CREATE:
        break;
    default:
        return SB_EPROTO;
    }
    if (t_u32(t, &chan) != 0 || t_u32(t, &sink_input) != 0 || t_u32(t, &missing) != 0 || t_u32(t, &maxl) != 0 || t_u32(t, &tl) != 0 ||
        t_u32(t, &pre) != 0 || t_u32(t, &mr) != 0 || t_sample_spec(t, &fmt, &ch, &rate) != 0 || t_channel_map(t) != 0 || t_u32(t, &sink_idx) != 0 ||
        t_str(t, 512, NULL) != 0 || t_bool(t, &b) != 0 || t_usec(t, &lat_us) != 0 || t_format_info(t) != 0)
        return SB_EPROTO;
    if (fmt != SPA_SAMPLE_S16LE || ch != 2 || rate != SPA_RATE || tl == 0 || maxl == 0 || tl > maxl)
        return SB_EPROTO;                               /* not the stream we asked for */
    p->channel = chan;
    p->sink_input = sink_input;
    p->maxlength = maxl;
    p->tlength = tl;
    p->prebuf = pre;
    p->minreq = mr;
    p->sink_latency_us = lat_us;
    p->credit = missing;
    if (p->credit > spa_credit_cap(p))
        return SB_EPROTO;
    p->open_stage = 0;
    p->stream = 1;
    SST_ADD(pa_streams_created, 1);
    return 0;
}

int
spa_auth(struct snd_dev *d, struct snd_pa *p)
{
    int e = spa_auth_send(d, p);

    while (e == 0 && p->open_stage != 0) {
        e = spa_wait_reply(d, p, p->wait_tag);
        if (e == 0)
            e = spa_open_step(d, p, NULL);
    }
    return e;
}

int
spa_send_block(struct snd_dev *d, struct snd_pa *p, u8 *frame, u32 len)
{
    u32 i, dsc[5];
    int e;

    if (p->stream == 0 || len == 0 || (len & 3u) != 0 || len > SND_CHUNK || len > p->credit)
        return SB_EINVAL;
    dsc[0] = len;
    dsc[1] = p->channel;
    dsc[2] = dsc[3] = dsc[4] = 0;
    for (i = 0; i < 5; i++) {
        frame[4 * i] = (u8)(dsc[i] >> 24);
        frame[4 * i + 1] = (u8)(dsc[i] >> 16);
        frame[4 * i + 2] = (u8)(dsc[i] >> 8);
        frame[4 * i + 3] = (u8)dsc[i];
    }
    {
        lkl_u64 ft0 = lkl_ft_tsc();

        e = spa_send(d, p, frame, SPA_DESC_LEN + len);      /* function timers: the blocking write of one audio block to the PulseAudio server socket */
        LKL_FT_END("snd.pa_block", ft0);
    }
    if (e != 0)
        return e;
    p->credit -= len;
    p->written_total += len;
    p->dirty = 1;
    SST_ADD(pa_bytes_out, len);
    return 0;
}

int
spa_send_drain(struct snd_dev *d, struct snd_pa *p)
{
    u8 buf[SPA_DESC_LEN + 32];
    struct spa_w w;
    u32 tag;
    int e;

    if (p->stream == 0)
        return SB_EINVAL;
    if (p->ndrain >= SPA_MAX_DRAINS)
        return 0;                                       /* four drains are unanswered already: this stop adds nothing */
    tag = spa_tag(p);
    w_command(&w, buf, sizeof(buf), SPA_CMD_DRAIN_PLAYBACK, tag);
    w_u32(&w, p->channel);
    e = spa_send(d, p, buf, w_finish_control(&w));
    if (e != 0)
        return e;
    p->drain_tags[p->ndrain++] = tag;
    p->dirty = 0;
    return 0;
}

/* Flush the prior PCM run without disconnecting; a preceding DRAIN disables
 * PulseAudio's prebuffer until PREBUF re-enables it.  The socket orders both
 * commands before any memblocks from the next START. */
int
spa_send_reset(struct snd_dev *d, struct snd_pa *p, int prebuf)
{
    u8 buf[SPA_DESC_LEN + 32];
    struct spa_w w;
    u32 tag;
    int e, i;

    if (p->stream == 0 || p->nreset + 1u + (prebuf != 0) > SPA_MAX_RESETS)
        return SB_EBUSY;
    for (i = 0; i < 1 + (prebuf != 0); i++) {
        tag = spa_tag(p);
        w_command(&w, buf, sizeof(buf), i == 0 ? SPA_CMD_FLUSH_PLAYBACK : SPA_CMD_PREBUF_PLAYBACK, tag);
        w_u32(&w, p->channel);
        e = spa_send(d, p, buf, w_finish_control(&w));
        if (e != 0)
            return e;
        p->reset_tags[p->nreset++] = tag;
    }
    p->dirty = 0;
    return 0;
}

int
spa_send_delete(struct snd_dev *d, struct snd_pa *p)
{
    u8 buf[SPA_DESC_LEN + 32];
    struct spa_w w;
    u32 tag;

    if (p->stream == 0)
        return SB_EINVAL;
    tag = spa_tag(p);
    w_command(&w, buf, sizeof(buf), SPA_CMD_DELETE_PLAYBACK, tag);
    w_u32(&w, p->channel);
    return spa_send(d, p, buf, w_finish_control(&w));
}
