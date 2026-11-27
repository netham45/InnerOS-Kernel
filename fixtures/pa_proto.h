/*
 * pa_proto.h - what fixtures/pa_peer.c (a FreeBSD-side fake PulseAudio native-protocol server), fixtures/pa_client.c (the same protocol spoken natively, the
 * control and the tracing tool used against a real server) and fixtures/snd_probe.c (the Linux guest, through the ALSA PCM character device) agree on.
 * Header only, portable (static inline), no libc beyond <stdint.h> and <string.h>.
 *
 * 1. THE PROTOCOL (PulseAudio 17, native protocol version 35; command numbers copied verbatim from src/pulsecore/native-common.h, error codes from
 *    pulse/def.h, wire encoding from pulsecore/tagstruct.c and pulsecore/pstream.c).  A frame is a 20-byte descriptor (five big-endian u32: length, channel,
 *    offset hi, offset lo, flags) followed by `length` bytes.  Channel 0xFFFFFFFF is a command packet (a tagstruct: u32 command, u32 tag, arguments); any other
 *    channel is a memblock of PCM for that stream (flags & 0xFF is the seek mode, the SHM bits are never used: shared memory is not negotiated).
 *
 * 2. THE TONE ORACLE.  A bit-exact S16LE stereo 48 kHz 997 Hz tone that needs no libm: C (here), Python (scripts/core-snd.py) and anything else compute the
 *    same integer samples.  phase(n) = n * PA_TONE_STEP (mod 2^32 turns); the left channel is sin(phase), the right one cos(phase) (a quarter turn ahead), so a
 *    channel swap, a one-frame shift and a lost frame all show.  sin is a 16-step integer CORDIC in Q30 over the first quadrant.
 *      sample = (sin_q30 * 16383 + 2^29) >> 30            (arithmetic shift)
 *    Frame 0 is (0, 16383): never all zero, so leading silence cannot be confused with the tone.
 */
#ifndef PA_PROTO_H
#define PA_PROTO_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ---- numbers -------------------------------------------------------------------------------------------------------------------------------------------- */

#define PA_PROTOCOL_VERSION 35u
#define PA_INVALID_INDEX 0xFFFFFFFFu
#define PA_FRAME_SIZE_MAX (16u * 1024u * 1024u)
#define PA_COOKIE_LENGTH 256u
#define PA_VOLUME_NORM 0x10000u
#define PA_FLAG_SHMMASK 0xFF000000u
#define PA_FLAG_SEEKMASK 0x000000FFu
#define PA_PROTOCOL_VERSION_MASK 0x0000FFFFu
#define PA_SEEK_RELATIVE 0u
#define PA_SEEK_ABSOLUTE 1u
#define PA_SEEK_RELATIVE_ON_READ 2u
#define PA_SEEK_RELATIVE_END 3u
#define PA_USEC_PER_SEC 1000000ull
#define PA_USEC_PER_MSEC 1000ull

enum {
    PA_COMMAND_ERROR, PA_COMMAND_TIMEOUT, PA_COMMAND_REPLY,
    PA_COMMAND_CREATE_PLAYBACK_STREAM, PA_COMMAND_DELETE_PLAYBACK_STREAM, PA_COMMAND_CREATE_RECORD_STREAM, PA_COMMAND_DELETE_RECORD_STREAM,
    PA_COMMAND_EXIT, PA_COMMAND_AUTH, PA_COMMAND_SET_CLIENT_NAME, PA_COMMAND_LOOKUP_SINK, PA_COMMAND_LOOKUP_SOURCE, PA_COMMAND_DRAIN_PLAYBACK_STREAM,
    PA_COMMAND_STAT, PA_COMMAND_GET_PLAYBACK_LATENCY, PA_COMMAND_CREATE_UPLOAD_STREAM, PA_COMMAND_DELETE_UPLOAD_STREAM, PA_COMMAND_FINISH_UPLOAD_STREAM,
    PA_COMMAND_PLAY_SAMPLE, PA_COMMAND_REMOVE_SAMPLE,
    PA_COMMAND_GET_SERVER_INFO, PA_COMMAND_GET_SINK_INFO, PA_COMMAND_GET_SINK_INFO_LIST, PA_COMMAND_GET_SOURCE_INFO, PA_COMMAND_GET_SOURCE_INFO_LIST,
    PA_COMMAND_GET_MODULE_INFO, PA_COMMAND_GET_MODULE_INFO_LIST, PA_COMMAND_GET_CLIENT_INFO, PA_COMMAND_GET_CLIENT_INFO_LIST,
    PA_COMMAND_GET_SINK_INPUT_INFO, PA_COMMAND_GET_SINK_INPUT_INFO_LIST, PA_COMMAND_GET_SOURCE_OUTPUT_INFO, PA_COMMAND_GET_SOURCE_OUTPUT_INFO_LIST,
    PA_COMMAND_GET_SAMPLE_INFO, PA_COMMAND_GET_SAMPLE_INFO_LIST, PA_COMMAND_SUBSCRIBE,
    PA_COMMAND_SET_SINK_VOLUME, PA_COMMAND_SET_SINK_INPUT_VOLUME, PA_COMMAND_SET_SOURCE_VOLUME,
    PA_COMMAND_SET_SINK_MUTE, PA_COMMAND_SET_SOURCE_MUTE,
    PA_COMMAND_CORK_PLAYBACK_STREAM, PA_COMMAND_FLUSH_PLAYBACK_STREAM, PA_COMMAND_TRIGGER_PLAYBACK_STREAM,
    PA_COMMAND_SET_DEFAULT_SINK, PA_COMMAND_SET_DEFAULT_SOURCE,
    PA_COMMAND_SET_PLAYBACK_STREAM_NAME, PA_COMMAND_SET_RECORD_STREAM_NAME,
    PA_COMMAND_KILL_CLIENT, PA_COMMAND_KILL_SINK_INPUT, PA_COMMAND_KILL_SOURCE_OUTPUT,
    PA_COMMAND_LOAD_MODULE, PA_COMMAND_UNLOAD_MODULE,
    PA_COMMAND_ADD_AUTOLOAD___OBSOLETE, PA_COMMAND_REMOVE_AUTOLOAD___OBSOLETE, PA_COMMAND_GET_AUTOLOAD_INFO___OBSOLETE, PA_COMMAND_GET_AUTOLOAD_INFO_LIST___OBSOLETE,
    PA_COMMAND_GET_RECORD_LATENCY, PA_COMMAND_CORK_RECORD_STREAM, PA_COMMAND_FLUSH_RECORD_STREAM, PA_COMMAND_PREBUF_PLAYBACK_STREAM,
    PA_COMMAND_REQUEST, PA_COMMAND_OVERFLOW, PA_COMMAND_UNDERFLOW, PA_COMMAND_PLAYBACK_STREAM_KILLED, PA_COMMAND_RECORD_STREAM_KILLED, PA_COMMAND_SUBSCRIBE_EVENT,
    PA_COMMAND_MOVE_SINK_INPUT, PA_COMMAND_MOVE_SOURCE_OUTPUT,
    PA_COMMAND_SET_SINK_INPUT_MUTE, PA_COMMAND_SUSPEND_SINK, PA_COMMAND_SUSPEND_SOURCE,
    PA_COMMAND_SET_PLAYBACK_STREAM_BUFFER_ATTR, PA_COMMAND_SET_RECORD_STREAM_BUFFER_ATTR,
    PA_COMMAND_UPDATE_PLAYBACK_STREAM_SAMPLE_RATE, PA_COMMAND_UPDATE_RECORD_STREAM_SAMPLE_RATE,
    PA_COMMAND_PLAYBACK_STREAM_SUSPENDED, PA_COMMAND_RECORD_STREAM_SUSPENDED, PA_COMMAND_PLAYBACK_STREAM_MOVED, PA_COMMAND_RECORD_STREAM_MOVED,
    PA_COMMAND_UPDATE_RECORD_STREAM_PROPLIST, PA_COMMAND_UPDATE_PLAYBACK_STREAM_PROPLIST, PA_COMMAND_UPDATE_CLIENT_PROPLIST,
    PA_COMMAND_REMOVE_RECORD_STREAM_PROPLIST, PA_COMMAND_REMOVE_PLAYBACK_STREAM_PROPLIST, PA_COMMAND_REMOVE_CLIENT_PROPLIST,
    PA_COMMAND_STARTED,
    PA_COMMAND_EXTENSION,
    PA_COMMAND_GET_CARD_INFO, PA_COMMAND_GET_CARD_INFO_LIST, PA_COMMAND_SET_CARD_PROFILE,
    PA_COMMAND_CLIENT_EVENT, PA_COMMAND_PLAYBACK_STREAM_EVENT, PA_COMMAND_RECORD_STREAM_EVENT,
    PA_COMMAND_PLAYBACK_BUFFER_ATTR_CHANGED, PA_COMMAND_RECORD_BUFFER_ATTR_CHANGED,
    PA_COMMAND_SET_SINK_PORT, PA_COMMAND_SET_SOURCE_PORT,
    PA_COMMAND_SET_SOURCE_OUTPUT_VOLUME, PA_COMMAND_SET_SOURCE_OUTPUT_MUTE,
    PA_COMMAND_SET_PORT_LATENCY_OFFSET,
    PA_COMMAND_ENABLE_SRBCHANNEL, PA_COMMAND_DISABLE_SRBCHANNEL,
    PA_COMMAND_REGISTER_MEMFD_SHMID,
    PA_COMMAND_SEND_OBJECT_MESSAGE,
    PA_COMMAND_MAX
};

/* pulse/def.h pa_error_code_t */
enum {
    PA_OK = 0, PA_ERR_ACCESS, PA_ERR_COMMAND, PA_ERR_INVALID, PA_ERR_EXIST, PA_ERR_NOENTITY, PA_ERR_CONNECTIONREFUSED, PA_ERR_PROTOCOL, PA_ERR_TIMEOUT, PA_ERR_AUTHKEY,
    PA_ERR_INTERNAL, PA_ERR_CONNECTIONTERMINATED, PA_ERR_KILLED, PA_ERR_INVALIDSERVER, PA_ERR_MODINITFAILED, PA_ERR_BADSTATE, PA_ERR_NODATA, PA_ERR_VERSION,
    PA_ERR_TOOLARGE, PA_ERR_NOTSUPPORTED, PA_ERR_UNKNOWN, PA_ERR_NOEXTENSION, PA_ERR_OBSOLETE, PA_ERR_NOTIMPLEMENTED, PA_ERR_FORKED, PA_ERR_IO, PA_ERR_BUSY, PA_ERR_MAX
};

/* pulse/sample.h pa_sample_format_t */
enum {
    PA_SAMPLE_U8, PA_SAMPLE_ALAW, PA_SAMPLE_ULAW, PA_SAMPLE_S16LE, PA_SAMPLE_S16BE, PA_SAMPLE_FLOAT32LE, PA_SAMPLE_FLOAT32BE, PA_SAMPLE_S32LE, PA_SAMPLE_S32BE,
    PA_SAMPLE_S24LE, PA_SAMPLE_S24BE, PA_SAMPLE_S24_32LE, PA_SAMPLE_S24_32BE, PA_SAMPLE_MAX
};

#define PA_CHANNELS_MAX 32u
#define PA_RATE_MAX (48000u * 16u)
#define PA_ENCODING_ANY 0u
#define PA_ENCODING_PCM 1u

/* pulsecore/tagstruct.h */
#define PA_TAG_STRING 't'
#define PA_TAG_STRING_NULL 'N'
#define PA_TAG_U32 'L'
#define PA_TAG_U8 'B'
#define PA_TAG_U64 'R'
#define PA_TAG_S64 'r'
#define PA_TAG_SAMPLE_SPEC 'a'
#define PA_TAG_ARBITRARY 'x'
#define PA_TAG_BOOLEAN_TRUE '1'
#define PA_TAG_BOOLEAN_FALSE '0'
#define PA_TAG_TIMEVAL 'T'
#define PA_TAG_USEC 'U'
#define PA_TAG_CHANNEL_MAP 'm'
#define PA_TAG_CVOLUME 'v'
#define PA_TAG_PROPLIST 'P'
#define PA_TAG_VOLUME 'V'
#define PA_TAG_FORMAT_INFO 'f'

static const uint8_t pa_sample_size_table[PA_SAMPLE_MAX] = { 1, 1, 1, 2, 2, 4, 4, 4, 4, 3, 3, 4, 4 };

static inline int pa_sample_spec_ok(unsigned format, unsigned channels, uint32_t rate)
{
    return format < PA_SAMPLE_MAX && channels >= 1 && channels <= PA_CHANNELS_MAX && rate > 0 && rate <= PA_RATE_MAX * 101u / 100u;
}

static inline uint32_t pa_frame_size_of(unsigned format, unsigned channels)
{
    return format < PA_SAMPLE_MAX ? (uint32_t)pa_sample_size_table[format] * channels : 0;
}

static inline const char *pa_format_name(unsigned f)
{
    static const char *const names[PA_SAMPLE_MAX] = { "u8", "aLaw", "uLaw", "s16le", "s16be", "float32le", "float32be", "s32le", "s32be", "s24le", "s24be", "s24-32le", "s24-32be" };

    return f < PA_SAMPLE_MAX ? names[f] : "invalid";
}

/* The conversions of pulse/sample.c (integer arithmetic, exactly as the server does them). */
static inline uint64_t pa_bytes_to_usec(uint64_t length, unsigned format, unsigned channels, uint32_t rate)
{
    uint32_t fs = pa_frame_size_of(format, channels);

    return fs && rate ? ((length / fs) * PA_USEC_PER_SEC) / rate : 0;
}

static inline uint64_t pa_usec_to_bytes(uint64_t t, unsigned format, unsigned channels, uint32_t rate)
{
    return ((t * rate) / PA_USEC_PER_SEC) * pa_frame_size_of(format, channels);
}

static inline uint64_t pa_usec_to_bytes_round_up(uint64_t t, unsigned format, unsigned channels, uint32_t rate)
{
    uint64_t u = t * rate;

    u = (u + PA_USEC_PER_SEC - 1) / PA_USEC_PER_SEC;
    return u * pa_frame_size_of(format, channels);
}

/* ---- big-endian helpers and frames --------------------------------------------------------------------------------------------------------------------- */

static inline void pa_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static inline uint32_t pa_get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static inline void pa_put_desc(uint8_t d[20], uint32_t length, uint32_t channel, int64_t offset, uint32_t flags)
{
    pa_put32(d, length);
    pa_put32(d + 4, channel);
    pa_put32(d + 8, (uint32_t)((uint64_t)offset >> 32));
    pa_put32(d + 12, (uint32_t)(uint64_t)offset);
    pa_put32(d + 16, flags);
}

/* ---- tagstruct writer (a fixed 8 KiB buffer: every command of this protocol subset is tiny) ------------------------------------------------------------- */

#define PA_TSW_MAX 8192u

struct pa_tsw {
    uint8_t d[PA_TSW_MAX];
    size_t n;
    int bad;
};

static inline void tsw_raw(struct pa_tsw *t, const void *p, size_t n)
{
    if (t->n + n > PA_TSW_MAX) {
        t->bad = 1;
        return;
    }
    memcpy(t->d + t->n, p, n);
    t->n += n;
}

static inline void tsw_tag(struct pa_tsw *t, char tag)
{
    tsw_raw(t, &tag, 1);
}

static inline void tsw_be32(struct pa_tsw *t, uint32_t v)
{
    uint8_t b[4];

    pa_put32(b, v);
    tsw_raw(t, b, 4);
}

static inline void tsw_be64(struct pa_tsw *t, uint64_t v)
{
    tsw_be32(t, (uint32_t)(v >> 32));
    tsw_be32(t, (uint32_t)v);
}

static inline void tsw_u32(struct pa_tsw *t, uint32_t v) { tsw_tag(t, PA_TAG_U32); tsw_be32(t, v); }
static inline void tsw_u8(struct pa_tsw *t, uint8_t v) { tsw_tag(t, PA_TAG_U8); tsw_raw(t, &v, 1); }
static inline void tsw_u64(struct pa_tsw *t, uint64_t v) { tsw_tag(t, PA_TAG_U64); tsw_be64(t, v); }
static inline void tsw_s64(struct pa_tsw *t, int64_t v) { tsw_tag(t, PA_TAG_S64); tsw_be64(t, (uint64_t)v); }
static inline void tsw_usec(struct pa_tsw *t, uint64_t v) { tsw_tag(t, PA_TAG_USEC); tsw_be64(t, v); }
static inline void tsw_bool(struct pa_tsw *t, int b) { tsw_tag(t, b ? PA_TAG_BOOLEAN_TRUE : PA_TAG_BOOLEAN_FALSE); }
static inline void tsw_timeval(struct pa_tsw *t, uint32_t sec, uint32_t usec) { tsw_tag(t, PA_TAG_TIMEVAL); tsw_be32(t, sec); tsw_be32(t, usec); }
static inline void tsw_volume(struct pa_tsw *t, uint32_t v) { tsw_tag(t, PA_TAG_VOLUME); tsw_be32(t, v); }

static inline void tsw_str(struct pa_tsw *t, const char *s)
{
    if (s == NULL) {
        tsw_tag(t, PA_TAG_STRING_NULL);
        return;
    }
    tsw_tag(t, PA_TAG_STRING);
    tsw_raw(t, s, strlen(s) + 1);
}

static inline void tsw_arb(struct pa_tsw *t, const void *p, size_t n)
{
    tsw_tag(t, PA_TAG_ARBITRARY);
    tsw_be32(t, (uint32_t)n);
    tsw_raw(t, p, n);
}

static inline void tsw_ss(struct pa_tsw *t, unsigned format, unsigned channels, uint32_t rate)
{
    tsw_tag(t, PA_TAG_SAMPLE_SPEC);
    tsw_raw(t, &(uint8_t){ (uint8_t)format }, 1);
    tsw_raw(t, &(uint8_t){ (uint8_t)channels }, 1);
    tsw_be32(t, rate);
}

static inline void tsw_cmap(struct pa_tsw *t, const uint8_t *map, unsigned channels)
{
    tsw_tag(t, PA_TAG_CHANNEL_MAP);
    tsw_raw(t, &(uint8_t){ (uint8_t)channels }, 1);
    tsw_raw(t, map, channels);
}

static inline void tsw_cvol(struct pa_tsw *t, unsigned channels, uint32_t vol)
{
    unsigned i;

    tsw_tag(t, PA_TAG_CVOLUME);
    tsw_raw(t, &(uint8_t){ (uint8_t)channels }, 1);
    for (i = 0; i < channels; i++)
        tsw_be32(t, vol);
}

/* A proplist: tsw_pl_begin, any number of tsw_pl_str, tsw_pl_end.  A value is stored with its NUL (pa_proplist_sets). */
static inline void tsw_pl_begin(struct pa_tsw *t) { tsw_tag(t, PA_TAG_PROPLIST); }
static inline void tsw_pl_str(struct pa_tsw *t, const char *key, const char *value)
{
    tsw_str(t, key);
    tsw_u32(t, (uint32_t)strlen(value) + 1);
    tsw_arb(t, value, strlen(value) + 1);
}
static inline void tsw_pl_end(struct pa_tsw *t) { tsw_str(t, NULL); }

/* The first two fields of every packet: command, tag. */
static inline void tsw_cmd(struct pa_tsw *t, uint32_t cmd, uint32_t tag)
{
    t->n = 0;
    t->bad = 0;
    tsw_u32(t, cmd);
    tsw_u32(t, tag);
}

/* ---- tagstruct reader ----------------------------------------------------------------------------------------------------------------------------------- */

struct pa_tsr {
    const uint8_t *d;
    size_t n, i;
};

static inline void tsr_init(struct pa_tsr *r, const uint8_t *d, size_t n)
{
    r->d = d;
    r->n = n;
    r->i = 0;
}

static inline int tsr_expect(struct pa_tsr *r, char tag, size_t payload)
{
    if (r->i + 1 + payload > r->n || r->d[r->i] != (uint8_t)tag)
        return -1;
    r->i += 1;
    return 0;
}

static inline int tsr_u32(struct pa_tsr *r, uint32_t *v)
{
    if (tsr_expect(r, PA_TAG_U32, 4) != 0)
        return -1;
    *v = pa_get32(r->d + r->i);
    r->i += 4;
    return 0;
}

static inline int tsr_u8(struct pa_tsr *r, uint8_t *v)
{
    if (tsr_expect(r, PA_TAG_U8, 1) != 0)
        return -1;
    *v = r->d[r->i++];
    return 0;
}

static inline int tsr_u64(struct pa_tsr *r, uint64_t *v, char tag)
{
    if (tsr_expect(r, tag, 8) != 0)
        return -1;
    *v = ((uint64_t)pa_get32(r->d + r->i) << 32) | pa_get32(r->d + r->i + 4);
    r->i += 8;
    return 0;
}

static inline int tsr_bool(struct pa_tsr *r, int *v)
{
    if (r->i + 1 > r->n)
        return -1;
    if (r->d[r->i] == PA_TAG_BOOLEAN_TRUE)
        *v = 1;
    else if (r->d[r->i] == PA_TAG_BOOLEAN_FALSE)
        *v = 0;
    else
        return -1;
    r->i += 1;
    return 0;
}

static inline int tsr_timeval(struct pa_tsr *r, uint32_t *sec, uint32_t *usec)
{
    if (tsr_expect(r, PA_TAG_TIMEVAL, 8) != 0)
        return -1;
    *sec = pa_get32(r->d + r->i);
    *usec = pa_get32(r->d + r->i + 4);
    r->i += 8;
    return 0;
}

/* a string pointing into the packet, or NULL for the null string */
static inline int tsr_str(struct pa_tsr *r, const char **s)
{
    size_t j;

    if (r->i + 1 > r->n)
        return -1;
    if (r->d[r->i] == PA_TAG_STRING_NULL) {
        r->i++;
        *s = NULL;
        return 0;
    }
    if (r->d[r->i] != PA_TAG_STRING)
        return -1;
    for (j = r->i + 1; j < r->n; j++)
        if (r->d[j] == 0) {
            *s = (const char *)r->d + r->i + 1;
            r->i = j + 1;
            return 0;
        }
    return -1;
}

static inline int tsr_arb(struct pa_tsr *r, const uint8_t **p, uint32_t *len)
{
    uint32_t l;

    if (tsr_expect(r, PA_TAG_ARBITRARY, 4) != 0)
        return -1;
    l = pa_get32(r->d + r->i);
    r->i += 4;
    if (l > r->n - r->i)
        return -1;
    *p = r->d + r->i;
    *len = l;
    r->i += l;
    return 0;
}

static inline int tsr_ss(struct pa_tsr *r, uint8_t *format, uint8_t *channels, uint32_t *rate)
{
    if (tsr_expect(r, PA_TAG_SAMPLE_SPEC, 6) != 0)
        return -1;
    *format = r->d[r->i];
    *channels = r->d[r->i + 1];
    *rate = pa_get32(r->d + r->i + 2);
    r->i += 6;
    return 0;
}

static inline int tsr_cmap(struct pa_tsr *r, uint8_t *map, uint8_t *channels)
{
    uint8_t n;

    if (tsr_expect(r, PA_TAG_CHANNEL_MAP, 1) != 0)
        return -1;
    n = r->d[r->i++];
    if (n > PA_CHANNELS_MAX || r->i + n > r->n)
        return -1;
    memcpy(map, r->d + r->i, n);
    *channels = n;
    r->i += n;
    return 0;
}

static inline int tsr_cvol(struct pa_tsr *r, uint8_t *channels)
{
    uint8_t n;

    if (tsr_expect(r, PA_TAG_CVOLUME, 1) != 0)
        return -1;
    n = r->d[r->i++];
    if (n > PA_CHANNELS_MAX || r->i + (size_t)n * 4 > r->n)
        return -1;
    *channels = n;
    r->i += (size_t)n * 4;
    return 0;
}

/* A proplist is walked and handed to `cb(key, value, length, user)` (cb may be NULL); the end marker is the null string. */
typedef void (*pa_pl_cb)(const char *key, const uint8_t *value, uint32_t len, void *user);

static inline int tsr_proplist(struct pa_tsr *r, pa_pl_cb cb, void *user)
{
    if (tsr_expect(r, PA_TAG_PROPLIST, 1) != 0)
        return -1;
    for (;;) {
        const char *key;
        uint32_t vlen, alen;
        const uint8_t *val;

        if (tsr_str(r, &key) != 0)
            return -1;
        if (key == NULL)
            return 0;
        if (tsr_u32(r, &vlen) != 0 || tsr_arb(r, &val, &alen) != 0 || vlen != alen)
            return -1;
        if (cb != NULL)
            cb(key, val, alen, user);
    }
}

/* format info: 'f', u8 encoding, proplist */
static inline int tsr_format_info(struct pa_tsr *r, uint8_t *encoding, pa_pl_cb cb, void *user)
{
    if (tsr_expect(r, PA_TAG_FORMAT_INFO, 0) != 0)
        return -1;
    if (tsr_u8(r, encoding) != 0)
        return -1;
    return tsr_proplist(r, cb, user);
}

static inline int tsr_eof(const struct pa_tsr *r)
{
    return r->i == r->n;
}

/* ---- sha256 --------------------------------------------------------------------------------------------------------------------------------------------- */

struct pa_sha256 {
    uint32_t h[8];
    uint64_t len;
    uint8_t buf[64];
    size_t n;
};

static inline void pa_sha256_init(struct pa_sha256 *c)
{
    static const uint32_t iv[8] = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u };

    memcpy(c->h, iv, sizeof(iv));
    c->len = 0;
    c->n = 0;
}

static inline void pa_sha256_block(struct pa_sha256 *c, const uint8_t *p)
{
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t w[64], a, b, cc, d, e, f, g, h;
    int i;

#define PA_ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
    for (i = 0; i < 16; i++)
        w[i] = pa_get32(p + 4 * i);
    for (i = 16; i < 64; i++) {
        uint32_t s0 = PA_ROR(w[i - 15], 7) ^ PA_ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = PA_ROR(w[i - 2], 17) ^ PA_ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);

        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3]; e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
    for (i = 0; i < 64; i++) {
        uint32_t s1 = PA_ROR(e, 6) ^ PA_ROR(e, 11) ^ PA_ROR(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + k[i] + w[i];
        uint32_t s0 = PA_ROR(a, 2) ^ PA_ROR(a, 13) ^ PA_ROR(a, 22);
        uint32_t mj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = s0 + mj;

        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
#undef PA_ROR
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static inline void pa_sha256_update(struct pa_sha256 *c, const void *data, size_t n)
{
    const uint8_t *p = data;

    c->len += n;
    if (c->n) {
        size_t take = 64 - c->n;

        if (take > n)
            take = n;
        memcpy(c->buf + c->n, p, take);
        c->n += take;
        p += take;
        n -= take;
        if (c->n == 64) {
            pa_sha256_block(c, c->buf);
            c->n = 0;
        }
    }
    while (n >= 64) {
        pa_sha256_block(c, p);
        p += 64;
        n -= 64;
    }
    if (n) {
        memcpy(c->buf, p, n);
        c->n = n;
    }
}

/* hex digest of a COPY of the state (the running hash stays usable) */
static inline void pa_sha256_hex(const struct pa_sha256 *src, char out[65])
{
    struct pa_sha256 c = *src;
    uint8_t pad[72], lenb[8];
    uint64_t bits = c.len * 8u;
    size_t padn = (c.n < 56) ? 56 - c.n : 120 - c.n, i;
    static const char hexd[] = "0123456789abcdef";

    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    for (i = 0; i < 8; i++)
        lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
    pa_sha256_update(&c, pad, padn);
    pa_sha256_update(&c, lenb, 8);
    for (i = 0; i < 32; i++) {
        uint8_t b = (uint8_t)(c.h[i / 4] >> (24 - 8 * (i % 4)));

        out[2 * i] = hexd[b >> 4];
        out[2 * i + 1] = hexd[b & 15];
    }
    out[64] = 0;
}

/* ---- the tone oracle ------------------------------------------------------------------------------------------------------------------------------------ */

#define PA_TONE_HZ 997u
#define PA_TONE_RATE 48000u
#define PA_TONE_STEP 89210049u        /* floor(997 * 2^32 / 48000) turns (of 2^32) per frame */
#define PA_TONE_AMP 16383
#define PA_TONE_SECONDS 2u
#define PA_TONE_FRAMES (PA_TONE_RATE * PA_TONE_SECONDS)
#define PA_TONE_BYTES (PA_TONE_FRAMES * 4u)

/* atan(2^-i) / (2 pi) * 2^32, i = 0..15 (python: round(math.atan(2.0**-i)/(2*math.pi)*2**32)) */
static const uint32_t pa_cordic_atan[16] = {
    536870912u, 316933406u, 167458907u, 85004756u, 42667331u, 21354465u, 10679838u, 5340245u,
    2670163u, 1335087u, 667544u, 333772u, 166886u, 83443u, 41722u, 20861u
};
#define PA_CORDIC_K_Q30 652032874         /* round(prod 1/sqrt(1+2^-2i), i=0..15) * 2^30) */

/* sin(phase / 2^32 turns) in Q30 */
static inline int64_t pa_sin_q30(uint32_t phase)
{
    int64_t x = PA_CORDIC_K_Q30, y = 0, z = (int64_t)(phase & 0x3FFFFFFFu), nx, ny;
    unsigned q = phase >> 30, i;

    for (i = 0; i < 16; i++) {
        if (z >= 0) {
            nx = x - (y >> i);
            ny = y + (x >> i);
            z -= (int64_t)pa_cordic_atan[i];
        } else {
            nx = x + (y >> i);
            ny = y - (x >> i);
            z += (int64_t)pa_cordic_atan[i];
        }
        x = nx;
        y = ny;
    }
    switch (q) {
    case 0: return y;
    case 1: return x;
    case 2: return -y;
    default: return -x;
    }
}

static inline int16_t pa_tone_sample(uint32_t phase)
{
    return (int16_t)((pa_sin_q30(phase) * PA_TONE_AMP + (1 << 29)) >> 30);
}

static inline void pa_tone_frame(uint64_t n, int16_t *l, int16_t *r)
{
    uint32_t phase = (uint32_t)(n * PA_TONE_STEP);

    *l = pa_tone_sample(phase);
    *r = pa_tone_sample(phase + 0x40000000u);
}

/* `frames` oracle frames starting at frame `first`, as S16LE stereo bytes */
static inline void pa_tone_fill(uint8_t *out, uint64_t first, uint64_t frames)
{
    uint64_t n;

    for (n = 0; n < frames; n++) {
        int16_t l, r;

        pa_tone_frame(first + n, &l, &r);
        out[4 * n] = (uint8_t)(uint16_t)l;
        out[4 * n + 1] = (uint8_t)((uint16_t)l >> 8);
        out[4 * n + 2] = (uint8_t)(uint16_t)r;
        out[4 * n + 3] = (uint8_t)((uint16_t)r >> 8);
    }
}

/* canonical 44-byte RIFF/WAVE header, PCM S16LE stereo 48 kHz */
static inline void pa_wav_header(uint8_t h[44], uint32_t data_bytes)
{
    static const uint8_t t[44] = { 'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0, 0x80, 0xBB, 0, 0, 0, 0x2E, 0x02, 0, 4, 0, 16, 0,
                                   'd', 'a', 't', 'a', 0, 0, 0, 0 };
    uint32_t riff = 36u + data_bytes;
    unsigned i;

    memcpy(h, t, 44);
    for (i = 0; i < 4; i++) {
        h[4 + i] = (uint8_t)(riff >> (8 * i));
        h[40 + i] = (uint8_t)(data_bytes >> (8 * i));
    }
}

/* ---- checking a recorded stream against the oracle ------------------------------------------------------------------------------------------------------ */

struct pa_tone_check {
    uint64_t total_bytes, lead_frames, trail_frames, tone_frames, mismatch_frame;
    int ok, aligned, found;
};

/* A recording passes when, after skipping leading all-zero frames and ignoring trailing all-zero frames, what is left is exactly oracle frames 0..PA_TONE_FRAMES-1.
 * `data` is the whole recording (S16LE stereo), `first_frame` is the oracle index the recording starts at (normally 0). */
static inline void pa_tone_check(const uint8_t *data, uint64_t bytes, uint64_t expect_frames, struct pa_tone_check *res)
{
    uint64_t frames = bytes / 4u, lead = 0, end, n;

    memset(res, 0, sizeof(*res));
    res->total_bytes = bytes;
    res->aligned = bytes % 4u == 0;
    res->mismatch_frame = (uint64_t)-1;
    while (lead < frames && data[4 * lead] == 0 && data[4 * lead + 1] == 0 && data[4 * lead + 2] == 0 && data[4 * lead + 3] == 0)
        lead++;
    end = frames;
    while (end > lead && data[4 * (end - 1)] == 0 && data[4 * (end - 1) + 1] == 0 && data[4 * (end - 1) + 2] == 0 && data[4 * (end - 1) + 3] == 0)
        end--;
    res->lead_frames = lead;
    res->trail_frames = frames - end;
    res->tone_frames = end - lead;
    res->found = end > lead;
    if (!res->found || res->tone_frames != expect_frames)
        return;
    for (n = 0; n < expect_frames; n++) {
        int16_t l, r;
        const uint8_t *p = data + 4 * (lead + n);

        pa_tone_frame(n, &l, &r);
        if (p[0] != (uint8_t)(uint16_t)l || p[1] != (uint8_t)((uint16_t)l >> 8) || p[2] != (uint8_t)(uint16_t)r || p[3] != (uint8_t)((uint16_t)r >> 8)) {
            res->mismatch_frame = n;
            return;
        }
    }
    res->ok = res->aligned;
}

#endif /* PA_PROTO_H */
