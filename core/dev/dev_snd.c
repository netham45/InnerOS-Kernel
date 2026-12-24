/*
 * dev_snd.c - the virtio-snd device: request parsing, the stream state machine, tx pacing against the PulseAudio server's flow control, the lkl-snd worker and the kqueue pump.  The contracts
 * are in dev_snd.h (read it first), the PulseAudio client in dev_snd_pa.c.
 *
 * Threading: the LKL CPU-lease holder (guest QUEUE_NOTIFY -> dev_virtio.c process_one -> snd_enqueue) only appends to the inbox / holds an event buffer and wakes the worker.  The worker
 * (lkl-snd) owns the stream, both connections, every descriptor; the pump (lkl-snd-pump) only turns kqueue events into entries of the event queue.
 */
#include "dev_snd.h"
#include "lkl_ft.h"
#include "lkl_mw.h"
#include "fd_acct.h"

struct lkl_snd_stats snd_st;
static struct snd_dev *snd_dev0;

#ifdef LKL_SND_TRACE
void
snd_tr_count(int word, int shift, u32 n)
{
    u64 *w = &snd_st.reserved[word], old, nv;

    do {
        old = __atomic_load_n(w, __ATOMIC_RELAXED);
        nv = (old & ~(0xffffull << shift)) | ((((old >> shift) + n) & 0xffffull) << shift);
    } while (!__atomic_compare_exchange_n(w, &old, nv, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}

void
snd_tr_set16(int word, int shift, u32 v)
{
    u64 *w = &snd_st.reserved[word], old, nv;

    do {
        old = __atomic_load_n(w, __ATOMIC_RELAXED);
        nv = (old & ~(0xffffull << shift)) | ((u64)(v & 0xffffu) << shift);
    } while (!__atomic_compare_exchange_n(w, &old, nv, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}

void
snd_tr_max16(int word, int shift, u32 v)
{
    u64 *w = &snd_st.reserved[word], old, nv;

    if (v > 0xffff)
        v = 0xffff;
    do {
        old = __atomic_load_n(w, __ATOMIC_RELAXED);
        if (((old >> shift) & 0xffffull) >= v)
            return;
        nv = (old & ~(0xffffull << shift)) | ((u64)v << shift);
    } while (!__atomic_compare_exchange_n(w, &old, nv, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}

void
snd_tr_ev(u32 code)
{
    u64 *w = &snd_st.reserved[2], old;

    do {
        old = __atomic_load_n(w, __ATOMIC_RELAXED);
    } while (!__atomic_compare_exchange_n(w, &old, (old << 8) | (code & 0xffu), 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}

void
snd_tr_request_time(void)
{
    u64 *w = &snd_st.reserved[3], old, nv, ms = snd_now_ms() & 0xffffffffull;

    do {
        old = __atomic_load_n(w, __ATOMIC_RELAXED);
        nv = (old & ~(0xffffffffull << 16)) | (ms << 16);
    } while (!__atomic_compare_exchange_n(w, &old, nv, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}
#endif

/* ---- small helpers ----------------------------------------------------------------------------------------------------------------------------- */

int
snd_should_abort(struct snd_dev *d)
{
    return __atomic_load_n(&d->stopping, __ATOMIC_ACQUIRE) != 0 || lkl_host_is_dead();
}

static void
snd_kick(struct snd_dev *d)
{
    __atomic_add_fetch(&d->kick, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&d->kick);
}

static void
snd_done(struct snd_dev *d)
{
    __atomic_add_fetch(&d->done, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&d->done);
}

static u32
snd_next_gen(struct snd_dev *d)
{
    u32 v = ++d->cookie_seq;

    if (v == 0)
        v = ++d->cookie_seq;
    return v;
}

static int
kq_add(struct snd_dev *d, int fd, u64 cookie)
{
    int r = DK(kq_op)(dev_curthread(), LKL_KQ_ADD_READ_ONESHOT, d->kq, fd, (void *)(unsigned long)cookie, NULL, 0, 0);

    return r < 0 ? -r : 0;
}

static void
kq_del(struct snd_dev *d, int fd)
{
    (void)DK(kq_op)(dev_curthread(), LKL_KQ_DEL, d->kq, fd, NULL, NULL, 0, 0);
}

/* ---- jobs: the inbox, the free list, scatter/gather over the descriptor chain --------------------------------------------------------------------- */

static struct snd_job *
job_get(struct snd_dev *d)
{
    struct snd_job *j;

    lkl_host_hlock_lock(d->lock);
    j = d->free_jobs;
    if (j != NULL)
        d->free_jobs = j->next;
    lkl_host_hlock_unlock(d->lock);
    if (j != NULL)
        dev_memset(j, 0, sizeof(*j));
    return j;
}

static void
job_put(struct snd_dev *d, struct snd_job *j)
{
    if (j->heap)
        dev_free(j->iov);
    lkl_host_hlock_lock(d->lock);
    j->next = d->free_jobs;
    d->free_jobs = j;
    lkl_host_hlock_unlock(d->lock);
}

/* Fill j->iov/wr/niov and the byte totals from the request's chain.  0, or -1 when the chain does not fit in memory. */
static int
job_chain(struct snd_job *j)
{
    struct dev_vreq *req = j->req;
    u32 n = req->buf_count, i;

    if (n <= DEV_VIRTIO_REQ_MAX_BUFS) {
        j->iov = req->buf;
        j->wr = req->buf_write;
    } else {
        j->iov = dev_alloc(n * (sizeof(struct dev_iovec) + 1));
        if (j->iov == NULL)
            return -1;
        j->wr = (u8 *)(j->iov + n);
        j->heap = 1;
        (void)dev_virtio_req_chain(req, j->iov, j->wr, n);
    }
    j->niov = n;
    for (i = 0; i < n; i++) {
        if (j->wr[i])
            j->in_bytes += j->iov[i].iov_len;
        else
            j->out_bytes += j->iov[i].iov_len;
    }
    return 0;
}

/* Copy up to n bytes of the device-readable stream starting at `off` into dst; returns the bytes copied. */
static u32
jr(const struct snd_job *j, u64 off, void *dst, u32 n)
{
    u64 pos = 0, cur = off;
    u32 got = 0, i;

    for (i = 0; i < j->niov && got < n; i++) {
        u64 len;

        if (j->wr[i])
            continue;
        len = j->iov[i].iov_len;
        if (cur < pos + len) {
            u64 start = cur - pos, take = len - start;

            if (take > n - got)
                take = n - got;
            dev_memcpy((u8 *)dst + got, (const u8 *)j->iov[i].iov_base + start, (unsigned long)take);
            got += (u32)take;
            cur += take;
        }
        pos += len;
    }
    return got;
}

/* Copy up to n bytes into the device-writable stream at `off`; returns the bytes copied. */
static u32
jw(const struct snd_job *j, u64 off, const void *src, u32 n)
{
    u64 pos = 0, cur = off;
    u32 put = 0, i;

    for (i = 0; i < j->niov && put < n; i++) {
        u64 len;

        if (!j->wr[i])
            continue;
        len = j->iov[i].iov_len;
        if (cur < pos + len) {
            u64 start = cur - pos, take = len - start;

            if (take > n - put)
                take = n - put;
            dev_memcpy((u8 *)j->iov[i].iov_base + start, (const u8 *)src + put, (unsigned long)take);
            put += (u32)take;
            cur += take;
        }
        pos += len;
    }
    return put;
}

/* The request is done: publish the used ring (never while the core is DEAD or the device stops: the guest is gone) and recycle the job. */
static void
job_finish(struct snd_dev *d, struct snd_job *j, u32 used)
{
    struct dev_vreq *req = j->req;

    if (!snd_should_abort(d))
        dev_virtio_req_complete(req, used);
    job_put(d, j);
}

/* ---- events towards the guest (eventq) ------------------------------------------------------------------------------------------------------------------ */

static void
ev_raise(struct snd_dev *d, u32 code)
{
    struct dev_vreq *req;
    struct snd_job *j;
    struct vsnd_event ev;
    u32 w;

    if ((d->features & (1u << VSND_PCM_F_EVT_XRUNS)) == 0)
        return;
    lkl_host_hlock_lock(d->lock);
    req = d->ev_head;
    if (req != NULL) {
        d->ev_head = req->next;
        if (d->ev_head == NULL)
            d->ev_tail = NULL;
        req->next = NULL;
    }
    lkl_host_hlock_unlock(d->lock);
    if (req == NULL)
        return;                                         /* the driver has no buffer for us: the event is dropped */
    j = job_get(d);
    if (j == NULL) {
        if (!snd_should_abort(d))
            dev_virtio_req_complete(req, 0);
        return;
    }
    j->req = req;
    j->q = SND_Q_EVENT;
    if (job_chain(j) != 0) {
        if (!snd_should_abort(d))
            dev_virtio_req_complete(req, 0);
        job_put(d, j);
        return;
    }
    ev.code = code;
    ev.data = 0;                                        /* stream id */
    w = jw(j, 0, &ev, sizeof(ev));
    job_finish(d, j, w);
}

/* ---- tx buffers ------------------------------------------------------------------------------------------------------------------------------------------------ */

static void
txq_push(struct snd_dev *d, struct snd_job *j)
{
    j->next = NULL;
    if (d->tx_tail != NULL)
        d->tx_tail->next = j;
    else
        d->tx_head = j;
    d->tx_tail = j;
}

static struct snd_job *
txq_pop(struct snd_dev *d)
{
    struct snd_job *j = d->tx_head;

    if (j != NULL) {
        d->tx_head = j->next;
        if (d->tx_head == NULL)
            d->tx_tail = NULL;
        j->next = NULL;
    }
    return j;
}

/* The bytes the server holds for the stream (see spa_queued): what the guest's pointer is ahead of the sound that was actually played. */
static u32
tx_latency(struct snd_dev *d)
{
    const struct snd_pa *p = &d->pa;
    u64 q;

    if (p->stream == 0)
        return 0;
    q = spa_queued(p);
    return q > 0xffffffffull ? 0xffffffffu : (u32)q;
}

/* ---- the playback model ---------------------------------------------------------------------------------------------------------------------------------------- */
/* A tx buffer completes (the driver advances hw_ptr by it) when the sound has been PLAYED, not when its bytes were written: ALSA reads hw_ptr == appl_ptr as an underrun, and a client that
 * keeps only a few periods ahead would see every burst of completions as one.  played = the bytes the server has consumed from the stream.  The server tells us coarsely (REQUEST = space that
 * playback freed, in steps of its minreq / the sink's block), so between REQUESTs the model runs on the clock at the stream's byte rate while the server is playing:
 *   played(t) = anchor_bytes + (t - anchor_ms) * 192,  clamped to [consumed_total - window, consumed_total + window]  and  <= written,  never decreasing,
 * where consumed_total (the REQUESTs that arrived while the server was playing) is evidence of CONSUMPTION, which is not the same as sound: a sink that renders ahead (PulseAudio's null sink pulls up to its latency from the
 * stream before it is audible and REQUESTs in steps of that) is up to `window` ahead of the audible sound, so the evidence only bounds the clock to within a window from below, and the bytes consumed but not yet requested are bounded by window = max(minreq, the sink's latency from the CREATE reply)
 * (an upper bound that also stops the clock for a sink that no longer consumes).  The server plays once it holds prebuf bytes (or after DRAIN) and stops when the queue is empty (UNDERFLOW). */

#ifdef LKL_DEV_TEST
unsigned snd_test_time_scale = 1;                       /* host tests run a scaled clock (their nanouptime import): waits are in real ms */
#define SND_WAIT_SCALE(ms) ((ms) / snd_test_time_scale < 1 ? 1 : (ms) / snd_test_time_scale)
#define SND_PB_ABSORB_MS (8u * snd_test_time_scale)     /* in the (scaled) clock's milliseconds: 8 real ones */
#else
#define SND_WAIT_SCALE(ms) (ms)
#define SND_PB_ABSORB_MS 8u
#endif
/* Virtio-snd has no PCM_CLOSE opcode: XRUN hw_free sends RELEASE before
 * SET_PARAMS/PREPARE, just like a real close.  Allow a brief reuse window;
 * next_wait_ms arms the worker's timed wait to retire an unreused PA stream,
 * so it cannot keep the server sink active past this grace. */
#define SND_XRUN_RELEASE_GRACE_MS 1000u

static u64
pl_window(const struct snd_dev *d)
{
    const struct snd_pa *p = &d->pa;
    u64 lat = p->sink_latency_us * SND_BYTES_PER_MS / 1000u;

    return lat > p->minreq ? lat : p->minreq;
}

/* How long the application may stay silent before a server that still prebuffers is presumed to be DRAINing: snd_pcm_drain() gives up after buffer_size * 1.1 / rate (>= 100 ms) without a completion
 * and the driver is told nothing about it, while a stream holding less than prebuf is never played by the server (PulseAudio clamps the requested full-target prebuf below tlength): the end of a
 * short sound or of an application that stopped after an underflow.  2.5 periods (30 .. 100 ms) is longer than any application's write interval and shorter than ALSA's patience. */
static u64
pl_idle_ms(const struct snd_dev *d)
{
    u64 t = d->period_bytes * 5u / 2u / SND_BYTES_PER_MS;

    return t < 30 ? 30 : (t > 100 ? 100 : t);
}

static u64
pl_played(struct snd_dev *d, u64 now)
{
    const struct snd_pa *p = &d->pa;
    u64 w = p->written_total, req = p->consumed_total, v, lo, hi;

    v = d->pl_anchor_bytes + (d->pl_playing ? (now - d->pl_anchor_ms) * SND_BYTES_PER_MS : 0);
    lo = req < w ? req : w;
    lo = lo > pl_window(d) ? lo - pl_window(d) : 0;                 /* consumption leads the audible sound by up to the sink's render-ahead */
    hi = d->pl_idle || d->pl_drain ? w : req + pl_window(d);      /* a drained / idle stream plays out whatever the evidence says */
    if (hi > w)
        hi = w;
    if (v > hi)
        v = hi;
    if (v < lo)
        v = lo;
    if (v < d->pl_hi)
        v = d->pl_hi;
    d->pl_hi = v;
    return v;
}

/* Start / stop the model's clock according to what the server holds. */
static void
pl_update(struct snd_dev *d, u64 now)
{
    const struct snd_pa *p = &d->pa;
    u64 v = pl_played(d, now), held = p->written_total - v;

    if (!d->pl_playing && !d->pl_idle && !d->pl_drain && held > 0 && held < (p->prebuf ? p->prebuf : 4u) && now >= d->pl_last_write_ms + pl_idle_ms(d))
        d->pl_idle = 1;
    if (!d->pl_playing) {
        if (held > 0 && (held >= (p->prebuf ? p->prebuf : 4u) || d->pl_drain || d->pl_idle)) {
            d->pl_playing = 1;
            d->pl_anchor_ms = now;
            d->pl_anchor_bytes = v;
            d->pb_pending = held;                       /* everything the server holds was received while it prebuffered */
            d->pb_until_ms = now + SND_PB_ABSORB_MS;
        }
    } else if (held == 0) {
        d->pl_playing = 0;                              /* the queue ran dry: the server underflows */
        d->pl_idle = 0;
        d->pl_anchor_bytes = v;
    }
}

/* REQUEST bytes that arrived since the last call.  While the server PLAYS they are space that playback freed: evidence of consumption.  While it PREBUFFERS (it has not started: it holds less than prebuf and
 * nothing played) a REQUEST only replenishes credit for data it RECEIVED: no evidence (PulseAudio and pa_peer do send them: "or while prebuffering").  The server starts playing between our writes and
 * those REQUESTs: the ones that arrive within a few ms of the start are, up to the bytes it had received by then (pb_pending), still that replenishment (a server that sends none loses nothing: its
 * first consumption REQUEST comes minreq / 192 ms after it started, later than that window).  A REQUEST for data the model already believes played (the clock ran ahead of the evidence, or the
 * queue ran dry) is accepted up to pl_hi, so the server-held estimate never drifts and the guest-ahead cap cannot starve. */
static void
pl_classify_requests(struct snd_dev *d, u64 now)
{
    struct snd_pa *p = &d->pa;
    u64 n = p->req_batch, room;

    if (n == 0)
        return;
    p->req_batch = 0;
    pl_update(d, now);
    if (d->pl_playing && d->pb_pending > 0) {
        u64 a = now <= d->pb_until_ms && n > 0 ? (n < d->pb_pending ? n : d->pb_pending) : 0;

        d->pb_pending -= a;
        p->absorbed_total += a;
        n -= a;
        if (now > d->pb_until_ms)
            d->pb_pending = 0;
    }
    if (d->pl_playing) {
        p->consumed_total += n;
        return;
    }
    room = d->pl_hi > p->consumed_total ? d->pl_hi - p->consumed_total : 0;
    p->consumed_total += n < room ? n : room;
}

static void
pl_underflow(struct snd_dev *d, u64 now)
{
    struct snd_pa *p = &d->pa;

    p->consumed_total = p->written_total;               /* everything it was given has been consumed (and re-prebuffering begins) */
    p->req_batch = 0;
    d->pb_pending = 0;
    p->absorbed_total = 0;
    d->pl_idle = 0;

    d->pl_hi = p->written_total;                        /* the server consumed everything it was given */
    d->pl_anchor_bytes = p->written_total;
    d->pl_anchor_ms = now;
    d->pl_playing = 0;
}

static void
pl_reset(struct snd_dev *d)
{
    d->pl_playing = 0;
    d->pl_drain = 0;
    d->pl_idle = 0;
    d->pl_last_write_ms = 0;
    d->pb_pending = d->pb_until_ms = d->pa.absorbed_total = 0;
    d->pl_anchor_ms = d->pl_anchor_bytes = d->pl_hi = 0;
}

static void
wbq_push(struct snd_dev *d, struct snd_job *j)
{
    j->next = NULL;
    if (d->wb_tail != NULL)
        d->wb_tail->next = j;
    else
        d->wb_head = j;
    d->wb_tail = j;
}

static struct snd_job *
wbq_pop(struct snd_dev *d)
{
    struct snd_job *j = d->wb_head;

    if (j != NULL) {
        d->wb_head = j->next;
        if (d->wb_head == NULL)
            d->wb_tail = NULL;
        j->next = NULL;
    }
    return j;
}

static void
tx_complete(struct snd_dev *d, struct snd_job *j, u32 status)
{
    struct vsnd_status s;
    u32 w;

    s.status = status;
    s.latency_bytes = status == VSND_S_OK ? tx_latency(d) : 0;
    w = jw(j, 0, &s, sizeof(s));
    if (status == VSND_S_OK) {
        SST_ADD(tx_ok, 1);
        SND_TR_CODE(12);
    } else if (status == VSND_S_IO_ERR) {
        SST_ADD(tx_io_err, 1);
        SND_TR_CODE(16);
    }
    job_finish(d, j, w);
}

/* Every buffer the guest still waits for: written ones are in the server's hands (OK when the guest merely releases the stream, IO_ERR when the stream was lost), unwritten ones never were (IO_ERR). */
static void
tx_fail_all(struct snd_dev *d, int why)
{
    struct snd_job *j;

    while ((j = wbq_pop(d)) != NULL) {
        SND_TR_WHY(why, 1);
        tx_complete(d, j, why == SND_WHY_RELEASED ? VSND_S_OK : VSND_S_IO_ERR);
    }
    while ((j = txq_pop(d)) != NULL) {
        SND_TR_WHY(why, 1);
        tx_complete(d, j, VSND_S_IO_ERR);
    }
}

/* ---- the connections ------------------------------------------------------------------------------------------------------------------------------------------ */

static int
watch_arm(struct snd_dev *d, struct snd_pa *p, u32 kind)
{
    u32 gen = snd_next_gen(d);
    int e = kq_add(d, p->fd, SND_CK_MAKE(kind, gen));

    if (e == 0)
        p->watch_gen = gen;
    return e;
}

static void
watch_pause(struct snd_dev *d, struct snd_pa *p)
{
    if (p->watch_gen != 0 && p->fd >= 0)
        kq_del(d, p->fd);
    p->watch_gen = 0;                                   /* an event already queued for the old registration is stale */
}

/* The draining connection is done: delete its stream (best effort) and close it. */
static void
zombie_finish(struct snd_dev *d)
{
    struct snd_pa *z = &d->zpa;

    if (z->fd < 0)
        return;
    watch_pause(d, z);
    if (z->stream != 0)
        (void)spa_send_delete(d, z);
    spa_close(d, z);
}

/* The active stream is lost (server gone, error, timeout, killed): close the connection, fail every buffer, tell the guest if it was playing. */
static void
stream_lost(struct snd_dev *d, int e)
{
    struct snd_pa *p = &d->pa;
    int was_running = d->state == SS_RUNNING;

    if (p->fd < 0)
        return;
    if (p->stream != 0) {
        SST_ADD(pa_streams_lost, 1);
        SST_SUB(streams_live, 1);
    } else if (p->open_stage != 0) {
        if (e != SB_ECANCELED)
            SST_ADD(pa_connect_failures, 1);
        d->lazy_open = 1;                               /* as when the connect itself failed: the guest may START again */
    }
    if (e != 0 && e != SB_ECONNRESET && e != SB_ETIMEDOUT && e != SB_ECANCELED)
        SST_ADD(io_errors, 1);
    watch_pause(d, p);
    spa_close(d, p);
    SND_TR_LASTERR(e);
    SND_TR_CODE(e == SB_ETIMEDOUT ? 14 : 7);
    tx_fail_all(d, e == SB_ETIMEDOUT ? SND_WHY_TIMEOUT : SND_WHY_LOST);
    if (was_running)
        ev_raise(d, VSND_EVT_PCM_XRUN);
}

/* Retire the host PA stream on ordinary RELEASE, changed PCM parameters, or
 * expired XRUN RELEASE grace.  A dirty ordinary stream drains on `zpa`; grace
 * expiry discards its tail so it can close immediately. */
static void
stream_retire(struct snd_dev *d)
{
    struct snd_pa *p = &d->pa;
    int e = 0;

    d->lazy_open = 0;
    if (p->fd < 0)
        return;
    if (p->stream == 0) {                               /* still being set up */
        watch_pause(d, p);
        spa_close(d, p);
        return;
    }
    SST_SUB(streams_live, 1);
    watch_pause(d, p);
    if (p->dirty)
        e = spa_send_drain(d, p);
    if (e == 0 && p->ndrain > 0) {
        zombie_finish(d);                               /* a second stream retires while the first still drains: the first is cut */
        dev_memcpy(&d->zpa, p, sizeof(*p));
        spa_init(p);
        d->zpa.deadline_ms = snd_now_ms() + d->zpa.tlength / SND_BYTES_PER_MS + d->cfg.io_timeout_ms;
        if (watch_arm(d, &d->zpa, SND_CK_ZOMB) != 0)
            zombie_finish(d);
        return;
    }
    if (e == 0)
        (void)spa_send_delete(d, p);
    spa_close(d, p);
}

/* A new PCM run starts at byte zero even though its PulseAudio connection is
 * retained.  FLUSH drops the previous run's tail and PREBUF restores the
 * server's startup threshold after a normal STOP sent DRAIN.  Credit belongs
 * to the persistent server stream, not to the run, and must not be reset. */
static int
stream_rewind(struct snd_dev *d)
{
    struct snd_pa *p = &d->pa;
    struct snd_job *j;
    int e;

    if (p->stream == 0) {
        d->xrun_pending = 0;
        pl_reset(d);
        return 0;
    }
    if (p->written_total != 0 || d->pl_drain) {
        e = spa_send_reset(d, p, d->pl_drain);
        if (e != 0) {
            stream_lost(d, e);
            return e;
        }
    }
    /* The prior run's written-but-uncompleted buffers were discarded, not
     * played.  STOPPED may also have new unsent tx buffers: leave those for
     * START rather than failing them with the old run. */
    while ((j = wbq_pop(d)) != NULL)
        tx_complete(d, j, VSND_S_IO_ERR);
    p->written_total = 0;
    p->requested_total = 0;
    p->consumed_total = 0;
    p->req_batch = 0;
    pl_reset(d);
    d->xrun_pending = 0;
    d->starved = d->capped = 0;
    return 0;
}

/* CREATE_PLAYBACK_STREAM's attributes from the SET_PARAMS values. */
static void
stream_attr(const struct snd_dev *d, struct spa_attr *a)
{
    u32 t = (d->buffer_bytes / 2 / d->period_bytes) * d->period_bytes;      /* half the guest buffer, at least two periods, at most buffer - period */

    if (t < 2 * d->period_bytes)
        t = 2 * d->period_bytes;
    if (t > d->buffer_bytes - d->period_bytes)
        t = d->buffer_bytes - d->period_bytes;
    a->tlength = t;
    a->maxlength = 2 * t;
    a->minreq = t >= 2 * d->period_bytes ? d->period_bytes : d->period_bytes / 2;
    /* Fill the target before playback.  PulseAudio clamps 16384 requested bytes to 14340 at the default 48 kHz stream: this costs only START/restart latency, not steady-state latency (tlength/minreq are unchanged). */
    a->prebuf = a->tlength;
}

/* connect + AUTH, then the kqueue registration: SET_CLIENT_NAME and CREATE_PLAYBACK_STREAM follow as the replies arrive (stream_opened), without a time limit: a server that stalls delays the
 * sound, it does not cost the stream, and no control request waits for it.  0 or a FreeBSD errno (the connection is closed). */
static int
stream_open(struct snd_dev *d)
{
    struct snd_pa *p = &d->pa;
    int e;

    if (__atomic_load_n(&d->kq_broken, __ATOMIC_ACQUIRE))
        return SB_ECONNRESET;                           /* no event could ever be delivered */
    e = spa_connect(d, p);
    if (e == 0)
        e = spa_auth_send(d, p);
    if (e == 0)
        e = watch_arm(d, p, SND_CK_SOCK);
    if (e != 0) {
        if (e != SB_ECANCELED)
            SST_ADD(pa_connect_failures, 1);
        spa_close(d, p);
        return e;
    }
    pl_reset(d);
    return 0;
}

/* A reply of the setup arrived: the next request, or the stream is there. */
static int
stream_opened(struct snd_dev *d)
{
    struct snd_pa *p = &d->pa;
    struct spa_attr a;
    int e;

    stream_attr(d, &a);
    e = spa_open_step(d, p, &a);
    if (e == 0 && p->stream != 0) {
        SST_ADD(streams_live, 1);
        pl_reset(d);
        d->stall_since = snd_now_ms();
    }
    return e;
}

/* How far the guest's pointer may run ahead of playback: ALSA reads "hw_ptr == appl_ptr" (every buffer completed) as an underrun when stop_threshold is the buffer size, so the server may never hold the whole
 * guest buffer: at least one period of tx buffers stays pending (uncompleted) while the guest has written that much. */
static u64
tx_ahead_cap(const struct snd_dev *d)
{
    return d->buffer_bytes - d->period_bytes;
}

/* ---- tx pacing ------------------------------------------------------------------------------------------------------------------------------------------------- */

/* Write what the head buffer and the server's credit allow.  Returns 1 when something was written or completed (call again), 0 when it has to wait for an event. */
static int
tx_pump(struct snd_dev *d)
{
    struct snd_pa *p = &d->pa;
    struct snd_job *j = d->tx_head;
    u32 n, got;
    int e;

    if (j == NULL || d->state != SS_RUNNING || p->stream == 0)
        return 0;
    if (j->off < j->len) {
        u64 room = j->len - j->off;

        if (p->credit < 4) {
            if (!d->starved) {
                d->starved = 1;
                SND_TR_STARVED();
                SND_TR_CODE(13);
            }
            return 0;
        }
        d->starved = 0;
        u64 queued = spa_queued(p), cap = tx_ahead_cap(d);

        n = SND_CHUNK;
        if (n > room)
            n = (u32)room;
        if (n > p->credit)
            n = (u32)p->credit;
        if (queued >= cap) {                            /* the server holds all the guest may be ahead by: wait for playback to free space (a REQUEST) */
            if (!d->capped) {
                d->capped = 1;
                SND_TR_CAPPED();
            }
            return 0;
        }
        d->capped = 0;
        if (n > cap - queued)
            n = (u32)(cap - queued);
        n &= ~3u;
        if (n == 0)
            return 0;
        got = jr(j, 4ull + j->off, d->stage + SPA_DESC_LEN, n);
        if (got != n) {                                 /* the chain cannot shrink: defensive */
            (void)txq_pop(d);
            SST_ADD(malformed, 1);
            tx_complete(d, j, VSND_S_BAD_MSG);
            return 1;
        }
#ifdef LKL_SND_TRACE
        {
            u64 t0 = snd_now_ms();

            e = spa_send_block(d, p, d->stage, n);
            SND_TR_SENDMAX(snd_now_ms() - t0);
        }
#else
        e = spa_send_block(d, p, d->stage, n);
#endif
        if (e != 0) {
            SND_TR_SENDERR();
            stream_lost(d, e);                          /* completes j (and the rest) with IO_ERR */
            return 1;
        }
        j->off += n;
        d->stall_since = snd_now_ms();
        d->pl_last_write_ms = d->stall_since;
        {
            int in_window = d->pl_playing && d->stall_since <= d->pb_until_ms;     /* the server may not have noticed that it started yet: this block is prebuffer too */

            pl_update(d, d->stall_since);
            if (in_window && d->pl_playing)
                d->pb_pending += n;
        }
    }
    if (j->off == j->len) {                             /* fully written: it completes when the sound has played (wb_pump) */
        (void)txq_pop(d);
        j->end = p->written_total;
        wbq_push(d, j);
    }
    return 1;
}

/* Complete the written buffers whose end playback has reached to within one period (the lead: hw_ptr may run that far ahead of the sound, like a DMA engine's in-flight period).  Returns 1 when
 * buffers were completed.  Only while RUNNING: STOPPED keeps hw_ptr where it is. */
static int
wb_pump(struct snd_dev *d)
{
    struct snd_job *j;
    u64 now, v, lead = d->period_bytes;
    int did = 0;

    if (d->wb_head == NULL || d->state != SS_RUNNING || d->pa.stream == 0)
        return 0;
    now = snd_now_ms();
    pl_update(d, now);
    v = d->pl_hi;
    while ((j = d->wb_head) != NULL && v + lead >= j->end) {
        (void)wbq_pop(d);
        tx_complete(d, j, VSND_S_OK);
        did = 1;
    }
    if (did)
        d->stall_since = now;
    return did;
}

/* Milliseconds until the head written buffer becomes due: 0 = due now, UINT64_MAX = no time-based answer (not playing, or the server's evidence must advance first). */
static u64
wb_due_in(struct snd_dev *d, u64 now)
{
    const struct snd_pa *p = &d->pa;
    struct snd_job *j = d->wb_head;
    u64 need, hi, t;

    if (j == NULL || d->state != SS_RUNNING || p->stream == 0)
        return ~0ull;
    pl_update(d, now);
    if (j->end <= d->period_bytes)
        return 0;
    need = j->end - d->period_bytes;
    if (d->pl_hi >= need)
        return 0;
    hi = p->consumed_total + pl_window(d);
    if (hi > p->written_total)
        hi = p->written_total;
    if (!d->pl_playing && !d->pl_drain && p->written_total > d->pl_hi) {               /* the server prebuffers: the idle presumption is the next event */
        t = d->pl_last_write_ms + pl_idle_ms(d);
        return t > now ? t - now : 0;
    }
    if (d->pl_idle || d->pl_drain)
        hi = p->written_total;
    if (!d->pl_playing || need > hi)
        return ~0ull;
    t = d->pl_anchor_ms + (need - d->pl_anchor_bytes + SND_BYTES_PER_MS - 1) / SND_BYTES_PER_MS;
    return t > now ? t - now : 0;
}

/* ---- control requests ------------------------------------------------------------------------------------------------------------------------------------------ */

/* Write the status word and finish. */
static void
ctl_reply(struct snd_dev *d, struct snd_job *j, u32 status)
{
    u32 w = 0;

    if (status != VSND_S_OK)
        SST_ADD(ctl_errors, 1);
    if (j->in_bytes >= 4)
        w = jw(j, 0, &status, 4);
    else
        SST_ADD(malformed, 1);                          /* no room for even the status: the request is just dropped */
    job_finish(d, j, w);
}

static int
ctl_short(struct snd_dev *d, struct snd_job *j, u64 need)
{
    if (j->out_bytes >= need)
        return 0;
    SST_ADD(malformed, 1);
    ctl_reply(d, j, VSND_S_BAD_MSG);
    return 1;
}

static void
do_pcm_info(struct snd_dev *d, struct snd_job *j)
{
    struct vsnd_query q;
    struct vsnd_pcm_info info;
    u8 rec[256];
    u64 need;
    u32 i, w;

    SST_ADD(pcm_info, 1);
    if (ctl_short(d, j, sizeof(q)))
        return;
    (void)jr(j, 0, &q, sizeof(q));
    if (q.size < sizeof(info) || q.size > sizeof(rec) || (u64)q.start_id + q.count > 1) {
        ctl_reply(d, j, VSND_S_BAD_MSG);
        return;
    }
    need = 4ull + (u64)q.count * q.size;
    if (j->in_bytes < need) {
        ctl_reply(d, j, VSND_S_BAD_MSG);
        return;
    }
    dev_memset(&info, 0, sizeof(info));
    info.features = 1u << VSND_PCM_F_EVT_XRUNS;
    info.formats = 1ull << VSND_PCM_FMT_S16;
    info.rates = 1ull << VSND_PCM_RATE_48000;
    info.direction = VSND_D_OUTPUT;
    info.channels_min = 2;
    info.channels_max = 2;
    {
        u32 status = VSND_S_OK;

        w = jw(j, 0, &status, 4);
    }
    for (i = 0; i < q.count; i++) {
        dev_memset(rec, 0, sizeof(rec));
        dev_memcpy(rec, &info, sizeof(info));
        w += jw(j, 4ull + (u64)i * q.size, rec, q.size);
    }
    job_finish(d, j, w);
}

static int
params_ok(u32 buffer, u32 period)
{
    if ((period & 3u) != 0 || period < SND_PERIOD_MIN || period > SND_PERIOD_MAX || buffer > SND_BUFFER_MAX || buffer % period != 0)
        return 0;
    return buffer / period >= SND_PERIODS_MIN && buffer / period <= SND_PERIODS_MAX;
}

static void
do_set_params(struct snd_dev *d, struct snd_job *j)
{
    struct vsnd_set_params p;

    SST_ADD(set_params, 1);
    if (ctl_short(d, j, sizeof(p)))
        return;
    (void)jr(j, 0, &p, sizeof(p));
    if (p.stream_id != 0 || d->state == SS_RUNNING || d->state == SS_STOPPED || (p.features & ~(1u << VSND_PCM_F_EVT_XRUNS)) != 0) {
        ctl_reply(d, j, VSND_S_BAD_MSG);
        return;
    }
    if (p.format != VSND_PCM_FMT_S16 || p.rate != VSND_PCM_RATE_48000 || p.channels != 2) {
        ctl_reply(d, j, VSND_S_NOT_SUPP);
        return;
    }
    if (!params_ok(p.buffer_bytes, p.period_bytes)) {
        ctl_reply(d, j, VSND_S_BAD_MSG);
        return;
    }
    SND_TR_CODE(6);
    tx_fail_all(d, SND_WHY_RELEASED);                   /* a prepared stream is released first */
    d->release_deadline_ms = 0;
    if (d->pa.fd >= 0 && (d->buffer_bytes != p.buffer_bytes || d->period_bytes != p.period_bytes))
        stream_retire(d);                               /* only a real PCM configuration change replaces the host stream */
    else if (stream_rewind(d) != 0) {
        ctl_reply(d, j, VSND_S_IO_ERR);
        return;
    }
    d->buffer_bytes = p.buffer_bytes;
    d->period_bytes = p.period_bytes;
    d->features = p.features;
    d->state = SS_PARAMS;
#if defined(LKL_SMP) && (LKL_CORE_TEST || defined(LKL_PROF_DETAIL))
    lkl_printf("snd: ctl seq=%llu SET_PARAMS period=%u buffer=%u fs=%x\n",
               (unsigned long long)SST_GET(ctl_requests), d->period_bytes, d->buffer_bytes, d->features);
#endif
    ctl_reply(d, j, VSND_S_OK);
}

static void
do_pcm_simple(struct snd_dev *d, struct snd_job *j, u32 code)
{
    struct vsnd_pcm_hdr h;
    u32 status = VSND_S_OK;
#if defined(LKL_SMP) && (LKL_CORE_TEST || defined(LKL_PROF_DETAIL))
    const u32 previous_state = d->state;
#endif

    if (code == VSND_R_PCM_PREPARE)
        SST_ADD(prepares, 1);
    else if (code == VSND_R_PCM_START)
        SST_ADD(starts, 1);
    else if (code == VSND_R_PCM_STOP)
        SST_ADD(stops, 1);
    else
        SST_ADD(releases, 1);
    if (ctl_short(d, j, sizeof(h)))
        return;
    (void)jr(j, 0, &h, sizeof(h));
    if (h.stream_id != 0) {
        ctl_reply(d, j, VSND_S_BAD_MSG);
        return;
    }
    switch (code) {
    case VSND_R_PCM_PREPARE:
        if (d->state == SS_UNSET || d->state == SS_RUNNING) {
            status = VSND_S_BAD_MSG;
            break;
        }
        tx_fail_all(d, d->pa.stream != 0 && d->pa.written_total > d->pa.consumed_total
                       ? SND_WHY_LOST : SND_WHY_RELEASED); /* flushed, unplayed buffers cannot complete OK */
        d->release_deadline_ms = 0;
        if (stream_rewind(d) != 0) {
            status = VSND_S_IO_ERR;
            break;
        }
        d->lazy_open = d->pa.fd < 0;                     /* a prepared-but-never-started PCM still opens lazily */
        SND_TR_CODE(3);
        d->state = SS_PREPARED;
        break;
    case VSND_R_PCM_START:
        if (d->state != SS_PREPARED && d->state != SS_STOPPED) {
            status = VSND_S_BAD_MSG;
            break;
        }
        if (d->pa.stream != 0 && d->state == SS_STOPPED && stream_rewind(d) != 0) {
            status = VSND_S_IO_ERR;
            break;
        }
        if (d->pa.fd < 0 && d->lazy_open) {
            if (stream_open(d) != 0) {                  /* held buffers stay held: the guest may START again */
                d->lazy_open = 1;
                status = VSND_S_IO_ERR;
                SND_TR_CODE(4);
                break;
            }
            d->lazy_open = 0;
        }
        if (d->pa.fd < 0) {
            status = VSND_S_IO_ERR;
            SND_TR_CODE(15);
            break;
        }
        SND_TR_CODE(1);
        d->state = SS_RUNNING;
        d->stall_since = snd_now_ms();
        break;
    case VSND_R_PCM_STOP:
        if (d->state != SS_RUNNING) {
            status = VSND_S_BAD_MSG;
            break;
        }
        SND_TR_CODE(2);
        d->state = SS_STOPPED;
        if (d->pa.stream != 0 && d->pa.dirty && !d->xrun_pending) {
            int e = spa_send_drain(d, &d->pa);

            if (e != 0)
                stream_lost(d, e);
            else {
                d->pl_drain = 1;                        /* a normal STOP plays out the tail; XRUN recovery need not wait for it */
                pl_update(d, snd_now_ms());
            }
        }
        break;
    default:                                            /* RELEASE */
        if (d->state == SS_UNSET || d->state == SS_RUNNING) {
            status = VSND_S_BAD_MSG;
            break;
        }
        SND_TR_CODE(5);
        tx_fail_all(d, SND_WHY_RELEASED);
        if (d->xrun_pending && d->pa.stream != 0)
            d->release_deadline_ms = snd_now_ms() + SND_XRUN_RELEASE_GRACE_MS;
        else
            stream_retire(d);                           /* ordinary PCM close: drain its tail and delete the host stream */
        d->state = SS_RELEASED;
        break;
    }
#if defined(LKL_SMP) && (LKL_CORE_TEST || defined(LKL_PROF_DETAIL))
    lkl_printf("snd: ctl seq=%llu op=%x state=%u->%u status=%x pa=%u xrun=%u\n",
               (unsigned long long)SST_GET(ctl_requests), code, previous_state, d->state, status,
               d->pa.stream, (unsigned)d->xrun_pending);
#endif
    ctl_reply(d, j, status);
}

/* JACK_INFO / CHMAP_INFO: there are no entries.  JACK_REMAP: there is no jack. */
static void
do_empty_info(struct snd_dev *d, struct snd_job *j)
{
    struct vsnd_query q;

    if (ctl_short(d, j, sizeof(q)))
        return;
    (void)jr(j, 0, &q, sizeof(q));
    ctl_reply(d, j, q.count == 0 ? VSND_S_OK : VSND_S_NOT_SUPP);
}

static void
do_ctl(struct snd_dev *d, struct snd_job *j)
{
    u32 code = 0;

    SST_ADD(ctl_requests, 1);
    if (jr(j, 0, &code, 4) < 4) {
        SST_ADD(malformed, 1);
        ctl_reply(d, j, VSND_S_BAD_MSG);
        return;
    }
    switch (code) {
    case VSND_R_PCM_INFO:
        do_pcm_info(d, j);
        break;
    case VSND_R_PCM_SET_PARAMS:
        do_set_params(d, j);
        break;
    case VSND_R_PCM_PREPARE:
    case VSND_R_PCM_RELEASE:
    case VSND_R_PCM_START:
    case VSND_R_PCM_STOP:
        do_pcm_simple(d, j, code);
        break;
    case VSND_R_JACK_INFO:
    case VSND_R_CHMAP_INFO:
        do_empty_info(d, j);
        break;
    default:                                            /* JACK_REMAP and everything unknown */
        ctl_reply(d, j, VSND_S_NOT_SUPP);
        break;
    }
}

/* A tx buffer taken from the queue. */
static void
do_tx(struct snd_dev *d, struct snd_job *j)
{
    u32 sid = 0;
    u64 data;

    SST_ADD(tx_buffers, 1);
    if (j->out_bytes < 4 || jr(j, 0, &sid, 4) < 4 || sid != 0 || j->in_bytes < sizeof(struct vsnd_status) ||
        d->state == SS_UNSET || d->state == SS_PARAMS || d->state == SS_RELEASED) {
        SST_ADD(malformed, 1);
        tx_complete(d, j, VSND_S_BAD_MSG);
        return;
    }
    data = j->out_bytes - 4;
    if ((data & 3u) != 0 || data > d->buffer_bytes) {
        SST_ADD(malformed, 1);
        tx_complete(d, j, VSND_S_BAD_MSG);
        return;
    }
    j->len = (u32)data;
    j->off = 0;
    if (d->pa.fd < 0 && (!d->lazy_open || d->state == SS_RUNNING)) {    /* no server stream and none to come: nothing can consume it */
        SND_TR_WHY(SND_WHY_NOSTREAM, 1);
        tx_complete(d, j, VSND_S_IO_ERR);
        return;
    }
    SST_ADD(tx_bytes, data);
    if (d->tx_head == NULL)
        d->stall_since = snd_now_ms();
    txq_push(d, j);
}

static void
handle_job(struct snd_dev *d, struct snd_job *j)
{
    if (job_chain(j) != 0) {                            /* no memory for the chain: dropped (the guest's own timeout applies) */
        SST_ADD(malformed, 1);
        job_finish(d, j, 0);
        return;
    }
    if (j->q == SND_Q_CONTROL)
        do_ctl(d, j);
    else
        do_tx(d, j);
}

/* ---- events (the kqueue) -------------------------------------------------------------------------------------------------------------------------------------- */

static void
handle_event(struct snd_dev *d, const struct snd_evt *ev)
{
    u32 kind = SND_CK_KIND(ev->cookie), gen = SND_CK_GEN(ev->cookie), events = 0;
    struct snd_pa *p;
    int e;

    if (kind == SND_CK_PUMP) {                          /* the kqueue wait failed for good: no event can be delivered any more */
        __atomic_store_n(&d->kq_broken, 1, __ATOMIC_RELEASE);
        stream_lost(d, SB_ECONNRESET);
        zombie_finish(d);
        return;
    }
    if (kind != SND_CK_SOCK && kind != SND_CK_ZOMB)
        return;
    p = kind == SND_CK_SOCK ? &d->pa : &d->zpa;
    if (p->fd < 0 || p->watch_gen == 0 || p->watch_gen != gen) {
        SND_TR_STALE();
        return;                                         /* stale */
    }
    SND_TR_EVENT();
    p->watch_gen = 0;                                   /* one-shot: consumed */
    if ((ev->flags & LKL_KQ_EV_ERROR) != 0 || ((ev->flags & LKL_KQ_EV_EOF) != 0 && ev->data <= 0))
    {
        e = SB_ECONNRESET;                              /* the server closed its end */
        SND_TR_CODE(10);
    } else
        e = spa_read(d, p, ev->data > 0x7fffffff ? 0x7fffffffu : (u32)ev->data, &events);
    if (e == 0 && kind == SND_CK_SOCK && p->open_stage != 0 && p->have_reply)
        e = stream_opened(d);
    if (e == 0 && (events & SPA_EV_DRAIN_ACK) != 0)
        SND_TR_CODE(11);
    if (e == 0 && kind == SND_CK_ZOMB && (events & SPA_EV_DRAIN_ACK) != 0) {
        zombie_finish(d);
        return;
    }
    if (e == 0 && kind == SND_CK_SOCK) {
        if ((events & SPA_EV_REQUEST) != 0) {
            const u64 now = snd_now_ms(), consumed = p->consumed_total;

            pl_classify_requests(d, now);
            /* A REQUEST is credit, not necessarily playback. Writes and
             * completions refresh the deadline themselves; only evidence of
             * newly consumed PCM can extend it while neither is possible. */
            if (p->consumed_total > consumed && consumed < p->written_total)
                d->stall_since = now;
            SND_TR_CODE(8);
            SND_TR_REQUEST_TIME();
        }
        if ((events & SPA_EV_UNDERFLOW) != 0) {
            pl_underflow(d, snd_now_ms());
            if (d->state == SS_RUNNING)
                d->xrun_pending = 1;
            SND_TR_CODE(9);
            if (d->state == SS_RUNNING)
                ev_raise(d, VSND_EVT_PCM_XRUN);
        }
    }
    if (e == 0)
        e = watch_arm(d, p, kind);
    if (e != 0) {
        if (kind == SND_CK_SOCK)
            stream_lost(d, e);
        else
            zombie_finish(d);
    }
}

/* The event queue: the pump pushes, the worker pops (both under d->lock). */
static void
evq_push(struct snd_dev *d, u64 cookie, lkl_s64 data, u32 flags)
{
    lkl_host_hlock_lock(d->lock);
    if (d->evq_tail - d->evq_head < d->evq_cap) {
        struct snd_evt *e = &d->evq[d->evq_tail % d->evq_cap];

        e->cookie = cookie;
        e->data = data;
        e->flags = flags;
        d->evq_tail++;
    } else {
        d->evq_dropped++;                               /* cannot happen: at most two armed registrations */
    }
    lkl_host_hlock_unlock(d->lock);
}

static int
evq_pop(struct snd_dev *d, struct snd_evt *out)
{
    int have = 0;

    lkl_host_hlock_lock(d->lock);
    if (d->evq_tail != d->evq_head) {
        *out = d->evq[d->evq_head % d->evq_cap];
        d->evq_head++;
        have = 1;
    }
    lkl_host_hlock_unlock(d->lock);
    return have;
}

static struct snd_job *
inbox_pop(struct snd_dev *d)
{
    struct snd_job *j;

    lkl_host_hlock_lock(d->lock);
    j = d->in_head;
    if (j != NULL) {
        d->in_head = j->next;
        if (d->in_head == NULL)
            d->in_tail = NULL;
        j->next = NULL;
    }
    lkl_host_hlock_unlock(d->lock);
    return j;
}

/* ---- the pump ------------------------------------------------------------------------------------------------------------------------------------------------- */

static void
snd_pump_main(void *arg)
{
    struct snd_dev *d = arg;
    struct lkl_kq_event ev[8];
    void *td = dev_curthread();
    unsigned empty = 0;

    enum { EMPTY_LIMIT = 32, BACKOFF_MS = 10 };

    for (;;) {
        int n = DK(kq_op)(td, LKL_KQ_WAIT, d->kq, -1, NULL, ev, 8, -1), i;

        if (__atomic_load_n(&d->pump_stop, __ATOMIC_ACQUIRE))
            break;
        if (n == 0 || n == -SB_EINTR) {
            /* Repeated empty/interrupt returns from an infinite wait must
             * not turn this real-time kthread into a polling loop. */
            if (empty < EMPTY_LIMIT) {
                if (++empty == EMPTY_LIMIT)
                    lkl_printf("snd: kqueue returned %u times without an event; backing off %u ms\n", EMPTY_LIMIT, BACKOFF_MS);
                else
                    continue;
            }
            (void)lkl_host_wait_ms_teardown(&d->pump_stop, 0, BACKOFF_MS);
            continue;
        }
        if (n < 0) {
            /* A hard error cannot recover by waiting again. */
            evq_push(d, SND_CK_MAKE(SND_CK_PUMP, 1), 0, 0);        /* the wait is broken: tell the worker, then stop */
            snd_kick(d);
            break;
        }
        empty = 0;
        for (i = 0; i < n; i++)
            evq_push(d, (u64)(unsigned long)ev[i].udata, ev[i].data, ev[i].flags);
        snd_kick(d);
    }
}

/* ---- the worker ------------------------------------------------------------------------------------------------------------------------------------------------ */

static void
do_open(struct snd_dev *d)
{
    void *td = dev_curthread();
    int e;

    e = DK(finstall)(td, d->dir_fp, &d->dir_fd, 0, NULL);     /* finstall requires td == curthread of the owning process: the kproc's table */
    if (e != 0) {
        d->dir_fd = -1;
        d->open_err = e;
        return;
    }
    SST_ADD(native_fds, 1);
    lkl_fd_acct_open(LKL_FA_SND);
    (void)DK(fdrop)(d->dir_fp, td);
    d->dir_fp = NULL;
    e = DK(kq_op)(td, LKL_KQ_CREATE, -1, -1, NULL, NULL, 0, 0);          /* returns the kqueue descriptor */
    if (e < 0) {
        d->kq = -1;
        d->open_err = -e;
        return;
    }
    d->kq = e;
    SST_ADD(native_fds, 1);
    lkl_fd_acct_open(LKL_FA_SND);
    d->pump = dev_thread_create(snd_pump_main, d);
    if (d->pump == 0) {
        d->open_err = SB_ENOMEM;
        return;
    }
    d->pump_up = 1;
    SST_ADD(nthreads, 1);
    DEV_ATOMIC_ADD(&dev_stats.nworkers, 1);
    if ((d->cfg.flags & LKL_SND_F_REQUIRE_SERVER) != 0) {   /* the server must be there: connect, authenticate, hang up */
        struct snd_pa *p = &d->pa;

        e = spa_connect(d, p);
        if (e == 0)
            e = spa_auth(d, p);
        if (e != 0)
            SST_ADD(pa_connect_failures, 1);
        spa_close(d, p);
        if (e != 0) {
            d->open_err = e;
            return;
        }
    }
    d->open_err = 0;
}

static void
do_teardown(struct snd_dev *d)
{
    void *td = dev_curthread();
    struct snd_job *j;

    while ((j = txq_pop(d)) != NULL)                    /* the guest is gone: nothing is completed */
        job_put(d, j);
    while ((j = wbq_pop(d)) != NULL)
        job_put(d, j);
    if (d->pa.stream != 0)
        SST_SUB(streams_live, 1);
    spa_close(d, &d->pa);
    spa_close(d, &d->zpa);
    if (d->pump_up) {
        __atomic_store_n(&d->pump_stop, 1, __ATOMIC_RELEASE);
        lkl_host_wake(&d->pump_stop);
        (void)DK(kq_op)(td, LKL_KQ_WAKE, d->kq, -1, NULL, NULL, 0, 0);
        dev_ops->thread_join(d->pump);
        d->pump_up = 0;
        SST_SUB(nthreads, 1);
        DEV_ATOMIC_SUB(&dev_stats.nworkers, 1);
    }
    if (d->kq >= 0) {
        (void)DK(kern_close)(td, d->kq);
        d->kq = -1;
        SST_SUB(native_fds, 1);
        lkl_fd_acct_close(LKL_FA_SND);
    }
    if (d->dir_fd >= 0) {
        (void)DK(kern_close)(td, d->dir_fd);
        d->dir_fd = -1;
        SST_SUB(native_fds, 1);
        lkl_fd_acct_close(LKL_FA_SND);
    }
}

/* Deadlines: a head buffer without progress, a frame that does not complete, a drain that does not finish. */
static void
check_deadlines(struct snd_dev *d)
{
    u64 now = snd_now_ms(), io = d->cfg.io_timeout_ms;

    if (d->pa.stream != 0 && d->state == SS_RUNNING && (d->tx_head != NULL || d->wb_head != NULL) && now - d->stall_since >= io) {
        SST_ADD(io_timeouts, 1);
        stream_lost(d, SB_ETIMEDOUT);
    }
    if (d->pa.stream != 0 && d->pa.rx_since_ms != 0 && now - d->pa.rx_since_ms >= io) {
        SST_ADD(io_timeouts, 1);
        stream_lost(d, SB_ETIMEDOUT);
    }
    if (d->zpa.fd >= 0 && (now >= d->zpa.deadline_ms || (d->zpa.rx_since_ms != 0 && now - d->zpa.rx_since_ms >= io)))
        zombie_finish(d);
    if (d->state == SS_RELEASED && d->release_deadline_ms != 0 && now >= d->release_deadline_ms) {
        d->release_deadline_ms = 0;
        /* XRUN RELEASE discards old PCM, never drains it after the grace.
         * Otherwise a dirty tail or old DRAIN ack would turn the expired
         * stream into a live zombie and keep the sink active for seconds. */
        d->pa.dirty = 0;
        d->pa.ndrain = 0;
        stream_retire(d);
    }
}

/* How long the worker may sleep before a deadline needs it. */
static u32
next_wait_ms(struct snd_dev *d)
{
    u64 now = snd_now_ms(), io = d->cfg.io_timeout_ms, best = SND_IDLE_MS, t;

    if (d->pa.stream != 0 && d->state == SS_RUNNING && (d->tx_head != NULL || d->wb_head != NULL)) {
        t = d->stall_since + io;
        best = t > now ? (t - now < best ? t - now : best) : 1;
    }
    t = wb_due_in(d, now);                              /* the head written buffer becomes due (completion timer): about every period */
    if (t != ~0ull && t < best)
        best = t;
    if (d->pa.stream != 0 && d->pa.rx_since_ms != 0) {
        t = d->pa.rx_since_ms + io;
        best = t > now ? (t - now < best ? t - now : best) : 1;
    }
    if (d->zpa.fd >= 0) {
        t = d->zpa.deadline_ms;
        if (d->zpa.rx_since_ms != 0 && d->zpa.rx_since_ms + io < t)
            t = d->zpa.rx_since_ms + io;
        best = t > now ? (t - now < best ? t - now : best) : 1;
    }
    if (d->state == SS_RELEASED && d->release_deadline_ms != 0) {
        t = d->release_deadline_ms;
        best = t > now ? (t - now < best ? t - now : best) : 1;
    }
#if defined(LKL_SMP) && (LKL_CORE_TEST || defined(LKL_PROF_DETAIL))
    if (d->state == SS_RUNNING && d->traced_stall_since != d->stall_since && !lkl_host_is_dead()) {
        const u64 due = d->stall_since + 250;
        struct dev_vq_cursors tx;

        /* Sample even an apparently empty inbox after audio stops making
         * progress: a missed guest kick cannot wake the worker itself. */
        if (due <= now && dev_virtio_queue_cursors(&d->dev, SND_Q_TX, &tx)) {
            d->traced_stall_since = d->stall_since;
            lkl_printf("snd: tx-vq age_ms=%llu avail=%u seen=%u arm=%u used=%u arm_irq=%u irq=%x tx=%u wb=%u credit=%llu\n",
                       (unsigned long long)(now - d->stall_since), (unsigned)tx.avail, (unsigned)tx.last_avail,
                       (unsigned)tx.avail_event, (unsigned)tx.used, (unsigned)tx.used_event, tx.irq_status,
                       (unsigned)(d->tx_head != NULL), (unsigned)(d->wb_head != NULL), (unsigned long long)d->pa.credit);
        } else {
            const u64 wait = due > now ? due - now : 50;

            if (wait < best)
                best = wait;
        }
    }
#endif
    return best < 1 ? 1 : (u32)best;
}

/* The worker's idle wait is DEAD-agnostic (HALT flags the core DEAD before the devices go): under DEAD it takes no more guest work (completing a request would run Linux) and only serves the
 * stop, whose teardown closes the kproc descriptors that nobody else can. */
static void
snd_worker(void *arg)
{
    struct snd_dev *d = arg;
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("snd.worker"));

    for (;;) {
        u32 seen = __atomic_load_n(&d->kick, __ATOMIC_SEQ_CST);
        struct snd_evt ev;
        struct snd_job *j;
        int stop, open;
        lkl_u64 ft0;

        lkl_host_hlock_lock(d->lock);
        open = d->open_req == 1;
        if (open)
            d->open_req = 2;
        stop = __atomic_load_n(&d->stopping, __ATOMIC_ACQUIRE);
        lkl_host_hlock_unlock(d->lock);
        if (open) {
            lkl_mw_found(&mw, &d->kick);                /* producer-driven work (the open request, an event, a job) found after a timed-out wait with the kick word unmoved: the wake never came; the next-deadline timer work (tx/wb pumps) is time-driven and never counts */
            do_open(d);
            lkl_host_hlock_lock(d->lock);
            d->open_req = 3;
            lkl_host_hlock_unlock(d->lock);
            snd_done(d);
            continue;
        }
        if (stop)
            break;
        if (!lkl_host_is_dead()) {
            if (evq_pop(d, &ev)) {
                lkl_mw_found(&mw, &d->kick);
                ft0 = lkl_ft_tsc();
                handle_event(d, &ev);                   /* the server's socket: input, credits, playback evidence */
                LKL_FT_END("snd.event", ft0);
                continue;
            }
            j = inbox_pop(d);
            if (j != NULL) {
                lkl_mw_found(&mw, &d->kick);
                ft0 = lkl_ft_tsc();
                handle_job(d, j);
                LKL_FT_END("snd.job", ft0);             /* a control request or a tx buffer taken from the inbox */
                continue;
            }
            ft0 = lkl_ft_tsc();
            if (tx_pump(d)) {                           /* a block written to the server (the blocking send is snd.pa_block) */
                LKL_FT_END("snd.tx_pump", ft0);
                continue;
            }
            ft0 = lkl_ft_tsc();
            if (wb_pump(d)) {                           /* played buffers completed to the guest: used ring + interrupt */
                LKL_FT_END("snd.wb_pump", ft0);
                continue;
            }
            check_deadlines(d);
        }
        {
            u32 want_ms = SND_WAIT_SCALE(next_wait_ms(d));

            (void)lkl_mw_wait_ms_teardown(&mw, &d->kick, seen, want_ms);
            if (mw.to)          /* the wait ran its whole timeout (a due playback completion, a deadline): how much later than asked the worker got going again = the host timer + scheduler lateness the audio pacing sees */
                lkl_mw_latency(LKL_MW_SITE("snd.timer_late"), mw.to_ns > (lkl_u64)want_ms * 1000000ull ? mw.to_ns - (lkl_u64)want_ms * 1000000ull : 0);
        }
    }
    do_teardown(d);
}

/* ---- the virtio side -------------------------------------------------------------------------------------------------------------------------------- */

static int
snd_check_features(struct dev_vdev *dev)
{
    return (dev->driver_features & ~dev->device_features) == 0 ? 0 : -LKL_EINVAL;
}

/* rxq: output only, the device never fills a buffer.  Complete it at once with IO_ERR in the last 8 writable bytes when they exist. */
static void
snd_rx_reject(struct dev_vreq *req)
{
    u32 used = 0;
    u16 i;

    SST_ADD(malformed, 1);
    if (req->buf_count <= DEV_VIRTIO_REQ_MAX_BUFS)
        for (i = req->buf_count; i > 0; i--)
            if (req->buf_write[i - 1] && req->buf[i - 1].iov_len >= sizeof(struct vsnd_status)) {
                struct vsnd_status s;

                s.status = VSND_S_IO_ERR;
                s.latency_bytes = 0;
                dev_memcpy((u8 *)req->buf[i - 1].iov_base + req->buf[i - 1].iov_len - sizeof(s), &s, sizeof(s));
                used = sizeof(s);
                break;
            }
    dev_virtio_req_complete(req, used);
}

/* Runs on the LKL CPU-lease holder: never sleeps, never touches the server. */
static int
snd_enqueue(struct dev_vdev *dev, int q, struct dev_vreq *req)
{
    struct snd_dev *d = (struct snd_dev *)dev;
    struct snd_job *j;

    if (q == SND_Q_RX) {
        snd_rx_reject(req);
        return 0;
    }
    if (q == SND_Q_EVENT) {                             /* held until an event happens */
        req->next = NULL;
        lkl_host_hlock_lock(d->lock);
        if (d->ev_tail != NULL)
            d->ev_tail->next = req;
        else
            d->ev_head = req;
        d->ev_tail = req;
        lkl_host_hlock_unlock(d->lock);
        return 0;
    }
    j = job_get(d);
    if (j == NULL || __atomic_load_n(&d->stopping, __ATOMIC_ACQUIRE)) {
        if (j != NULL)
            job_put(d, j);
        dev_virtio_req_complete(req, 0);
        return 0;
    }
    j->req = req;
    j->q = q;
    lkl_host_hlock_lock(d->lock);
    if (d->in_tail != NULL)
        d->in_tail->next = j;
    else
        d->in_head = j;
    d->in_tail = j;
    lkl_host_hlock_unlock(d->lock);
    snd_kick(d);
    return 0;
}

static void
snd_shutdown(struct dev_vdev *dev)
{
    struct snd_dev *d = (struct snd_dev *)dev;
    struct snd_job *j;

    lkl_host_hlock_lock(d->lock);
    __atomic_store_n(&d->stopping, 1, __ATOMIC_RELEASE);
    while ((j = d->in_head) != NULL) {                  /* queued work is dropped: the guest is gone */
        d->in_head = j->next;
        j->next = d->free_jobs;
        d->free_jobs = j;
    }
    d->in_tail = NULL;
    d->ev_head = d->ev_tail = NULL;
    lkl_host_hlock_unlock(d->lock);
    snd_kick(d);
    if (d->worker_up) {
        dev_ops->thread_join(d->worker);
        d->worker_up = 0;
        SST_SUB(nthreads, 1);
        DEV_ATOMIC_SUB(&dev_stats.nworkers, 1);
    }
}

static void
snd_release(struct dev_vdev *dev)
{
    struct snd_dev *d = (struct snd_dev *)dev;

    if (d->dir_fp != NULL)
        (void)DK(fdrop)(d->dir_fp, dev_curthread());
    if (d->lock != NULL)
        lkl_host_hlock_free(d->lock);
    dev_free(d->jobs);
    dev_free(d->evq);
    dev_free(d->stage);
    dev_free(d);
}

static const struct dev_vdev_ops snd_vdev_ops = {
    .check_features = snd_check_features,
    .enqueue = snd_enqueue,
    .shutdown = snd_shutdown,
};

static int
snd_wait_open(struct snd_dev *d)
{
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("snd.open_wait"));

    for (;;) {
        u32 seen = __atomic_load_n(&d->done, __ATOMIC_SEQ_CST);
        int reached;

        lkl_host_hlock_lock(d->lock);
        reached = d->open_req == 3;
        lkl_host_hlock_unlock(d->lock);
        if (reached) {
            lkl_mw_found(&mw, &d->done);
            return 0;
        }
        (void)lkl_mw_wait_ms_teardown(&mw, &d->done, seen, 100);
    }
}

static int
cfg_ok(const struct lkl_snd_cfg *cfg)
{
    u32 i;

    if (cfg->size != sizeof(*cfg) || (cfg->flags & ~LKL_SND_F_REQUIRE_SERVER) != 0 || cfg->dirfd < 0 || cfg->reserved[0] != 0 || cfg->reserved[1] != 0)
        return 0;
    for (i = 0; i < sizeof(cfg->socket_name) && cfg->socket_name[i] != '\0'; i++)
        ;
    return i != 0 && i < sizeof(cfg->socket_name) && cfg->socket_name[0] != '/';
}

int
lkl_dev_snd_add(const struct lkl_snd_cfg *cfg, int *id_out)
{
    const struct lkl_kimports *ki = dev_ki;
    const struct lkl_kabi *k = dev_kabi;
    struct snd_dev *d;
    int err;
    u32 i;

    if (ki == NULL || cfg == NULL || !cfg_ok(cfg))
        return LKL_EINVAL;
    if (snd_dev0 != NULL)
        return LKL_EBUSY;
    if (ki->kq_op == NULL || ki->kern_socket == NULL || ki->kern_connectat == NULL || ki->kern_sendit == NULL || ki->soreceive == NULL || ki->kern_setsockopt == NULL ||
        ki->kern_close == NULL || ki->fget == NULL || ki->fdrop == NULL || ki->finstall == NULL || ki->nanouptime == NULL)
        return LKL_ENOSYS;
    if (k->sizeof_msghdr != 48 || k->sizeof_iovec != 16 || k->sizeof_uio > 160 || k->thread_td_retval == LKL_KABI_ABSENT || k->file_f_data == LKL_KABI_ABSENT ||
        k->uio_uio_iov == LKL_KABI_ABSENT || k->uio_uio_iovcnt == LKL_KABI_ABSENT || k->uio_uio_offset == LKL_KABI_ABSENT || k->uio_uio_resid == LKL_KABI_ABSENT ||
        k->uio_uio_segflg == LKL_KABI_ABSENT || k->uio_uio_rw == LKL_KABI_ABSENT || k->uio_uio_td == LKL_KABI_ABSENT || k->k_UIO_SYSSPACE == 0)
        return LKL_ENOSYS;
    dev_memset(&snd_st, 0, sizeof(snd_st));
    d = dev_alloc(sizeof(*d));
    if (d == NULL)
        return LKL_ENOMEM;
    d->cfg = *cfg;
    if (d->cfg.io_timeout_ms == 0)
        d->cfg.io_timeout_ms = SND_DEFAULT_IO_MS;
    d->dir_fd = -1;
    d->kq = -1;
    spa_init(&d->pa);
    spa_init(&d->zpa);
    d->state = SS_UNSET;
    d->evq_cap = SND_EVQ;
    d->jobs = dev_alloc(SND_JOBS * sizeof(struct snd_job));
    d->evq = dev_alloc(d->evq_cap * sizeof(struct snd_evt));
    d->stage = dev_alloc(SPA_DESC_LEN + SND_CHUNK);
    d->lock = lkl_host_hlock_alloc();
    if (d->jobs == NULL || d->evq == NULL || d->stage == NULL || d->lock == NULL) {
        err = LKL_ENOMEM;
        goto fail_unregistered;
    }
    for (i = 0; i < SND_JOBS; i++) {
        d->jobs[i].next = d->free_jobs;
        d->free_jobs = &d->jobs[i];
    }
    {
        lkl_u64 rights[4];

        (void)ki->cap_rights_init_(0, rights, 0ull);
        err = ki->fget(dev_curthread(), cfg->dirfd, rights, &d->dir_fp);
        if (err != 0) {
            d->dir_fp = NULL;
            goto fail_unregistered;
        }
    }
    d->config[4] = 1;                                   /* streams = 1 (jacks = 0, chmaps = 0) */
    d->dev.device_id = VSND_DEVICE_ID;
    d->dev.device_features = 0;
    d->dev.config_data = d->config;
    d->dev.config_len = sizeof(d->config);
    d->dev.ops = &snd_vdev_ops;
    d->dev.async = 1;
    d->dev.bufs_lazy = 1;
    d->dev.release = snd_release;
    err = dev_virtio_setup(&d->dev, SND_QUEUES, SND_QUEUE_NUM);
    if (err != 0)
        goto fail_unregistered;
    snd_dev0 = d;
    d->worker = dev_thread_create(snd_worker, d);
    if (d->worker == 0) {
        snd_dev0 = NULL;
        dev_virtio_cleanup(&d->dev);                    /* frees d */
        return LKL_ENOMEM;
    }
    d->worker_up = 1;
    SST_ADD(nthreads, 1);
    DEV_ATOMIC_ADD(&dev_stats.nworkers, 1);
    lkl_host_hlock_lock(d->lock);
    d->open_req = 1;
    lkl_host_hlock_unlock(d->lock);
    snd_kick(d);
    (void)snd_wait_open(d);
    err = d->open_err;
    if (err != 0) {
        snd_dev0 = NULL;
        dev_virtio_cleanup(&d->dev);                    /* shutdown joins the worker, which closes what it opened; release frees d */
        return err;
    }
    if (id_out != NULL)
        *id_out = (int)d->dev.mmio_id;
    return 0;
fail_unregistered:
    snd_release(&d->dev);
    return err;
}

void
dev_snd_fini(void)
{
    struct snd_dev *d = snd_dev0;

    if (d == NULL)
        return;
    snd_dev0 = NULL;
    dev_virtio_cleanup(&d->dev);                        /* shutdown (the worker closes every descriptor), then release frees d */
}

void
lkl_dev_snd_stats(struct lkl_snd_stats *out)
{
    const lkl_u64 *src = (const lkl_u64 *)&snd_st;
    lkl_u64 *dst = (lkl_u64 *)out;
    u32 i, n = (u32)(sizeof(*out) / sizeof(lkl_u64));

    if (out == NULL)
        return;
    /* every field is a naturally aligned 8-byte word or an aligned pair of 4-byte words updated with relaxed atomics: copy word by word */
    for (i = 0; i < n; i++)
        dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
}
