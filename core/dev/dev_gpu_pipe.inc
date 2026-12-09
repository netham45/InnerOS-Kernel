/*
 * dev_gpu_pipe.inc - the display-pipeline instrumentation of dev_gpu.c (included there; contracts and what is recorded: dev_gpu_pipe.h).  LKL_GPU_PIPE=1 only.
 *
 * Threads: every recording function runs on the lkl-gpu worker except gpu_pipe_enq (the LKL CPU-lease holder, a stamp in the job) and the readback executor's two stamps (relaxed stores into pl.rb0 / pl.rb1).
 * Histogram and counter words are updated with relaxed atomics, so lkl_dev_gpu_pipe_dump() (the profile sampler thread) reads them without a lock; a window may be off by the one sample that lands during
 * the copy.  Nothing here allocates or prints on the worker.
 */
#if LKL_TARGET_GPU_PIPE

struct gpipe gpu_pipe;
static struct gpipe pp_snap, pp_prev;
static lkl_u64 pp_prev_ms;
static lkl_u32 pp_prev_ring;

static void gpc_reset(void);

#define PPR(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define PPADD(x, v) ((void)__atomic_add_fetch(&(x), (v), __ATOMIC_RELAXED))

static lkl_u32
pp_idx(lkl_u64 ns)
{
    lkl_u64 u = ns >> 10;
    lkl_u32 m, sub, i;

    if (u == 0)
        return 0;
    m = 63u - (lkl_u32)__builtin_clzll(u);
    sub = m >= 2 ? (lkl_u32)(u >> (m - 2)) & 3u : (lkl_u32)(u << (2 - m)) & 3u;
    i = 1u + m * 4u + sub;
    return i < GPP_NB ? i : GPP_NB - 1u;
}

/* The upper bound (ns) of the values in bucket i. */
static lkl_u64
pp_ub(lkl_u32 i)
{
    lkl_u32 m, sub;

    if (i == 0)
        return 1024;
    i--;
    m = i / 4u;
    sub = i % 4u;
    if (m < 2)
        return ((lkl_u64)(m == 0 ? 2u : (sub == 0 ? 3u : 4u))) << 10;
    return ((lkl_u64)(4u + sub + 1u) << (m - 2)) << 10;
}

static void
pp_h_add(struct gpipe_h *h, lkl_u64 ns)
{
    lkl_u64 m;

    PPADD(h->n, 1);
    PPADD(h->sum, ns);
    PPADD(h->b[pp_idx(ns)], 1);
    m = PPR(h->max);
    while (ns > m && !__atomic_compare_exchange_n(&h->max, &m, ns, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}

static void
pp_l_add(struct gpipe_l *h, lkl_u64 v)
{
    lkl_u64 m;

    PPADD(h->n, 1);
    PPADD(h->sum, v);
    PPADD(h->c[v < GPP_LIN - 1u ? v : GPP_LIN - 1u], 1);
    m = PPR(h->max);
    while (v > m && !__atomic_compare_exchange_n(&h->max, &m, v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}

/* a >= b ? a - b : 0 */
static lkl_u64
pp_sub(lkl_u64 a, lkl_u64 b)
{
    return a > b ? a - b : 0;
}

lkl_u64
gpu_pipe_h_pct_us(const struct gpipe_h *h, unsigned pct)
{
    lkl_u64 need, seen = 0;
    lkl_u32 i;

    if (h->n == 0)
        return 0;
    need = (h->n * pct + 99u) / 100u;
    for (i = 0; i < GPP_NB; i++) {
        seen += h->b[i];
        if (seen >= need)
            return pp_ub(i) / 1000u;
    }
    return pp_ub(GPP_NB - 1u) / 1000u;
}

lkl_u64
gpu_pipe_h_avg_us(const struct gpipe_h *h)
{
    return h->n != 0 ? h->sum / h->n / 1000u : 0;
}

/* ---- the frame in the pipeline (worker only; rb0 / rb1 are written by the readback executor) ----------------------------------------------------------------------------------------------------- */

static struct {
    lkl_u32 id, route, arr, blk, live, presented, next_id, done_id, pending_blk;
    lkl_u64 first_enq, first_take, first_park, launch, rb0, rb1, pick, cp, pr0, pr1, prev_done, prev_pr1, done_ns;
    const struct gpu_job *head;
} pl;

void
gpu_pipe_reset(void)
{
    dev_memset(&gpu_pipe, 0, sizeof(gpu_pipe));
    dev_memset(&pp_prev, 0, sizeof(pp_prev));
    pp_prev_ms = 0;
    pp_prev_ring = 0;
    dev_memset(&pl, 0, sizeof(pl));
    gpc_reset();
}

/* The statistics start over; the contexts keep their identity and the frame in the pipeline is left alone (a measurement that begins while the device runs: every word is cleared with a relaxed store, the worker
 * keeps adding). */
void
gpu_pipe_clear(void)
{
    lkl_u32 *w = (lkl_u32 *)(void *)&gpu_pipe, i;
    lkl_u32 n = (lkl_u32)(sizeof(gpu_pipe) / sizeof(lkl_u32)), c0 = (lkl_u32)__builtin_offsetof(struct gpipe, ctx), c1 = c0 + (lkl_u32)sizeof(gpu_pipe.ctx);

    for (i = 0; i < n; i++) {
        lkl_u32 off = i * (lkl_u32)sizeof(lkl_u32);

        if (off >= c0 && off < c1) {                            /* a context row: only its statistics, not its identity (used, id, name) */
            if ((off - c0) % (lkl_u32)sizeof(struct gpipe_ctx) < __builtin_offsetof(struct gpipe_ctx, submits))
                continue;
        }
        __atomic_store_n(&w[i], 0, __ATOMIC_RELAXED);
    }
    pp_prev_ms = 0;
    pp_prev_ring = 0;
    dev_memset(&pp_prev, 0, sizeof(pp_prev));
}


static lkl_u32
pp_tidx(lkl_u32 type)
{
    if (type >= 0x100u && type < 0x110u)
        return type - 0x100u;
    if (type >= 0x200u && type < 0x210u)
        return 16u + (type - 0x200u);
    if (type == 0x300u || type == 0x301u)
        return 32u + (type - 0x300u);
    return 34u;
}

#include "dev_gpu_cmd_prof.inc"

static lkl_u32
pp_ctx_row(struct gpu_dev *g, lkl_u32 id)
{
    lkl_u32 s;

    for (s = 0; s < GPU_CTX_TABLE; s++)
        if (g->ctx[s].state != GC_FREE && g->ctx[s].id == id)
            return s < GPP_CTX ? s : GPP_CTX - 1u;
    return GPP_CTX - 1u;
}

void
gpu_pipe_enq(struct gpu_job *j)
{
    j->pp_enq_tsc = GPIPE_TSC();
    j->pp_enq = gpu_now_ns();
    j->pp_take = j->pp_park = 0;
    j->pp_fid = 0;
}

void
gpu_pipe_take_stamp(struct gpu_job *j)
{
    j->pp_take = gpu_now_ns();
}

/* After the header is parsed: the queue wait by command type (and of a flush / a context's submit). */
void
gpu_pipe_take(struct gpu_dev *g, struct gpu_job *j)
{
    lkl_u64 q = pp_sub(j->pp_take, j->pp_enq);

    pp_h_add(&gpu_pipe.cmd[pp_tidx(j->hdr.type)].q, q);
    if (j->hdr.type == VGPU_CMD_RESOURCE_FLUSH)
        pp_h_add(&gpu_pipe.st[GPS_FL_QUEUE], q);
    else if (j->hdr.type == VGPU_CMD_SUBMIT_3D)
        pp_h_add(&gpu_pipe.ctx[pp_ctx_row(g, j->hdr.ctx_id)].q, q);
}

void
gpu_pipe_pop(struct gpu_dev *g)
{
    const struct gpu_job *p;
    lkl_u32 n = 1;

    lkl_host_hlock_lock(g->lock);
    for (p = g->in_head; p != NULL && n < 4096u; p = p->next)
        n++;
    lkl_host_hlock_unlock(g->lock);
    pp_l_add(&gpu_pipe.inq, n);
}

void
gpu_pipe_occ(struct gpu_dev *g, unsigned type, unsigned ctx_id, unsigned long long t0_ns)
{
    lkl_u64 occ = pp_sub(gpu_now_ns(), t0_ns), m;

    pp_h_add(&gpu_pipe.cmd[pp_tidx(type)].occ, occ);
    if (type == VGPU_CMD_SUBMIT_3D)
        pp_h_add(&gpu_pipe.ctx[pp_ctx_row(g, ctx_id)].work, occ);
    m = PPR(gpu_pipe.occ_max_ns);
    if (occ > m) {
        gpu_pipe.occ_max_ns = occ;
        gpu_pipe.occ_max_type = type;
        gpu_pipe.occ_max_ctx = ctx_id;
    }
}

void
gpu_pipe_busy(unsigned what, unsigned long long ns)
{
    PPADD(gpu_pipe.busy_ns[what], ns);
    if (what == GPW_JOB)
        PPADD(gpu_pipe.n_job, 1);
    else if (what == GPW_EVENT)
        PPADD(gpu_pipe.n_ev, 1);
}

void
gpu_pipe_idle(unsigned long long ns)
{
    PPADD(gpu_pipe.idle_ns, ns);
}

/* The request is answered (job_finish): enqueue -> answered by command type, a flush's total, the answer lag behind the compositor's done, a fenced submit's fence latency per context. */
void
gpu_pipe_job_done(struct gpu_dev *g, struct gpu_job *j)
{
    lkl_u64 now = gpu_now_ns(), tot;

    if (j->pp_enq == 0)
        return;
    tot = pp_sub(now, j->pp_enq);
    pp_h_add(&gpu_pipe.cmd[pp_tidx(j->hdr.type)].tot, tot);
    if (j->hdr.type == VGPU_CMD_RESOURCE_FLUSH) {
        pp_h_add(&gpu_pipe.st[GPS_FL_TOTAL], tot);
        if (j->pp_fid != 0 && j->pp_fid == pl.done_id && pp_sub(now, pl.done_ns) < 1000000000ull)
            pp_h_add(&gpu_pipe.st[GPS_ANSWER], pp_sub(now, pl.done_ns));
    } else if (j->hdr.type == VGPU_CMD_SUBMIT_3D && (j->hdr.flags & VGPU_FLAG_FENCE) != 0) {
        pp_h_add(&gpu_pipe.ctx[pp_ctx_row(g, j->hdr.ctx_id)].fence, tot);
    }
}

void
gpu_pipe_flush_park(struct gpu_dev *g, struct gpu_job *j)
{
    (void)g;
    j->pp_park = gpu_now_ns();
    j->pp_fid = 0;
    PPADD(gpu_pipe.flushes, 1);
}

void
gpu_pipe_block(unsigned mask)
{
    lkl_u32 b;

    for (b = 0; b < 5u; b++)
        if ((mask >> b & 1u) != 0)
            PPADD(gpu_pipe.blk[b], 1);
    pl.pending_blk |= mask;
}

/* The pump passed its gates for the flushes in sc->wait_*: they become one frame.  route = GPR_*; id = the zero-copy wire sequence, or 0 = a local count.  A repeated call for the same flush batch (a retry
 * after the compositor still held the image, or a fallback of the readback) keeps the frame's id. */
void
gpu_pipe_launch(struct gpu_dev *g, unsigned route, unsigned id)
{
    struct gpu_job *j = g->sc.wait_head, *p;
    lkl_u32 n = 0;

    if (pl.live && pl.head == j && !pl.presented && id == 0)
        id = pl.id;
    if (id == 0)
        id = ++pl.next_id;
    pl.live = 1;
    pl.presented = 0;
    pl.id = id;
    pl.route = route;
    pl.head = j;
    for (p = j; p != NULL; p = p->snext) {
        n++;
        p->pp_fid = id;
    }
    pl.arr = n;
    pl.first_enq = j != NULL ? j->pp_enq : 0;
    pl.first_take = j != NULL ? j->pp_take : 0;
    pl.first_park = j != NULL ? j->pp_park : 0;
    pl.launch = gpu_now_ns();
    pl.blk = pl.pending_blk;
    pl.pending_blk = 0;
    __atomic_store_n(&pl.rb0, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&pl.rb1, 0, __ATOMIC_RELAXED);
    pl.pick = pl.cp = pl.pr0 = pl.pr1 = 0;
}

void
gpu_pipe_ev(unsigned ev)
{
    lkl_u64 now = gpu_now_ns();

    switch (ev) {
    case GPE_RB_BEGIN:                              /* the readback executor's thread */
        __atomic_store_n(&pl.rb0, now, __ATOMIC_RELAXED);
        break;
    case GPE_RB_END:
        __atomic_store_n(&pl.rb1, now, __ATOMIC_RELAXED);
        break;
    case GPE_PICK:
        pl.pick = now;
        break;
    case GPE_COPY_DONE:
        pl.cp = now;
        break;
    case GPE_PR0:
        pl.pr0 = now;
        break;
    default:
        break;
    }
}

void
gpu_pipe_presented(void)
{
    if (pl.live)
        pl.pr1 = gpu_now_ns();
    pl.presented = pl.live;
}

void
gpu_pipe_note(unsigned what)
{
    if (what == GPN_DROPPED) {
        if (!pl.live)
            return;
        pl.live = 0;
        pl.presented = 0;
    }
    PPADD(gpu_pipe.notes[what], 1);
}

/* The compositor's done (or the frame-callback timeout): the frame is complete; every stage is recorded now. */
void
gpu_pipe_done(struct gpu_dev *g)
{
    lkl_u64 now = gpu_now_ns(), rb0, rb1, flip, e2e, gap, iv, gate;
    struct gpipe_frec *fr;
    lkl_u32 gi, r;

    (void)g;
    if (!pl.live || !pl.presented)
        return;
    rb0 = __atomic_load_n(&pl.rb0, __ATOMIC_RELAXED);
    rb1 = __atomic_load_n(&pl.rb1, __ATOMIC_RELAXED);
    r = pl.route < GPR_N ? pl.route : 0;
    gate = pp_sub(pl.launch, pl.first_park);
    pp_h_add(&gpu_pipe.st[GPS_HOLD], pp_sub(pl.first_park, pl.first_take));
    gi = (pl.blk & GPB_WRIT) != 0 ? GPS_GATE_WRIT : (pl.blk & GPB_IMG) != 0 ? GPS_GATE_IMG : (pl.blk & GPB_INFL) != 0 ? GPS_GATE_INFL :
         (pl.blk & GPB_RB) != 0 ? GPS_GATE_RB : (pl.blk & GPB_NOBUF) != 0 ? GPS_GATE_NOBUF : GPS_GATE0;
    pp_h_add(&gpu_pipe.st[gi], gate);
    if (rb0 != 0)
        pp_h_add(&gpu_pipe.st[GPS_WAKE], pp_sub(rb0, pl.launch));
    if (rb0 != 0 && rb1 != 0)
        pp_h_add(&gpu_pipe.st[GPS_RB], pp_sub(rb1, rb0));
    if (pl.pick != 0 && rb1 != 0)
        pp_h_add(&gpu_pipe.st[GPS_PICK], pp_sub(pl.pick, rb1));
    if (pl.cp != 0)
        pp_h_add(&gpu_pipe.st[GPS_COPY], pp_sub(pl.cp, pl.pick != 0 ? pl.pick : pl.launch));
    pp_h_add(&gpu_pipe.st[GPS_PRESENT], pp_sub(pl.pr1, pl.pr0 != 0 ? pl.pr0 : pl.launch));
    flip = pp_sub(now, pl.pr1);
    pp_h_add(&gpu_pipe.flip[r], flip);
    e2e = pp_sub(now, pl.first_enq);
    pp_h_add(&gpu_pipe.e2e[r], e2e);
    iv = pl.prev_pr1 != 0 ? pp_sub(pl.pr1, pl.prev_pr1) : 0;
    if (iv != 0)
        pp_h_add(&gpu_pipe.st[GPS_IV], iv);
    gap = pl.prev_done != 0 && pl.first_enq > pl.prev_done ? pl.first_enq - pl.prev_done : 0;
    if (gap != 0)
        pp_h_add(&gpu_pipe.st[GPS_GUEST], gap);
    pp_l_add(&gpu_pipe.arr, pl.arr);
    PPADD(gpu_pipe.frames[r], 1);
    fr = &gpu_pipe.ring[PPR(gpu_pipe.ring_n) % GPP_RING];
    fr->id = pl.id;
    fr->route = r;
    fr->arr = pl.arr;
    fr->blk = pl.blk;
    fr->t_done_ns = now;
    fr->gate = (lkl_u32)(gate / 1000u);
    fr->wake = rb0 != 0 ? (lkl_u32)(pp_sub(rb0, pl.launch) / 1000u) : 0;
    fr->rb = rb0 != 0 && rb1 != 0 ? (lkl_u32)(pp_sub(rb1, rb0) / 1000u) : 0;
    fr->pick = pl.pick != 0 && rb1 != 0 ? (lkl_u32)(pp_sub(pl.pick, rb1) / 1000u) : 0;
    fr->cp = pl.cp != 0 ? (lkl_u32)(pp_sub(pl.cp, pl.pick != 0 ? pl.pick : pl.launch) / 1000u) : 0;
    fr->pr = (lkl_u32)(pp_sub(pl.pr1, pl.pr0 != 0 ? pl.pr0 : pl.launch) / 1000u);
    fr->flip = (lkl_u32)(flip / 1000u);
    fr->ans = 0;
    fr->e2e = (lkl_u32)(e2e / 1000u);
    fr->gap = (lkl_u32)(gap / 1000u);
    fr->iv = (lkl_u32)(iv / 1000u);
    __atomic_store_n(&gpu_pipe.ring_n, gpu_pipe.ring_n + 1u, __ATOMIC_RELEASE);
    pl.done_ns = now;
    pl.done_id = pl.id;
    pl.prev_done = now;
    pl.prev_pr1 = pl.pr1;
    pl.live = 0;
    pl.presented = 0;
}

void
gpu_pipe_ctx_create(struct gpu_dev *g, unsigned slot, unsigned id, const char *name)
{
    struct gpipe_ctx *c = &gpu_pipe.ctx[slot < GPP_CTX ? slot : GPP_CTX - 1u];
    lkl_u32 i;

    (void)g;
    dev_memset(c, 0, sizeof(*c));
    c->used = 1;
    c->id = id;
    for (i = 0; i + 1u < sizeof(c->name) && name[i] != '\0'; i++)
        c->name[i] = name[i] >= 0x20 && name[i] < 0x7f ? name[i] : '?';
}

void
gpu_pipe_submit(struct gpu_dev *g, struct gpu_ctx *c, unsigned njobs, unsigned bytes)
{
    lkl_u32 s = (lkl_u32)(c - g->ctx);
    struct gpipe_ctx *row = &gpu_pipe.ctx[s < GPP_CTX ? s : GPP_CTX - 1u];

    PPADD(row->submits, njobs);
    PPADD(row->bytes, bytes);
}

/* The status of the context's pending stream arrived (or the stream completed otherwise). */
void
gpu_pipe_status(struct gpu_dev *g, struct gpu_ctx *c)
{
    lkl_u32 s = (lkl_u32)(c - g->ctx);

    if (c->vs.pp_sent != 0) {
        pp_h_add(&gpu_pipe.ctx[s < GPP_CTX ? s : GPP_CTX - 1u].status, pp_sub(gpu_now_ns(), c->vs.pp_sent));
        c->vs.pp_sent = 0;
    }
}

void
gpu_pipe_cursor_sent(struct gpu_job *j)
{
    if (j->pp_enq != 0)
        pp_h_add(&gpu_pipe.st[GPS_CUR_SEND], pp_sub(gpu_now_ns(), j->pp_enq));
}

/* ---- the periodic dump (the profile sampler thread) ------------------------------------------------------------------------------------------------------------------------------------------------ */

static const char *const pp_st_name[GPS_N] = {
    "fl_queue", "fl_total", "hold", "gate_free", "gate_rb", "gate_infl", "gate_writ", "gate_nobuf", "gate_img", "rb_wake", "rb_xfer", "rb_pick", "copy", "present", "answer", "frame_iv", "guest_gap", "cur_send"
};
static const char *const pp_route_name[GPR_N] = { "none", "copy2d", "blob", "rb3d", "zc3d", "zcdumb", "zcblob" };

/* d = c - p (a counter that went backwards means the state was reset: take c) */
static void
pp_h_delta(struct gpipe_h *d, const struct gpipe_h *c, const struct gpipe_h *p)
{
    lkl_u32 i;

    if (c->n < p->n) {
        dev_memcpy(d, c, sizeof(*d));
        return;
    }
    d->n = c->n - p->n;
    d->sum = c->sum - p->sum;
    d->max = c->max;
    for (i = 0; i < GPP_NB; i++)
        d->b[i] = c->b[i] >= p->b[i] ? c->b[i] - p->b[i] : c->b[i];
}

static lkl_u64
pp_top_us(const struct gpipe_h *d)
{
    lkl_u32 i;

    for (i = GPP_NB; i-- > 0;)
        if (d->b[i] != 0)
            return pp_ub(i) / 1000u;
    return 0;
}

static void
pp_cat(char *dst, lkl_u32 n, const char *a, const char *b)
{
    lkl_u32 k = 0;

    while (*a != '\0' && k + 1u < n)
        dst[k++] = *a++;
    while (*b != '\0' && k + 1u < n)
        dst[k++] = *b++;
    dst[k] = '\0';
}

static void
pp_line(const char *name, const struct gpipe_h *c, const struct gpipe_h *p)
{
    struct gpipe_h d;

    pp_h_delta(&d, c, p);
    if (d.n == 0)
        return;
    lkl_printf("ps5: gpipe %s n=%llu avg_us=%llu p50<=%llu p99<=%llu top<=%llu\n", name, (unsigned long long)d.n, (unsigned long long)gpu_pipe_h_avg_us(&d),
               (unsigned long long)gpu_pipe_h_pct_us(&d, 50), (unsigned long long)gpu_pipe_h_pct_us(&d, 99), (unsigned long long)pp_top_us(&d));
}

void
lkl_dev_gpu_pipe_dump(lkl_u64 tsc_khz)
{
    struct gpipe *c = &pp_snap, *p = &pp_prev;
    lkl_u64 now_ms = gpu_now_ms(), win, busy = 0, d[GPW_N], di, dn, dj, de, fr[GPR_N], tot_fr = 0;
    lkl_u32 i, t, from, ring_now;
    char nm[40];

    dev_memcpy(c, &gpu_pipe, sizeof(*c));
    gpc_dump(tsc_khz);
    win = pp_prev_ms != 0 ? now_ms - pp_prev_ms : 0;
    for (i = 0; i < GPW_N; i++) {
        d[i] = c->busy_ns[i] >= p->busy_ns[i] ? c->busy_ns[i] - p->busy_ns[i] : c->busy_ns[i];
        busy += d[i];
    }
    di = c->idle_ns >= p->idle_ns ? c->idle_ns - p->idle_ns : c->idle_ns;
    dj = c->n_job >= p->n_job ? c->n_job - p->n_job : c->n_job;
    de = c->n_ev >= p->n_ev ? c->n_ev - p->n_ev : c->n_ev;
    for (i = 0; i < GPR_N; i++) {
        fr[i] = c->frames[i] >= p->frames[i] ? c->frames[i] - p->frames[i] : c->frames[i];
        tot_fr += fr[i];
    }
    dn = c->flushes >= p->flushes ? c->flushes - p->flushes : c->flushes;
    if (tot_fr == 0 && dn == 0 && dj == 0 && de == 0) {
        pp_prev_ms = now_ms;
        dev_memcpy(p, c, sizeof(*p));
        return;
    }
    {
        lkl_u64 wns = win * 1000000ull, wk = wns != 0 ? wns : 1;
        struct gpipe_l il;
        lkl_u32 k;

        il.n = c->inq.n >= p->inq.n ? c->inq.n - p->inq.n : c->inq.n;
        il.sum = c->inq.sum >= p->inq.sum ? c->inq.sum - p->inq.sum : c->inq.sum;
        for (k = 0; k < GPP_LIN; k++)
            il.c[k] = c->inq.c[k] >= p->inq.c[k] ? c->inq.c[k] - p->inq.c[k] : c->inq.c[k];
        lkl_printf("ps5: gpipe win ms=%llu frames=%llu flushes=%llu worker busy=%llu%% job=%llu%% ev=%llu%% rb=%llu%% tick=%llu%% idle=%llu%% jobs=%llu events=%llu inq_avg_x10=%llu inq_max=%llu\n",
                   (unsigned long long)win, (unsigned long long)tot_fr, (unsigned long long)dn, (unsigned long long)(busy * 100 / wk), (unsigned long long)(d[GPW_JOB] * 100 / wk),
                   (unsigned long long)(d[GPW_EVENT] * 100 / wk), (unsigned long long)(d[GPW_RB] * 100 / wk), (unsigned long long)(d[GPW_TICK] * 100 / wk), (unsigned long long)(di * 100 / wk),
                   (unsigned long long)dj, (unsigned long long)de, (unsigned long long)(il.n != 0 ? il.sum * 10 / il.n : 0), (unsigned long long)c->inq.max);
        lkl_printf("ps5: gpipe frames copy2d=%llu blob=%llu rb3d=%llu zc3d=%llu zcdumb=%llu zcblob=%llu merged_x100=%llu\n",
                   (unsigned long long)fr[GPR_COPY2D], (unsigned long long)fr[GPR_BLOB],
                   (unsigned long long)fr[GPR_RB3D], (unsigned long long)fr[GPR_ZC3D],
                   (unsigned long long)fr[GPR_ZCDUMB], (unsigned long long)fr[GPR_ZCBLOB],
                   (unsigned long long)(c->arr.n > p->arr.n && c->arr.sum >= p->arr.sum ? (c->arr.sum - p->arr.sum) * 100 / (c->arr.n - p->arr.n) : 0));
        lkl_printf("ps5: gpipe pump refused rb=%llu infl=%llu writ=%llu nobuf=%llu img=%llu | frame_timeout=%llu zc_timeout=%llu rb_fail=%llu dropped=%llu\n",
                   (unsigned long long)(c->blk[0] - p->blk[0]), (unsigned long long)(c->blk[1] - p->blk[1]), (unsigned long long)(c->blk[2] - p->blk[2]), (unsigned long long)(c->blk[3] - p->blk[3]),
                   (unsigned long long)(c->blk[4] - p->blk[4]), (unsigned long long)(c->notes[GPN_FRAME_TIMEOUT] - p->notes[GPN_FRAME_TIMEOUT]),
                   (unsigned long long)(c->notes[GPN_ZC_TIMEOUT] - p->notes[GPN_ZC_TIMEOUT]), (unsigned long long)(c->notes[GPN_RB_FAIL] - p->notes[GPN_RB_FAIL]),
                   (unsigned long long)(c->notes[GPN_DROPPED] - p->notes[GPN_DROPPED]));
        lkl_printf("ps5: gpipe worker longest_occupancy_us=%llu type=0x%x ctx=%u (since boot)\n", (unsigned long long)(c->occ_max_ns / 1000u), c->occ_max_type, c->occ_max_ctx);
    }
    for (i = 0; i < GPS_N; i++)
        pp_line(pp_st_name[i], &c->st[i], &p->st[i]);
    for (i = 1; i < GPR_N; i++) {
        pp_cat(nm, sizeof(nm), "flip_", pp_route_name[i]);
        pp_line(nm, &c->flip[i], &p->flip[i]);
        pp_cat(nm, sizeof(nm), "e2e_", pp_route_name[i]);
        pp_line(nm, &c->e2e[i], &p->e2e[i]);
    }
    for (t = 0; t < GPT_N; t++) {
        struct gpipe_h dq, dc, dt;

        pp_h_delta(&dq, &c->cmd[t].q, &p->cmd[t].q);
        pp_h_delta(&dc, &c->cmd[t].occ, &p->cmd[t].occ);
        pp_h_delta(&dt, &c->cmd[t].tot, &p->cmd[t].tot);
        if (dt.n == 0 && dc.n == 0)
            continue;
        lkl_printf("ps5: gpipe cmd type=0x%x n=%llu q_avg=%llu/p99<=%llu occ_avg=%llu/p99<=%llu/top<=%llu tot_avg=%llu/p99<=%llu us\n", t < 16u ? 0x100u + t : t < 32u ? 0x200u + (t - 16u) : t < 34u ? 0x300u + (t - 32u) : 0u, (unsigned long long)(dt.n != 0 ? dt.n : dc.n), (unsigned long long)gpu_pipe_h_avg_us(&dq),
                   (unsigned long long)gpu_pipe_h_pct_us(&dq, 99), (unsigned long long)gpu_pipe_h_avg_us(&dc), (unsigned long long)gpu_pipe_h_pct_us(&dc, 99), (unsigned long long)pp_top_us(&dc),
                   (unsigned long long)gpu_pipe_h_avg_us(&dt), (unsigned long long)gpu_pipe_h_pct_us(&dt, 99));
    }
    for (i = 0; i < GPP_CTX; i++) {
        struct gpipe_h dq, dw, ds, df;
        lkl_u64 sub = c->ctx[i].submits >= p->ctx[i].submits && c->ctx[i].id == p->ctx[i].id ? c->ctx[i].submits - p->ctx[i].submits : c->ctx[i].submits;
        lkl_u64 byt = c->ctx[i].bytes >= p->ctx[i].bytes && c->ctx[i].id == p->ctx[i].id ? c->ctx[i].bytes - p->ctx[i].bytes : c->ctx[i].bytes;

        if (!c->ctx[i].used)
            continue;
        pp_h_delta(&dq, &c->ctx[i].q, &p->ctx[i].q);
        pp_h_delta(&dw, &c->ctx[i].work, &p->ctx[i].work);
        pp_h_delta(&ds, &c->ctx[i].status, &p->ctx[i].status);
        pp_h_delta(&df, &c->ctx[i].fence, &p->ctx[i].fence);
        if (sub == 0 && df.n == 0)
            continue;
        lkl_printf("ps5: gpipe ctx slot=%u id=%u name=%s submits=%llu kb=%llu q_avg=%llu work_avg=%llu status_avg=%llu/p99<=%llu fence_avg=%llu/p99<=%llu/top<=%llu us\n", i, c->ctx[i].id, c->ctx[i].name,
                   (unsigned long long)sub, (unsigned long long)(byt >> 10), (unsigned long long)gpu_pipe_h_avg_us(&dq), (unsigned long long)gpu_pipe_h_avg_us(&dw), (unsigned long long)gpu_pipe_h_avg_us(&ds),
                   (unsigned long long)gpu_pipe_h_pct_us(&ds, 99), (unsigned long long)gpu_pipe_h_avg_us(&df), (unsigned long long)gpu_pipe_h_pct_us(&df, 99), (unsigned long long)pp_top_us(&df));
    }
    /* the newest frames since the last dump (bounded), with the frame id and the absolute time of the done in us of the host clock */
    ring_now = c->ring_n;
    from = ring_now - pp_prev_ring > 12u ? ring_now - 12u : pp_prev_ring;
    for (i = from; i != ring_now; i++) {
        const struct gpipe_frec *f = &c->ring[i % GPP_RING];

        lkl_printf("ps5: gpipe f id=%u r=%u arr=%u blk=%x t_done_us=%llu gate=%u wake=%u rb=%u pick=%u cp=%u pr=%u flip=%u e2e=%u gap=%u iv=%u\n", f->id, f->route, f->arr, f->blk,
                   (unsigned long long)(f->t_done_ns / 1000u), f->gate, f->wake, f->rb, f->pick, f->cp, f->pr, f->flip, f->e2e, f->gap, f->iv);
    }
    pp_prev_ring = ring_now;
    pp_prev_ms = now_ms;
    dev_memcpy(p, c, sizeof(*p));
}

#endif /* LKL_TARGET_GPU_PIPE */
