/*
 * dev_snd.h - the virtio-snd device (dev_snd.c) and its FreeBSD-side PulseAudio native-protocol client (dev_snd_pa.c).  Internal to core/dev; the CONTRACTS written here are what the
 * stock Linux driver (sound/virtio, CONFIG_SND_VIRTIO), BOOT (struct lkl_snd_cfg) and the host-test peer build on.
 * Plan: docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.12, 5.1, 5.2.
 *
 * IDENTITY.  virtio-mmio device id 25 (VIRTIO_ID_SOUND) on the dev_virtio.c transport; features VERSION_1 | EVENT_IDX (transport) and nothing else; config space {jacks = 0, streams = 1,
 * chmaps = 0}; four queues of 256 entries: controlq (0), eventq (1), txq (2), rxq (3).  The transport hands over request chains of ANY length up to the queue size (dev->bufs_lazy):
 * every request is parsed with scatter/gather over the device-readable then the device-writable descriptors; nothing assumes a chain shape.
 *
 * ONE OUTPUT STREAM (stream id 0): S16 (VIRTIO_SND_PCM_FMT_S16), 48000 Hz (VIRTIO_SND_PCM_RATE_48000), exactly 2 channels, direction OUTPUT, features = EVT_XRUNS.  PCM_INFO answers that.
 *
 * STATE MACHINE (one stream).  UNSET -> PARAMS (SET_PARAMS) -> PREPARED (PREPARE) -> RUNNING (START) -> STOPPED (STOP) -> ...; RELEASED = resources dropped, parameters kept.
 *   SET_PARAMS  UNSET, PARAMS, PREPARED, RELEASED -> PARAMS (a prepared stream is released first); RUNNING, STOPPED -> BAD_MSG.  Validation: stream_id 0 (BAD_MSG); features only EVT_XRUNS (BAD_MSG);
 *               format S16 / rate 48000 / 2 channels (NOT_SUPP); period_bytes a multiple of 4 in [64, 1 MiB], buffer_bytes a multiple of period_bytes with 2 <= buffer/period <= 256 and
 *               buffer <= 1 MiB (BAD_MSG).
 *   PREPARE     PARAMS, PREPARED, RELEASED, STOPPED -> PREPARED: any previous server stream is retired (pending buffers complete IO_ERR); NO server stream is made (see START).  UNSET, RUNNING: BAD_MSG.
 *   START       PREPARED, STOPPED -> RUNNING.  From PREPARED the server stream is created now: a NEW connection and stream (AUTH, SET_CLIENT_NAME, CREATE_PLAYBACK_STREAM); server absent / refusing /
 *               misbehaving: IO_ERR, the state stays PREPARED and the next START tries again.  Why not at PREPARE: the stock driver sends RELEASE only from snd_pcm_sync_stop() and only for a stream that
 *               was stopped, so a PCM that was prepared and never started (WirePlumber / PipeWire device probes: open, hw_params, prepare, close) says nothing when it is closed and its server stream would
 *               outlive it.  A STOPPED stream is released by the driver's RELEASE (hw_free / next open / prepare).  STOPPED whose stream was lost: IO_ERR (PREPARE again).  Other states BAD_MSG.
 *   STOP        RUNNING -> STOPPED; DRAIN_PLAYBACK_STREAM is sent when PCM was written since the last drain; other states BAD_MSG.  Pending buffers stay queued (START resumes).
 *   RELEASE     PARAMS, PREPARED, STOPPED, RELEASED -> RELEASED (idempotent): pending buffers complete IO_ERR; the server stream is deleted; when PCM was written and not yet played out it is drained FIRST
 *               in the background (the connection lingers, at most tlength of audio plus io_timeout_ms) and deleted when the server acknowledged the drain, so the tail of a clip is never cut
 *               (RELEASE itself completes at once: the driver's control timeout is 1 s).  UNSET, RUNNING: BAD_MSG.
 *   Any control request with a stream_id other than 0: BAD_MSG.  Unknown request codes: NOT_SUPP.  JACK_INFO / CHMAP_INFO: count 0 -> OK, count > 0 -> NOT_SUPP (there are none); JACK_REMAP: NOT_SUPP.
 *   A request shorter than its structure: BAD_MSG when there is room for the status, else it is completed with length 0.  Longer requests are accepted (the extra bytes are ignored).
 *   PCM_INFO: BAD_MSG when start_id + count exceeds the one stream, size < 32 or size > 256, or the answer area is shorter than 4 + count * size; otherwise the status word then `count` records of
 *               `size` bytes (the first 32 bytes filled, the rest zero).
 *
 * TXQ.  A buffer = {u32 stream_id} + PCM bytes (device-readable) + {u32 status, u32 latency_bytes} (device-writable).  Buffers are processed in order.
 *   - stream state UNSET/PARAMS/RELEASED, stream_id != 0, size not a multiple of 4 or beyond the buffer size, no room for the 8 status bytes: completed BAD_MSG (malformed).
 *   - PREPARED/STOPPED: held (no timeout: the guest decides when to start; before the first START there is no server stream and the buffers are held anyway).  RUNNING: consumed into the server stream as far as the server's flow-control credit (REQUEST) allows,
 *     in frame aligned memblocks of at most 32 KiB.  COMPLETION FOLLOWS PLAYBACK, not the write: a fully written buffer completes OK (the driver advances hw_ptr by it) when the sound has been played
 *     up to one period (the lead) short of the buffer's end, i.e. played >= end - period_bytes, so hw_ptr never runs more than a period ahead of the sound and an application that keeps more than a
 *     period of data ahead never sees hw_ptr == appl_ptr (an XRUN to ALSA); a really late application still does, when the written sound has been consumed.  `played` is the playback model of
 *     dev_snd.c (the REQUESTs are evidence of consumption, coarse and, for a sink that renders ahead, up to the sink's latency ahead of the audible sound: between them it runs on the clock at 192 bytes/ms while the
 *     server holds >= prebuf bytes, within max(minreq, sink latency) of the evidence either way, reset by UNDERFLOW; see pl_played()).  Only the REQUESTs that arrive while the server PLAYS are consumption: a server that prebuffers (PulseAudio raises
 *     prebuf to nearly tlength) also REQUESTs for what it merely received, which is credit, not sound (pl_classify_requests()).  The device is not told about snd_pcm_drain(): once the application
 *     has been silent for 2.5 periods (30..100 ms) while the server still holds less than prebuf, the rest is presumed drained and plays out on the clock (pl_idle; the next STOP DRAINs it for real);
 *     completions are re-evaluated when the head buffer becomes due (a worker timer, ~1 ms resolution, exact for the
 *     model) and on every REQUEST/UNDERFLOW, only while RUNNING.  Written buffers still pending when the guest RELEASEs / re-sets parameters / re-PREPAREs complete OK (the server has the data),
 *     when the stream is lost they complete IO_ERR.  The server is never allowed to hold more than buffer_bytes - period_bytes of
 *     the guest's data (written minus everything it requested back): ALSA reads hw_ptr == appl_ptr (every buffer completed) as an underrun, so at least one period of tx buffers stays pending while
 *     the guest has written that much; the stream is created with tlength = half the guest buffer (at least 2 periods, at most buffer - period), minreq = period, prebuf = period.
 *     latency_bytes = the bytes the server still holds (written - consumed). An outstanding buffer with no PCM write, completion, or new playback evidence for io_timeout_ms loses the stream.
 *     Credit-only REQUESTs do not extend that deadline.
 *   - Stream lost (server died, EOF, error, timeout, protocol violation, KILLED) or no live server stream: every pending and every new buffer completes IO_ERR (no timeout); a lost RUNNING stream raises the
 *     eventq XRUN event.  The guest state machine is untouched; the next PREPARE + START reconnects.
 *   - RXQ: unused (output only): a buffer is completed at once, with IO_ERR written to its last 8 writable bytes when there is room.
 *
 * EVENTQ.  The driver posts empty 8-byte buffers; the device holds them and completes one with {VIRTIO_SND_EVT_PCM_XRUN, stream 0} on a server UNDERFLOW (while RUNNING) and when a RUNNING stream is lost,
 * provided the guest selected EVT_XRUNS in SET_PARAMS.  No buffer available: the event is dropped.
 *
 * PULSEAUDIO CLIENT (dev_snd_pa.c; the wire protocol is documented at the top of that file).  Native protocol 35 over connectat(dirfd, socket_name), no shared memory, anonymous auth.  Every packet from the
 * server is bounded and validated; anything unknown, oversized or malformed loses the stream.  Blocking steps (connect handshake, sends) use a BLOCKING AF_UNIX socket with SO_RCVTIMEO / SO_SNDTIMEO of
 * SND_SLICE_MS: a blocked step wakes every slice to look at "stopping / DEAD / the step's deadline" (io_timeout_ms without progress).  The steady state never blocks in a receive: the socket is registered
 * in the kqueue (EVFILT_READ, one-shot, re-armed after each event) and the worker reads exactly the bytes kevent reports.
 *
 * THREADS AND LOCKS.  lkl-snd (worker): every protocol/kq/fd call and all stream state; takes work from the inbox and the event queue (g->lock); never takes the LKL CPU lease; completes requests (the used ring under
 * the transport's queue mutex + the device irq source). lkl-snd-pump: kq WAIT only, forwards events to the worker. Repeated empty or interrupted waits back off without keeping an RT CPU busy.
 * The LKL CPU-lease holder (guest QUEUE_NOTIFY) only appends to the inbox / holds an event buffer
 * and wakes the worker (lkl_host_wake).  Under DEAD the worker takes no guest work and completes nothing.  Shutdown: the worker closes every descriptor it owns (they live in the kproc table), joins the pump and exits.
 *
 * KNOWN LIMIT.  The transport has no device-reset hook: eventq buffers held across a guest driver unbind/rebind would be completed into a re-initialised ring.  (The Linux driver does not unbind in the core.)
 */
#ifndef LKL_DEV_SND_H
#define LKL_DEV_SND_H

#include "dev_internal.h"
#include "lkl_dev.h"

#define VSND_DEVICE_ID        25u       /* VIRTIO_ID_SOUND */

/* ---- virtio-snd wire format (virtio spec 1.2 5.14, little endian) --------------------------------------------------------------------------------------- */
#define VSND_R_JACK_INFO       1u
#define VSND_R_JACK_REMAP      2u
#define VSND_R_PCM_INFO        0x0100u
#define VSND_R_PCM_SET_PARAMS  0x0101u
#define VSND_R_PCM_PREPARE     0x0102u
#define VSND_R_PCM_RELEASE     0x0103u
#define VSND_R_PCM_START       0x0104u
#define VSND_R_PCM_STOP        0x0105u
#define VSND_R_CHMAP_INFO      0x0200u
#define VSND_EVT_PCM_PERIOD_ELAPSED 0x1100u
#define VSND_EVT_PCM_XRUN      0x1101u
#define VSND_S_OK              0x8000u
#define VSND_S_BAD_MSG         0x8001u
#define VSND_S_NOT_SUPP        0x8002u
#define VSND_S_IO_ERR          0x8003u
#define VSND_PCM_F_EVT_XRUNS   4u        /* feature BIT number */
#define VSND_PCM_FMT_S16       5u
#define VSND_PCM_RATE_48000    7u
#define VSND_D_OUTPUT          0u

struct vsnd_query { u32 code, start_id, count, size; } __attribute__((packed));                              /* JACK_INFO, PCM_INFO, CHMAP_INFO */
struct vsnd_pcm_hdr { u32 code, stream_id; } __attribute__((packed));
struct vsnd_set_params { u32 code, stream_id, buffer_bytes, period_bytes, features; u8 channels, format, rate, pad; } __attribute__((packed));
struct vsnd_pcm_info { u32 hda_fn_nid, features; u64 formats, rates; u8 direction, channels_min, channels_max, pad[5]; } __attribute__((packed));
struct vsnd_status { u32 status, latency_bytes; } __attribute__((packed));
struct vsnd_event { u32 code, data; } __attribute__((packed));
_Static_assert(sizeof(struct vsnd_query) == 16 && sizeof(struct vsnd_set_params) == 24 && sizeof(struct vsnd_pcm_info) == 32 && sizeof(struct vsnd_status) == 8 &&
               sizeof(struct vsnd_event) == 8, "virtio-snd wire structs");

/* FreeBSD constants and errnos this layer uses (identical on 11.x/14.x). */
#define SB_ENOENT        2
#define SB_EINTR         4
#define SB_ENOMEM        12
#define SB_EBUSY         16
#define SB_EINVAL        22
#define SB_EPIPE         32
#define SB_EAGAIN        35          /* == EWOULDBLOCK */
#define SB_ECONNRESET    54
#define SB_ETIMEDOUT     60
#define SB_ECONNREFUSED  61
#define SB_ECANCELED     85
#define SB_EPROTO        92
#define SB_ENOSYS        78
#define SB_AF_UNIX       1
#define SB_SOCK_STREAM   1
#define SB_SOL_SOCKET    0xffff
#define SB_SO_SNDBUF     0x1001
#define SB_SO_RCVBUF     0x1002
#define SB_SO_SNDTIMEO   0x1005
#define SB_SO_RCVTIMEO   0x1006
#define SB_MSG_NOSIGNAL  0x00020000

/* ---- limits ----------------------------------------------------------------------------------------------------------------------------------------------------------- */
#define SND_QUEUES        4u
#define SND_Q_CONTROL     0
#define SND_Q_EVENT       1
#define SND_Q_TX          2
#define SND_Q_RX          3
#define SND_QUEUE_NUM     256u
#define SND_JOBS          (2u * SND_QUEUE_NUM)      /* control + tx requests in flight: bounded by the two queue sizes */
#define SND_PERIOD_MIN    64u
#define SND_PERIOD_MAX    (1u << 20)
#define SND_BUFFER_MAX    (1u << 20)
#define SND_PERIODS_MIN   2u
#define SND_PERIODS_MAX   256u
#define SND_CHUNK         32768u                    /* PCM bytes of one memblock frame */
#define SND_SLICE_MS      100u                      /* socket timeouts: the granularity at which a blocked step notices stop/DEAD */
#define SND_IDLE_MS       10000u
#define SND_DEFAULT_IO_MS 5000u
#define SND_EVQ           64u
#define SND_BYTES_PER_MS  192u                      /* S16 stereo 48 kHz */

/* ---- PulseAudio native protocol (see the top of dev_snd_pa.c) ---------------------------------------------------------------------------------------------------- */
#define SPA_DESC_LEN      20u
#define SPA_MAX_PAYLOAD   8192u
#define SPA_MAX_DRAINS    4u
#define SPA_MAX_RESETS    16u

#define SPA_EV_REQUEST    0x1u                      /* REQUEST: p->credit grew */
#define SPA_EV_UNDERFLOW  0x2u
#define SPA_EV_DRAIN_ACK  0x4u                      /* every outstanding drain was acknowledged */

enum { SPA_OPEN_AUTH = 1, SPA_OPEN_NAME, SPA_OPEN_CREATE };

struct snd_dev;

struct snd_pa {
    int fd;                         /* socket in the kproc table, -1 = none */
    void *fp, *so;                  /* fget() reference and the socket behind it */
    u32 stream;                     /* 0 none, 1 stream created (channel/credit valid) */
    u32 next_tag;
    u32 wait_tag;                   /* the tag a reply is expected for (0 = none) */
    u32 open_stage;                 /* SPA_OPEN_*: the reply the connection setup waits for, 0 = not opening */
    int have_reply;
    u32 reply_cmd, reply_tag, reply_len;
    u32 rx_stage, rx_have;          /* 0 = descriptor, 1 = payload */
    u32 pl_len;
    u64 rx_since_ms;                /* 0 = no partial frame; else when the first byte of the incomplete frame arrived (or the last progress) */
    u32 channel, sink_input, maxlength, tlength, prebuf, minreq;
    u64 sink_latency_us;            /* what the CREATE reply said about the sink's own latency */
    u64 credit;                     /* bytes the server asked for and we did not write yet */
    u64 written_total, requested_total;   /* PCM bytes written / bytes of REQUEST received since the stream was created */
    u64 consumed_total;             /* the part of the REQUESTs that is evidence of PLAYBACK (dev_snd.c classifies them: a REQUEST while the server prebuffers only replenishes credit): written - consumed = what the server still holds */
    u64 req_batch;                  /* REQUEST bytes parsed and not classified yet */
    u64 absorbed_total;             /* REQUEST bytes not counted as consumption because they were presumed replenishment (see pl_classify_requests): they were maybe consumption, so the server-held estimate (spa_queued) counts them out (the playback model does not: it would run ahead of a server that really replenished) */
    u32 ndrain;                     /* outstanding DRAIN requests */
    u32 drain_tags[SPA_MAX_DRAINS];
    u32 nreset;                    /* outstanding FLUSH / PREBUF replies on a reused stream */
    u32 reset_tags[SPA_MAX_RESETS];
    int dirty;                      /* PCM bytes written since the last DRAIN or FLUSH */
    u32 watch_gen;                  /* generation of the armed kqueue registration (0 = none) */
    u64 deadline_ms;                /* a draining connection: force-closed at this time */
    u8 desc[SPA_DESC_LEN];
    u8 pl[SPA_MAX_PAYLOAD];
};

/* The bytes the server still holds for this stream: everything written minus what it has played (REQUESTs received while it was playing, see dev_snd.c). */
static inline u64
spa_queued(const struct snd_pa *p)
{
    return p->written_total > p->consumed_total + p->absorbed_total ? p->written_total - p->consumed_total - p->absorbed_total : 0;
}

/* Attributes of CREATE_PLAYBACK_STREAM (bytes). */
struct spa_attr { u32 maxlength, tlength, prebuf, minreq; };

/* Protocol layer.  Every function runs on the lkl-snd worker and returns 0 or a FreeBSD errno: SB_ETIMEDOUT = a step exceeded cfg.io_timeout_ms, SB_ECANCELED = the device is stopping or the core is DEAD,
 * SB_EPROTO = the server sent something the protocol subset does not allow, SB_ECONNRESET/SB_EPIPE/... = the connection broke.  After ANY nonzero return the connection is unusable: spa_close(). */
void spa_init(struct snd_pa *p);                                                        /* fd = -1, everything zero */
int  spa_connect(struct snd_dev *d, struct snd_pa *p);                                   /* socket + timeouts + connectat(dirfd, name); p->fd >= 0 on success only */
int  spa_auth(struct snd_dev *d, struct snd_pa *p);                                      /* AUTH(35) + SET_CLIENT_NAME, waiting for both replies (the BOOT check of the server) */
/* The setup of a stream without waiting: spa_auth_send, then spa_open_step for every reply (p->have_reply), until p->open_stage is 0: AUTH, SET_CLIENT_NAME and, when `a` is not NULL,
 * CREATE_PLAYBACK_STREAM (p->channel, p->credit = the initial request, the granted attributes, p->stream). */
int  spa_auth_send(struct snd_dev *d, struct snd_pa *p);
int  spa_open_step(struct snd_dev *d, struct snd_pa *p, const struct spa_attr *a);
int  spa_send_block(struct snd_dev *d, struct snd_pa *p, u8 *frame, u32 len);            /* frame[0..19] reserved; frame[20..20+len) = PCM (a multiple of 4, <= credit) */
int  spa_send_drain(struct snd_dev *d, struct snd_pa *p);                                /* fire and forget (the ack is an event) */
int  spa_send_reset(struct snd_dev *d, struct snd_pa *p, int prebuf); /* FLUSH old PCM; re-enable prebuffering after DRAIN */
int  spa_send_delete(struct snd_dev *d, struct snd_pa *p);                               /* fire and forget */
void spa_close(struct snd_dev *d, struct snd_pa *p);                                     /* close the socket, drop the file reference; idempotent; keeps nothing */
u32  spa_need(const struct snd_pa *p);                                                   /* bytes the parser wants next (>= 1) */
int  spa_push(struct snd_dev *d, struct snd_pa *p, const u8 *b, u32 n, u32 *events);     /* feed received bytes; EPROTO / SB_ECONNRESET (KILLED) when the stream is lost; *events |= SPA_EV_* */
int  spa_read(struct snd_dev *d, struct snd_pa *p, u32 avail, u32 *events);              /* steady state: read up to `avail` (kevent.data) bytes that are already there and push them */

/* ---- device state ------------------------------------------------------------------------------------------------------------------------------------------------------ */
enum { SS_UNSET = 0, SS_PARAMS, SS_PREPARED, SS_RUNNING, SS_STOPPED, SS_RELEASED };

#define SND_CK_SOCK   1u            /* the active connection */
#define SND_CK_ZOMB   2u            /* the draining connection */
#define SND_CK_PUMP   0xffu
#define SND_CK_MAKE(kind, gen) (((u64)(gen) << 32) | (u64)(kind))
#define SND_CK_KIND(ck) ((u32)((ck) & 0xffu))
#define SND_CK_GEN(ck)  ((u32)((ck) >> 32))

struct snd_evt { u64 cookie; lkl_s64 data; u32 flags; u32 pad; };

/* One virtio request (control or tx) from the inbox until its response is written. */
struct snd_job {
    struct snd_job *next;           /* inbox / free list / tx FIFO */
    struct dev_vreq *req;
    int q;
    struct dev_iovec *iov;          /* the whole chain in order: req->buf when it fits, else a heap copy (heap != 0) */
    u8 *wr;                         /* wr[i] = descriptor i is device-writable */
    u32 niov;
    u64 out_bytes, in_bytes;        /* device-readable / device-writable bytes */
    int heap;
    u32 off, len;                   /* tx: PCM bytes consumed / total */
    u64 end;                        /* tx, fully written: the stream's cumulative written byte count at the end of this buffer (completion is due when playback reaches end - lead) */
};

struct snd_dev {
    struct dev_vdev dev;            /* first member: dev_virtio's release frees the container */
    u8 config[12];                  /* struct virtio_snd_config */
    struct lkl_snd_cfg cfg;         /* validated copy: io_timeout_ms filled in */
    void *lock;                     /* lkl_host_hlock: inbox, free list, event queue, held eventq buffers and the flags below; every section is a few instructions */
    u32 kick, done;
    int open_req;                   /* 0 none, 1 requested, 2 running, 3 done (BOOT waits for it) */
    int open_err;
    int stopping;
    void *dir_fp;                   /* fget() of cfg.dirfd taken at add, dropped by the worker after finstall */
    int dir_fd;                     /* the same directory in the kproc table, -1 = none */
    lkl_thread_t worker, pump;
    int worker_up, pump_up;
    int kq;                         /* kqueue descriptor in the kproc table, -1 = none */
    u32 pump_stop, kq_broken, evq_dropped, cookie_seq;
    struct snd_job *in_head, *in_tail, *free_jobs, *jobs;
    struct dev_vreq *ev_head, *ev_tail;                 /* eventq buffers held for the next event */
    struct snd_evt *evq;
    u32 evq_head, evq_tail, evq_cap;
    /* worker-only state from here on */
    u32 state;
    u32 buffer_bytes, period_bytes, features;           /* the SET_PARAMS values */
    struct snd_job *tx_head, *tx_tail;                  /* buffers still being written to the server */
    int lazy_open;                  /* first START creates a server stream; subsequent starts reuse it until the PCM is released */
    u64 release_deadline_ms;        /* RELEASE is also used during recovery: allow an immediate unchanged-params PREPARE to reuse its stream */
    int xrun_pending;               /* a server UNDERFLOW occurred since the last PREPARE */
    struct snd_job *wb_head, *wb_tail;                  /* buffers fully written, completion pending until playback has (almost) reached their end */
    int pl_playing;                 /* the playback model: the server is consuming the stream */
    int pl_drain;                   /* DRAIN sent: the server plays the rest out whatever prebuf says */
    int pl_idle;                    /* the application stopped writing while the server still prebuffers (less than prebuf held): the model plays the rest out as if DRAINed (it IS at the next STOP) */
    u64 pl_last_write_ms;           /* when the last PCM bytes were written to the server */
    u64 pb_pending, pb_until_ms;    /* the bytes the server received while it still prebuffered (it may REQUEST them back as credit: not consumption) and until when blocks written still count as such */
    u64 pl_anchor_ms, pl_anchor_bytes, pl_hi;   /* played(t) = anchor_bytes + (t - anchor_ms) * 192 while playing, clamped by the server's REQUEST evidence; pl_hi = the monotonic result */
    u64 stall_since;                /* ms: when the head tx buffer started waiting without progress */
#if defined(LKL_SMP) && (LKL_CORE_TEST || defined(LKL_PROF_DETAIL))
    u64 traced_stall_since;         /* last no-progress epoch whose TX ring was sampled */
#endif
    int starved;                    /* the head buffer waits for credit (trace only) */
    int capped;                     /* the head buffer waits because the server holds as much as the guest may be ahead by (trace only) */
    struct snd_pa pa, zpa;          /* the active connection, the draining one */
    u8 *stage;                      /* SPA_DESC_LEN + SND_CHUNK */
};

extern struct lkl_snd_stats snd_st;
#define SST_ADD(f, n) ((void)__atomic_add_fetch(&snd_st.f, (n), __ATOMIC_RELAXED))
#define SST_SUB(f, n) ((void)__atomic_sub_fetch(&snd_st.f, (n), __ATOMIC_RELAXED))
#define SST_GET(f)    __atomic_load_n(&snd_st.f, __ATOMIC_RELAXED)

/* ---- trace (compiled out unless -DLKL_SND_TRACE; no ABI change: it fills the `reserved[]` words of struct lkl_snd_stats, which are zero otherwise) --------------------------------------------
 * reserved[0]  four 16-bit counters, bit 0..15 first: tx buffers completed IO_ERR because the stream was LOST (server gone / error / killed), because of the STALL TIMEOUT (no byte written and no
 *              REQUEST for io_timeout_ms while a buffer waited, or a frame that did not complete), because the guest RELEASEd / re-PREPAREd / re-set the parameters with buffers pending (RELEASED),
 *              because a buffer arrived while no server stream existed (NOSTREAM)
 * reserved[1]  four 16-bit counters: failed memblock sends (SENDERR), kqueue events handled, stale kqueue events, credit-starved waits (the head buffer could not be written: credit < 4 bytes; counted
 *              when the wait begins); the last 16 bits are not a counter: the errno that lost the stream last (FreeBSD errno; 54 ECONNRESET = EOF / KILLED, 60 timeout, 92 protocol error)
 *              -> layout: bits 0..15 SENDERR, 16..31 events, 32..47 starved waits, 48..63 last lost errno; stale events are counted in reserved[3] bits 0..15
 * reserved[2]  the last 8 events, one byte each, newest in the low byte: 1 START ok, 2 STOP, 3 PREPARE ok, 4 PREPARE failed, 5 RELEASE, 6 SET_PARAMS, 7 stream LOST, 8 REQUEST event, 9 UNDERFLOW,
 *              10 EOF/error event, 11 DRAIN acknowledged, 12 tx buffer completed OK, 13 credit-starved wait begins, 14 stall timeout, 15 START refused (no stream), 16 tx buffer IO_ERR, 17 the head buffer waits because the server already holds buffer - period bytes (the guest-ahead cap)
 * reserved[3]  bits 0..15 stale events; bits 16..47 ms (monotonic, low 32 bits) of the last REQUEST event; bits 48..63 the longest
 *              single memblock send in ms (a send that blocks means the server does not read) */
#define SND_WHY_LOST      0
#define SND_WHY_TIMEOUT   1
#define SND_WHY_RELEASED  2
#define SND_WHY_NOSTREAM  3
#ifdef LKL_SND_TRACE
void snd_tr_count(int word, int shift, u32 n);          /* reserved[word] 16-bit field at `shift` += n (wraps) */
void snd_tr_set16(int word, int shift, u32 v);
void snd_tr_ev(u32 code);
void snd_tr_max16(int word, int shift, u32 v);         /* reserved[word] 16-bit field at `shift` = max(field, v) */
void snd_tr_request_time(void);
#define SND_TR_WHY(w, n)          snd_tr_count(0, 16 * (w), (n))
#define SND_TR_SENDERR()          snd_tr_count(1, 0, 1)
#define SND_TR_EVENT()            snd_tr_count(1, 16, 1)
#define SND_TR_STARVED()          snd_tr_count(1, 32, 1)
#define SND_TR_LASTERR(e)         snd_tr_set16(1, 48, (u32)(e))
#define SND_TR_STALE()            snd_tr_count(3, 0, 1)
#define SND_TR_CODE(c)            snd_tr_ev(c)
#define SND_TR_REQUEST_TIME()     snd_tr_request_time()
#define SND_TR_SENDMAX(ms)        snd_tr_max16(3, 48, (u32)(ms))
#else
#define SND_TR_WHY(w, n)          ((void)0)
#define SND_TR_SENDERR()          ((void)0)
#define SND_TR_EVENT()            ((void)0)
#define SND_TR_STARVED()          ((void)0)
#define SND_TR_LASTERR(e)         ((void)0)
#define SND_TR_STALE()            ((void)0)
#define SND_TR_CODE(c)            ((void)0)
#define SND_TR_REQUEST_TIME()     ((void)0)
#define SND_TR_SENDMAX(ms)        ((void)0)
#endif

#define SND_TR_CAPPED()           SND_TR_CODE(17)

/* True when a blocked step must give up: the device is stopping or the core is DEAD. */
int snd_should_abort(struct snd_dev *d);
u64 snd_now_ms(void);

#endif /* LKL_DEV_SND_H */
