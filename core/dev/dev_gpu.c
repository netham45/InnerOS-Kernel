/*
 * dev_gpu.c - the virtio-gpu device: request parsing, the translation to vtest, contexts, fences, blobs, the lkl-gpu worker and the doorbell pump.  The contracts are in
 * dev_gpu.h (read it first), the vtest client in dev_gpu_vtest.c.
 *
 * Threading: the LKL CPU-lease holder (guest QUEUE_NOTIFY -> dev_virtio.c process_one -> gpu_enqueue) only appends to the inbox and wakes the worker.  The worker
 * (lkl-gpu) owns every context, resource, descriptor and window slot; the pump (lkl-gpu-bell) only turns kq events into entries of the event queue.  Nothing here prints.
 */
#include "dev_gpu.h"
#include "window.h"
#include "lkl_mw.h"
#include "lkl_ft.h"
#include "lkl_exit_trace.h"
#if LKL_TARGET_RAM_DONATION
#include "pgown.h"
#endif

extern void ps5_exit_trace_step(unsigned step, int detail) __attribute__((weak));
#define GPU_EXIT_TRACE(step, detail) do { if (ps5_exit_trace_step != NULL) ps5_exit_trace_step((step), (detail)); } while (0)

#define KB (dev_kabi)

static struct gpu_dev *gpu_dev0;
struct lkl_gpu_stats gpu_st;
struct gpu_ss_counters gpu_ss;
struct gpu_as_counters gpu_as;
extern int lkl_printf(const char *fmt, ...);

/* GP1: live gauges, peaks and ages of the GPU region, the `gpu live` line (lkl_dev_gpu_line).  Counts that move at a few sites carry their peak (one relaxed CAS at the increment);
 * ages and list lengths need the worker's data, so the worker samples them (gpu_gauge_sample) at least every GPU_GAUGE_MS and the line reports the age of that sample (smp_ms): a stuck worker shows as a growing smp_ms.
 * Reset with gpu_st by the next lkl_dev_gpu_add. */
struct gpu_gauge {
    u32 pk_ctx, pk_blobs, pk_imports, pk_fences, pk_res;    /* peaks (high-water since device add) */
    u64 pk_bytes;
    u32 res_used, vt_conns;                                  /* worker sample: GPU_RES_MAX - res_nfree; live vtest connections */
    u64 oldest_fence_ms, vt_oldest_ms, sampled_ms;           /* worker sample: age of the oldest pending ring fence / of the oldest live vtest connection / when this was taken */
    u32 trace_supp;                                          /* K3: ring lines the trace budget refused (all classes) */
    u32 started;                                             /* a device was added since boot */
    u64 region_bytes;                                        /* host-visible region size (worker sample) */
};
static struct gpu_gauge gpu_gx;
#define GPU_GAUGE_MS 1000u

static void
gpu_pk32(u32 *p, u32 v)
{
    u32 o = __atomic_load_n(p, __ATOMIC_RELAXED);

    while (v > o && !__atomic_compare_exchange_n(p, &o, v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}

static void
gpu_pk64(u64 *p, u64 v)
{
    u64 o = __atomic_load_n(p, __ATOMIC_RELAXED);

    while (v > o && !__atomic_compare_exchange_n(p, &o, v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}

#if LKL_TARGET_GPU_CTX_TRACE
/* K3: the ring-line budget is classed, so one noisy class cannot hide the rare one.  General lines (create, scanout bind, invalid stream ...) keep the old 512 per device start; the 15 s window lines have their own
 * budget (about 25 hours of 4 lines per window); ctx LOST / destroy / refuse / queue-full lines (the evidence of a death) are exempt in practice and only stop at a storm cap.  Every refused line is counted in
 * gpu_gx.trace_supp, printed on the `gpu live` line and on the fences window line. */
#define GPU_CTX_TRACE_LINES 512u
#define GPU_CTX_TRACE_WLINES 8192u
#define GPU_CTX_TRACE_XLINES 8192u
#define GPU_CTX_TRACE_WINDOW_MS 15000u
static int
gpu_trace_take(u32 *used, u32 cap)
{
    if (__atomic_load_n(used, __ATOMIC_RELAXED) >= cap) {
        __atomic_add_fetch(&gpu_gx.trace_supp, 1, __ATOMIC_RELAXED);
        return 0;
    }
    __atomic_add_fetch(used, 1, __ATOMIC_RELAXED);
    return 1;
}
#define GPU_CTX_LOG(g, ...) do { if (gpu_trace_take(&(g)->trace_lines, GPU_CTX_TRACE_LINES)) lkl_printf(__VA_ARGS__); } while (0)
#define GPU_CTX_LOGW(g, ...) do { if (gpu_trace_take(&(g)->trace_wlines, GPU_CTX_TRACE_WLINES)) lkl_printf(__VA_ARGS__); } while (0)
#define GPU_CTX_LOGX(g, ...) do { if (gpu_trace_take(&(g)->trace_xlines, GPU_CTX_TRACE_XLINES)) lkl_printf(__VA_ARGS__); } while (0)
#define GPU_CREATE_STAGE(why) (stage = #why)
/* A bounded, worker-owned error ledger: no printing on the successful request
 * path, and no per-command cost or storage in an ordinary core build. */
/* -DLKL_GPU_FENCE_TRACE=1 (default off; needs the context trace): a ring line per 15 s window with the last fence id the core answered and everything it still holds (see below). */
#ifndef LKL_GPU_FENCE_TRACE
#define LKL_GPU_FENCE_TRACE 0
#endif
#if LKL_GPU_FENCE_TRACE
/* The guest's fence ids as the core has answered them (the guest's /sys/kernel/debug/dri/0/virtio-gpu-irq-fence reads "last_signalled emitted": compare it with `last` below to tell a fence the core never
 * answered from one it answered whose completion the guest did not take). */
static u64 gpu_fresp_n, gpu_fresp_last;
static u32 gpu_fresp_ctx, gpu_fresp_ring;

/* Fence latency histogram (receive -> answered, every fenced request, per 15 s window): power-of-two buckets in microseconds, bucket b = [2^(b-1), 2^b) us (b = 0: under 1 us), plus the exact maximum and the
 * type / context of the request that had it.  The printed percentiles are the inclusive upper bound of the bucket that holds them.  Default off with the rest of the fence trace; one clock read per request and one
 * per answered fence, no allocation, no print on the request path. */
#define GPU_FL_BUCKETS 28u
static struct {
    u64 n, max_ns;
    u32 b[GPU_FL_BUCKETS];
    u32 max_type, max_ctx;
} gpu_fl;

void
gpu_fl_note(u64 ns, u32 type, u32 ctx)
{
    u64 us = ns / 1000u;
    u32 b = 0;

    while (us != 0 && b < GPU_FL_BUCKETS - 1u) {
        b++;
        us >>= 1;
    }
    gpu_fl.b[b]++;
    gpu_fl.n++;
    if (ns >= gpu_fl.max_ns) {
        gpu_fl.max_ns = ns;
        gpu_fl.max_type = type;
        gpu_fl.max_ctx = ctx;
    }
}

static u64
gpu_fl_pct(u32 pct)
{
    u64 want = (gpu_fl.n * pct + 99u) / 100u, seen = 0;
    u32 b;

    for (b = 0; b < GPU_FL_BUCKETS; b++) {
        seen += gpu_fl.b[b];
        if (seen >= want && seen != 0)
            return (((u64)1) << b) - 1u;
    }
    return 0;
}

void
gpu_fl_print_reset(struct gpu_dev *g)
{
    if (gpu_fl.n != 0)
        GPU_CTX_LOGW(g, "ps5: gpu fence latency n=%llu p50_us<=%llu p99_us<=%llu max_us=%llu max_type=0x%x max_ctx=%u\n", (unsigned long long)gpu_fl.n, (unsigned long long)gpu_fl_pct(50),
                    (unsigned long long)gpu_fl_pct(99), (unsigned long long)(gpu_fl.max_ns / 1000u), gpu_fl.max_type, gpu_fl.max_ctx);
    dev_memset(&gpu_fl, 0, sizeof(gpu_fl));
}
#endif

static void
gpu_trace_response(struct gpu_dev *g, const struct gpu_job *j, u32 type)
{
    u32 i;

#if LKL_GPU_FENCE_TRACE
    if (g->trace_window_ms == 0)
        g->trace_window_ms = gpu_now_ms();
    if (j->hdr.flags & VGPU_FLAG_FENCE) {
        gpu_fresp_n++;
        gpu_fresp_last = j->hdr.fence_id;
        gpu_fresp_ctx = j->hdr.ctx_id;
        gpu_fresp_ring = (j->hdr.flags & VGPU_FLAG_INFO_RING_IDX) ? j->hdr.ring_idx : 0;
        if (j->rx_ns != 0)
            gpu_fl_note(gpu_now_ns() - j->rx_ns, j->hdr.type, j->hdr.ctx_id);
    }
#endif
    if (type < 0x1200u)
        return;
    if (g->trace_window_ms == 0)
        g->trace_window_ms = gpu_now_ms();
    for (i = 0; i < 15; i++) {
        if (g->trace_errors[i].count == 0 || g->trace_errors[i].cmd == j->hdr.type) {
            g->trace_errors[i].cmd = j->hdr.type;
            g->trace_errors[i].count++;
            break;
        }
    }
    if (i == 15) {
        g->trace_errors[i].cmd = 0xffffffffu;
        g->trace_errors[i].count++;               /* bounded overflow bucket */
    }
    if (type == VGPU_RESP_ERR_INVALID_CONTEXT_ID) {
        for (i = 0; i < GPU_CTX_TABLE; i++)
            if (g->trace_invalid[i].count == 0 || g->trace_invalid[i].id == j->hdr.ctx_id) {
                u32 n = ++g->trace_invalid[i].count;

                g->trace_invalid[i].id = j->hdr.ctx_id;
                if (n == 1 || (n & 255u) == 0)
                    GPU_CTX_LOGW(g, "ps5: gpu ctx invalid id=%u cmd=0x%x first/count=%u\n",
                                j->hdr.ctx_id, j->hdr.type, n);
                break;
            }
    }
}

/* ctrlq outstanding = last_avail - used_idx: requests the core took and never completed.  The held-job counts say where they are (all zero = leaked). */
static void
gpu_trace_outstanding(struct gpu_dev *g, u32 outst, const struct dev_vq_peek *pk)
{
    struct gpu_job *hj;
    struct { u32 id, n; } dqc[4] = {{0, 0}, {0, 0}, {0, 0}, {0, 0}};
    struct { u32 id, n; } dqo = {0, 0};
    u32 dqf = 0;
    u32 dq = 0, inq = 0, stp = 0, ringp = 0, vsj = 0, ret = 0, retf = 0, retp = 0, anc = 0, tl0 = 0, scw = 0, orph = 0, ci, ri;

    for (ci = 0; ci < GPU_CTX_TABLE; ci++) {
        struct gpu_ctx *hc = &g->ctx[ci];

        if (hc->state != GC_LIVE)
            continue;
        {
            u32 qn = 0;

            for (hj = hc->dq_head; hj != NULL; hj = hj->next) {
                qn++;
                dqf += hj->hdr.ctx_id != hc->id;     /* parked in a queue that is not its own context's (ctx 0 = global commands: flushes, resource lifetime; or another context via the share rule) */
            }
            if (qn > dqo.n) {
                dqo.id = hc->id;
                dqo.n = qn;
            }
        }
        for (hj = hc->dq_head; hj != NULL; hj = hj->next) {
            u32 k;

            dq++;
            for (k = 0; k < 4 && dqc[k].n != 0 && dqc[k].id != hj->hdr.ctx_id; k++)
                ;
            if (k < 4) {                            /* the owners of the first four distinct ids; later ids are only in the total */
                dqc[k].id = hj->hdr.ctx_id;
                dqc[k].n++;
            }
        }
        stp += vt_fixed_active(&hc->c);
        vsj += hc->vs.job != NULL ? 1u + hc->vs.nmore : 0u;
        for (ri = 0; hc->rings != NULL && ri < hc->max_rings; ri++)
            for (hj = hc->rings[ri].head; hj != NULL; hj = hj->next)
                ringp++;
    }
    lkl_host_hlock_lock(g->lock);
    for (hj = g->in_head; hj != NULL; hj = hj->next)
        inq++;
    lkl_host_hlock_unlock(g->lock);
    for (hj = g->retire_head; hj != NULL; hj = hj->ret_next) {      /* retirements waiting for their proof (or held for good) and the jobs parked behind them */
        struct gpu_job *p;

        ret++;
        if (hj->ret_orphan) {
            orph++;
            continue;
        }
        retf += hj->ret_failed;
        for (p = hj->ret_head; p != NULL; p = p->next)
            retp++;
    }
    for (hj = g->anchor_head; hj != NULL; hj = hj->next)
        anc++;
    for (hj = g->sc.tl0_head; hj != NULL; hj = hj->tnext)
        tl0++;
    for (hj = g->sc.wait_head; hj != NULL; hj = hj->snext)
        scw++;
    for (hj = g->sc.infl_head; hj != NULL; hj = hj->snext)
        scw++;
    lkl_printf("ps5: gpu ctrlq outstanding=%u (avail=%u last_avail=%u used=%u) held: dq=%u status_pending=%u vs_jobs=%u ring_jobs=%u inbox=%u retire_pending=%u held_retirements=%u retire_parked=%u anchor_parked=%u tl0=%u sc=%u dq_by_ctx=%u:%u,%u:%u,%u:%u,%u:%u dq_foreign=%u longest_queue_owner=%u:%u retire_orphans=%u\n",
               outst, pk->avail_idx, pk->last_avail, pk->used_idx, dq, stp, vsj, ringp, inq, ret, retf, retp, anc, tl0, scw,
               dqc[0].id, dqc[0].n, dqc[1].id, dqc[1].n, dqc[2].id, dqc[2].n, dqc[3].id, dqc[3].n, dqf, dqo.id, dqo.n, orph);
}

static void
gpu_trace_window(struct gpu_dev *g)
{
    static u64 in_win_ms;                           /* the input devices' own window: they must report on a core whose gpu never errs */
    u64 now = gpu_now_ms();
    u32 i;

    if (now - in_win_ms >= GPU_CTX_TRACE_WINDOW_MS) {
        in_win_ms = now;
        dev_input_trace_window();
    }
    {                                               /* descriptors the guest still owes an answer for: reported even when nothing was answered (the window never opens then) */
        static u64 out_win_ms;
        struct dev_vq_peek pk;

        if (now - out_win_ms >= GPU_CTX_TRACE_WINDOW_MS) {
            out_win_ms = now;
            if (dev_virtio_queue_peek(&g->dev, 0, &pk) == 0) {
                u32 outst = (u16)(pk.last_avail - pk.used_idx);

                if (outst != 0)
                    gpu_trace_outstanding(g, outst, &pk);
            }
        }
    }
    if (g->trace_window_ms == 0 || now - g->trace_window_ms < GPU_CTX_TRACE_WINDOW_MS)
        return;
    for (i = 0; i < 16; i++)
        if (g->trace_errors[i].count != 0) {
            GPU_CTX_LOGW(g, "ps5: gpu err window ms=%llu cmd=0x%x count=%u\n",
                        (unsigned long long)(now - g->trace_window_ms),
                        g->trace_errors[i].cmd, g->trace_errors[i].count);
            g->trace_errors[i].count = 0;
        }
    if (g->trace_sc_flush[GPU_SC_KIND_2D] ||
        g->trace_sc_flush[GPU_SC_KIND_BLOB] ||
        g->trace_sc_flush[GPU_SC_KIND_3D] ||
        g->trace_sc_flush[GPU_SC_KIND_REJECTED] ||
        g->trace_sc_readback_count || g->trace_sc_readback_errors) {
        GPU_CTX_LOGW(g, "ps5: gpu sc window ms=%llu flush=2d:%u/blob:%u/3d:%u/rejected:%u readback_bytes=%llu readback_ms=%llu readback_avg_ms=%llu readback_errors=%u mirror_fallbacks=%llu\n",
                    (unsigned long long)(now - g->trace_window_ms),
                    g->trace_sc_flush[GPU_SC_KIND_2D],
                    g->trace_sc_flush[GPU_SC_KIND_BLOB],
                    g->trace_sc_flush[GPU_SC_KIND_3D],
                    g->trace_sc_flush[GPU_SC_KIND_REJECTED],
                    (unsigned long long)g->trace_sc_readback_bytes,
                    (unsigned long long)g->trace_sc_readback_ms,
                    (unsigned long long)(g->trace_sc_readback_count ?
                        g->trace_sc_readback_ms / g->trace_sc_readback_count : 0),
                    g->trace_sc_readback_errors,
                    (unsigned long long)g->virgl_mirror_fallbacks);
        dev_memset(g->trace_sc_flush, 0, sizeof(g->trace_sc_flush));
        g->trace_sc_readback_bytes = 0;
        g->trace_sc_readback_ms = 0;
        g->trace_sc_readback_count = 0;
        g->trace_sc_readback_errors = 0;
    }
#if LKL_GPU_FENCE_TRACE
    {                                                   /* every window: what the core still holds, and the last fence id it answered */
        struct gpu_job *hj;
        u32 tl0 = 0, wait = 0, infl = 0, dq = 0, inq = 0, stp = 0, ringp = 0, ci, ri;
        u64 oldest = 0;

        for (hj = g->sc.tl0_head; hj != NULL; hj = hj->tnext)
            tl0++;
        for (hj = g->sc.wait_head; hj != NULL; hj = hj->snext)
            wait++;
        for (hj = g->sc.infl_head; hj != NULL; hj = hj->snext)
            infl++;
        for (ci = 0; ci < GPU_CTX_TABLE; ci++) {
            struct gpu_ctx *hc = &g->ctx[ci];

            if (hc->state != GC_LIVE)
                continue;
            for (hj = hc->dq_head; hj != NULL; hj = hj->next)
                dq++;
            stp += vt_fixed_active(&hc->c);
            for (ri = 0; hc->rings != NULL && ri < hc->max_rings; ri++)
                if (hc->rings[ri].head != NULL) {
                    ringp++;
                    if (oldest == 0 || hc->rings[ri].head->hdr.fence_id < oldest)
                        oldest = hc->rings[ri].head->hdr.fence_id;
                }
        }
        lkl_host_hlock_lock(g->lock);
        for (hj = g->in_head; hj != NULL; hj = hj->next)
            inq++;
        lkl_host_hlock_unlock(g->lock);
        GPU_CTX_LOGW(g, "ps5: gpu fences window ms=%llu answered=%llu last_id=%llu (ctx %u ring %u) held: tl0=%u sc_wait=%u sc_infl=%u dq=%u status_pending=%u rings_pending=%u oldest_ring_fence=%llu inbox=%u zc_img=%d supp=%u\n",
                    (unsigned long long)(now - g->trace_window_ms), (unsigned long long)gpu_fresp_n, (unsigned long long)gpu_fresp_last, gpu_fresp_ctx, gpu_fresp_ring,
                    tl0, wait, infl, dq, stp, ringp, (unsigned long long)oldest, inq, g->sc.zc ? g->sc.img_cur : -1, __atomic_load_n(&gpu_gx.trace_supp, __ATOMIC_RELAXED));
        gpu_fresp_n = 0;
        gpu_fl_print_reset(g);
    }
#endif
    if (gpu_as.settle_skipped != 0 || gpu_as.cursor_first != 0 || gpu_as.coalesced != 0 || gpu_as.fifo_followed != 0)         /* docs/PS5_GPU_LANES.md, docs/PS5_GPU_COALESCE.md (cumulative) */
        GPU_CTX_LOGW(g, "ps5: gpu lanes drained=%llu settle_skipped=%llu cursor_first=%llu coalesce_batches=%llu coalesced_jobs=%llu fifo_followed=%llu\n", (unsigned long long)gpu_as.drained,
                    (unsigned long long)gpu_as.settle_skipped, (unsigned long long)gpu_as.cursor_first, (unsigned long long)gpu_as.coalesce_batches, (unsigned long long)gpu_as.coalesced,
                    (unsigned long long)gpu_as.fifo_followed);
#if LKL_TARGET_GPU_CTX_TRACE
    {                                                   /* which blob resources the core holds (R26: a 640 KiB blob slice stayed live in the renderer after its context died): listed when the set changed */
        static u64 blob_sig;
        u32 i, n = 0;
        u64 sig = 0;

        for (i = 0; i < GPU_RES_MAX; i++) {
            const struct gpu_res *br = &g->res[i];

            if (br->state == GR_FREE || br->kind != GRK_BLOB)
                continue;
            n++;
            sig = sig * 1099511628211ull + br->id + br->size + br->state;
        }
        if (sig != blob_sig) {
            u32 shown = 0;

            blob_sig = sig;
            GPU_CTX_LOGW(g, "ps5: gpu blobs live=%u (listing the first 8)\n", n);
            for (i = 0; i < GPU_RES_MAX && shown < 8u; i++) {
                const struct gpu_res *br = &g->res[i];

                if (br->state == GR_FREE || br->kind != GRK_BLOB)
                    continue;
                shown++;
                GPU_CTX_LOGW(g, "ps5: gpu blob id=%u size=%lluK owner=c%u %s%s\n", br->id, (unsigned long long)(br->size >> 10), br->ctx_slot < GPU_CTX_TABLE ? g->ctx[br->ctx_slot].id : 0u,
                            br->state == GR_MAPPED ? "mapped" : "created", br->gents != NULL ? " guest-pages" : "");
            }
        }
    }
#endif
    if (gpu_as.fence_legacy != 0 || gpu_as.fence_ringinfo != 0)                                 /* docs/PS5_FENCE_TIMELINES.md: render fences by timeline; inversions = early-signal hazards (cumulative) */
        GPU_CTX_LOGW(g, "ps5: gpu fence timelines legacy=%llu ringinfo=%llu inversions=%llu\n", (unsigned long long)gpu_as.fence_legacy, (unsigned long long)gpu_as.fence_ringinfo,
                    (unsigned long long)gpu_as.fence_inv);
    g->trace_window_ms = 0;
}
static void
gpu_trace_ctx_name(char name[65], const struct vgpu_ctx_create *cmd)
{
    u32 k, n = cmd->nlen > 64 ? 64 : cmd->nlen;

    for (k = 0; k < n; k++) {
        u8 ch = (u8)cmd->debug_name[k];

        name[k] = ch >= 32 && ch <= 126 ? (char)ch : '?';
    }
    name[n] = '\0';
}

void
gpu_trace_sc_bind(struct gpu_dev *g, u32 kind, u32 res, u32 fmt, u32 w, u32 h, u32 reason)
{
    static const char *const kinds[] = {"none", "2d", "blob", "3d", "unknown"};
    static const char *const reasons[] = {"ok", "bad-scanout", "bad-resource", "bad-format",
                                           "bad-rect", "out-of-memory", "io-error"};
    struct gpu_res *r;

    if (kind > GPU_SC_KIND_REJECTED || reason > GPU_SC_BIND_IO)
        return;
    if (g->trace_sc_seen && g->trace_sc_kind == kind && g->trace_sc_reason == reason)
        return;                                   /* one line per kind/reason transition */
    g->trace_sc_seen = 1;
    g->trace_sc_kind = kind;
    g->trace_sc_reason = reason;
    r = (kind == GPU_SC_KIND_2D || kind == GPU_SC_KIND_3D) ?
        gpu_res_find(g, res) : NULL;
    GPU_CTX_LOG(g, "ps5: gpu sc bind kind=%s res=%u fmt=%u flags=0x%x %ux%u %s\n",
                kinds[kind], res, fmt, r != NULL ? r->flags : 0,
                w, h, reasons[reason]);
}

void
gpu_trace_sc_flush(struct gpu_dev *g, u32 kind)
{
    if (kind > GPU_SC_KIND_REJECTED)
        kind = GPU_SC_KIND_REJECTED;
    if (g->trace_window_ms == 0)
        g->trace_window_ms = gpu_now_ms();
    g->trace_sc_flush[kind]++;
}

void
gpu_trace_sc_readback(struct gpu_dev *g, u32 bytes, u64 ms, int error)
{
    if (g->trace_window_ms == 0)
        g->trace_window_ms = gpu_now_ms();
    if (error)
        g->trace_sc_readback_errors++;
    else {
        g->trace_sc_readback_bytes += bytes;
        g->trace_sc_readback_ms += ms;
        g->trace_sc_readback_count++;
    }
}

#else
#define GPU_CTX_LOG(g, ...) ((void)0)
#define GPU_CTX_LOGW(g, ...) ((void)0)
#define GPU_CTX_LOGX(g, ...) ((void)0)
#define gpu_trace_response(g, j, type) ((void)0)
#define gpu_trace_window(g) ((void)0)
#define GPU_CREATE_STAGE(why) ((void)0)
#endif

/* -DLKL_GPU_RES_TRACE=1 (default off): a 512-event ring of every virgl resource create / attach / detach / unref / context release, dumped to the ring log once at a context's first refused stream (at most four dumps per device start).  Each event is op:ctx:res:status; ops: C create, c create refused (status = the renderer's errno), M mirror create of a dumb resource, A attach sent, a attach skipped (the context
 * already holds it), f attach refused, D detach sent, d detach skipped (it holds nothing), U unref (ctx 0; status = the number of context connections that were told), u mirror free, X context released (res = imports it held).
 * It answers 'Illegal resource N' in a stream: whether the core ever attached N to that context, whether it detached or unref'd it, and in which order. */
#ifndef LKL_GPU_RES_TRACE
#define LKL_GPU_RES_TRACE 0
#endif
#if LKL_GPU_RES_TRACE
#define GPU_RT_N 512u
static u32 gpu_rt_a[GPU_RT_N], gpu_rt_b[GPU_RT_N], gpu_rt_seq, gpu_rt_dumps;

static void
gpu_rt_note(char op, u32 ctx, u32 res, u32 st)
{
    u32 i = gpu_rt_seq++ % GPU_RT_N;

    gpu_rt_a[i] = ((u32)(unsigned char)op << 24) | ((st & 0xffu) << 16) | (ctx & 0xffffu);
    gpu_rt_b[i] = res;
}

static void
gpu_rt_dump(const char *why, u32 ctx)
{
    u32 n = gpu_rt_seq < GPU_RT_N ? gpu_rt_seq : GPU_RT_N, first = gpu_rt_seq - n, pad = (8u - (n & 7u)) & 7u, k, i;

    if (gpu_rt_dumps >= 4u)
        return;
    gpu_rt_dumps++;
    lkl_printf("ps5: gpu res-trace dump why=%s ctx=%u events=%u total=%u (op:ctx:res:status, oldest first, '-' pads the first line)\n", why, ctx, n, gpu_rt_seq);
    for (k = 0; k < n + pad; k += 8u) {
        u32 a[8], r[8];

        for (i = 0; i < 8u; i++) {
            if (k + i < pad) {
                a[i] = (u32)'-' << 24;
                r[i] = 0;
            } else {
                u32 x = (first + k + i - pad) % GPU_RT_N;

                a[i] = gpu_rt_a[x];
                r[i] = gpu_rt_b[x];
            }
        }
        lkl_printf("ps5: gpu rt %c:%u:%u:%u %c:%u:%u:%u %c:%u:%u:%u %c:%u:%u:%u %c:%u:%u:%u %c:%u:%u:%u %c:%u:%u:%u %c:%u:%u:%u\n",
                   (char)(a[0] >> 24), a[0] & 0xffffu, r[0], (a[0] >> 16) & 0xffu, (char)(a[1] >> 24), a[1] & 0xffffu, r[1], (a[1] >> 16) & 0xffu,
                   (char)(a[2] >> 24), a[2] & 0xffffu, r[2], (a[2] >> 16) & 0xffu, (char)(a[3] >> 24), a[3] & 0xffffu, r[3], (a[3] >> 16) & 0xffu,
                   (char)(a[4] >> 24), a[4] & 0xffffu, r[4], (a[4] >> 16) & 0xffu, (char)(a[5] >> 24), a[5] & 0xffffu, r[5], (a[5] >> 16) & 0xffu,
                   (char)(a[6] >> 24), a[6] & 0xffffu, r[6], (a[6] >> 16) & 0xffu, (char)(a[7] >> 24), a[7] & 0xffffu, r[7], (a[7] >> 16) & 0xffu);
    }
}
#define GPU_RT(op, ctx, res, st) gpu_rt_note((op), (ctx), (res), (st))
#define GPU_RT_DUMP(why, ctx) gpu_rt_dump((why), (ctx))
#define GPU_RT_RESET() (gpu_rt_seq = gpu_rt_dumps = 0)
#else
#define GPU_RT(op, ctx, res, st) ((void)0)
#define GPU_RT_DUMP(why, ctx) ((void)0)
#define GPU_RT_RESET() ((void)0)
#endif

/* -DLKL_GPU_BLOB_TRACE=1 (default off, independent of the context trace): the first 16 refused / failed blob creates and failed blob maps as ring lines (ids, size, flags, mem, the server's errno), so a
 * guest `response 0x1205 (command 0x10c)` can be attributed to the core's own checks or to the server's reply from the ring alone. */
#ifndef LKL_GPU_BLOB_TRACE
#define LKL_GPU_BLOB_TRACE 0
#endif
#if LKL_GPU_BLOB_TRACE
static lkl_u32 gpu_blob_trace_n;
#define GPU_BLOB_LOG(...) do { if (__atomic_add_fetch(&gpu_blob_trace_n, 1, __ATOMIC_RELAXED) <= 16u) lkl_printf(__VA_ARGS__); } while (0)
#else
#define GPU_BLOB_LOG(...) ((void)0)
#endif

/* -DLKL_GPU_REGION_STATS=0 turns it off (default ON since K4: the periodic `gpu live` line carries hv=live/peak/region): the occupancy of the host-visible region as the GUEST's drm_mm sees it.  The guest allocates a node of `size` in its host-visible region at every
 * RESOURCE_CREATE_BLOB with MAPPABLE (virtio_gpu_vram_create), long before MAP_BLOB, and a full region fails there with ENOSPC without any command reaching the core: the only place the core can
 * see it is the sum of the live MAPPABLE blob sizes.  One ring line each time the high-water mark passes another 64 MiB (so at most region/64 MiB lines) and one at device shutdown; the gpu worker
 * is the only writer (create / free), so plain integers. */
#ifndef LKL_GPU_REGION_STATS
#define LKL_GPU_REGION_STATS 1
#endif
#if LKL_GPU_REGION_STATS
static lkl_u64 hv_live, hv_peak, hv_logged;
static lkl_u32 hv_n;
#define HV_STEP (64ull << 20)
static void
hv_line(struct gpu_dev *g, const char *what)
{
    lkl_printf("ps5: gpu region %s live=%lluMiB/%lluMiB n=%u peak=%lluMiB blobs=%llu mapped=%u\n", what, (unsigned long long)(hv_live >> 20),
               (unsigned long long)(g->cfg.region_bytes >> 20), (unsigned)hv_n, (unsigned long long)(hv_peak >> 20),
               (unsigned long long)__atomic_load_n(&gpu_st.blobs_live, __ATOMIC_RELAXED), (unsigned)__atomic_load_n(&gpu_st.blobs_mapped_live, __ATOMIC_RELAXED));
}
static void
hv_add(struct gpu_dev *g, lkl_u64 size)
{
    hv_live += (size + 4095u) & ~4095ull;
    hv_n++;
    if (hv_live > hv_peak)
        hv_peak = hv_live;
    if (hv_peak >= hv_logged + HV_STEP) {
        hv_logged = hv_peak - (hv_peak % HV_STEP);
        hv_line(g, "high-water");
    }
}
static void
hv_sub(lkl_u64 size)
{
    const lkl_u64 b = (size + 4095u) & ~4095ull;

    hv_live = hv_live >= b ? hv_live - b : 0;
    if (hv_n != 0)
        hv_n--;
}
#define HV_ADD(g, r) do { if ((r)->flags & VGPU_BLOB_FLAG_MAPPABLE) hv_add((g), (r)->size); } while (0)
#define HV_SUB(r) do { if ((r)->flags & VGPU_BLOB_FLAG_MAPPABLE) hv_sub((r)->size); } while (0)
#else
#define HV_ADD(g, r) ((void)0)
#define HV_SUB(r) ((void)0)
#endif

/* GP1: the worker's gauge sample (list lengths and ages that only the worker may walk) and the `gpu live` line.  The line reads atomics only, so the trail (or any thread) can call it while the worker is stuck: smp_ms then grows. */
static void
gpu_gauge_sample(struct gpu_dev *g)
{
    const u64 now = gpu_now_ms();
    u64 fold = 0, vtold = 0;
    u32 ci, ri, vtn = 0, used = g->res_nfree <= GPU_RES_MAX ? GPU_RES_MAX - g->res_nfree : 0;

    for (ci = 0; ci < GPU_CTX_TABLE; ci++) {
        const struct gpu_ctx *hc = &g->ctx[ci];

        if (hc->state != GC_LIVE)
            continue;
        if (hc->c.fd >= 0 && hc->c.up_ms != 0 && now >= hc->c.up_ms) {
            vtn++;
            if (now - hc->c.up_ms > vtold)
                vtold = now - hc->c.up_ms;
        }
        for (ri = 0; hc->rings != NULL && ri < hc->max_rings; ri++) {
            const struct gpu_job *hj = hc->rings[ri].head;           /* the FIFO is in submit order: the head is the oldest */

            if (hj != NULL && hj->fence_ms != 0 && now >= hj->fence_ms && now - hj->fence_ms > fold)
                fold = now - hj->fence_ms;
        }
    }
    if (g->virgl_anchor.fd >= 0 && g->virgl_anchor.up_ms != 0 && now >= g->virgl_anchor.up_ms) {
        vtn++;
        if (now - g->virgl_anchor.up_ms > vtold)
            vtold = now - g->virgl_anchor.up_ms;
    }
    gpu_pk32(&gpu_gx.pk_res, used);
    __atomic_store_n(&gpu_gx.res_used, used, __ATOMIC_RELAXED);
    __atomic_store_n(&gpu_gx.vt_conns, vtn, __ATOMIC_RELAXED);
    __atomic_store_n(&gpu_gx.oldest_fence_ms, fold, __ATOMIC_RELAXED);
    __atomic_store_n(&gpu_gx.vt_oldest_ms, vtold, __ATOMIC_RELAXED);
    __atomic_store_n(&gpu_gx.region_bytes, g->cfg.region_bytes, __ATOMIC_RELAXED);
    __atomic_store_n(&gpu_gx.sampled_ms, now, __ATOMIC_RELEASE);
}

extern int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) __attribute__((visibility("hidden")));

int
lkl_dev_gpu_line(char *buf, unsigned long n)
{
    const u64 smp = __atomic_load_n(&gpu_gx.sampled_ms, __ATOMIC_ACQUIRE);
    const u64 now = gpu_now_ms();
    u64 hv_l = 0, hv_p = 0;
    u32 hv_c = 0;
    int r;

    if (n == 0 || !__atomic_load_n(&gpu_gx.started, __ATOMIC_RELAXED))
        return 0;
#if LKL_GPU_REGION_STATS
    hv_l = __atomic_load_n(&hv_live, __ATOMIC_RELAXED) >> 20;
    hv_p = __atomic_load_n(&hv_peak, __ATOMIC_RELAXED) >> 20;
    hv_c = __atomic_load_n(&hv_n, __ATOMIC_RELAXED);
#endif
    r = host_snprintf(buf, n,
        "gpu live ctx=%u/%u/%u blobs=%u/%u mapped=%u bytes=%llu/%lluM imp=%llu/%u fences=%u/%u fds=%u thr=%u res=%u/%u/%u hv=%llu/%llu/%lluM hvn=%u vt=%u/%llu fence_ms=%llu smp_ms=%llu supp=%u",
        GST_GET(0, ctx_live), GST_GET(0, ctx_lost_live), __atomic_load_n(&gpu_gx.pk_ctx, __ATOMIC_RELAXED),
        GST_GET(0, blobs_live), __atomic_load_n(&gpu_gx.pk_blobs, __ATOMIC_RELAXED), GST_GET(0, blobs_mapped_live),
        (unsigned long long)(GST_GET(0, blob_bytes_live) >> 20), (unsigned long long)(__atomic_load_n(&gpu_gx.pk_bytes, __ATOMIC_RELAXED) >> 20),
        (unsigned long long)GST_GET(0, imports_live), __atomic_load_n(&gpu_gx.pk_imports, __ATOMIC_RELAXED),
        GST_GET(0, fences_pending), __atomic_load_n(&gpu_gx.pk_fences, __ATOMIC_RELAXED),
        GST_GET(0, native_fds), GST_GET(0, nthreads),
        __atomic_load_n(&gpu_gx.res_used, __ATOMIC_RELAXED), __atomic_load_n(&gpu_gx.pk_res, __ATOMIC_RELAXED), GPU_RES_MAX,
        (unsigned long long)hv_l, (unsigned long long)hv_p, (unsigned long long)(__atomic_load_n(&gpu_gx.region_bytes, __ATOMIC_RELAXED) >> 20), hv_c,
        __atomic_load_n(&gpu_gx.vt_conns, __ATOMIC_RELAXED), (unsigned long long)__atomic_load_n(&gpu_gx.vt_oldest_ms, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&gpu_gx.oldest_fence_ms, __ATOMIC_RELAXED),
        (unsigned long long)(smp != 0 && now >= smp ? now - smp : 0), __atomic_load_n(&gpu_gx.trace_supp, __ATOMIC_RELAXED));
    return r < 0 ? 0 : (int)((unsigned long)r < n ? (unsigned long)r : n - 1);
}

/* Worker tick: sample the gauges every GPU_GAUGE_MS.  The `gpu live` line itself is printed by the 1 s trail carrier (core/entry/trail.c), which calls lkl_dev_gpu_line; the line reads atomics only, so it works while
 * the worker is stuck (smp_ms then grows). */
static void
gpu_live_tick(struct gpu_dev *g)
{
    const u64 now = gpu_now_ms();

    if (now - __atomic_load_n(&gpu_gx.sampled_ms, __ATOMIC_RELAXED) >= GPU_GAUGE_MS)
        gpu_gauge_sample(g);
}

/* -DLKL_GPU_SLOW_JOB=1 (default off): who made a queued control-queue job wait.  The gpu worker runs ONE job at a time to completion (SUBMIT_3D / flush / transfer wait for the server's reply inside it), so every
 * later command of every context, a CREATE_BLOB included, waits behind it, and the guest's synchronous waits (virtgpu_vq.c: CREATE_BLOB and CTX_CREATE) give up after their own timeout.  When a job
 * starts later than LKL_GPU_SLOW_JOB_MS (default 2000) after the lease holder queued it, one ring line names it and the job that held the worker (the previous job's start to now); at most 16 per device
 * start, printed by the worker only. */
#ifndef LKL_GPU_SLOW_JOB
#define LKL_GPU_SLOW_JOB 0
#endif
#if LKL_GPU_SLOW_JOB
static lkl_u32 sj_n, sj_cur_type, sj_cur_ctx;
static lkl_u64 sj_cur_start;
static void
sj_note(struct gpu_job *j)
{
    const lkl_u64 now = gpu_now_ms(), age = now >= j->enq_ms ? now - j->enq_ms : 0;

    if (age >= LKL_GPU_SLOW_JOB_MS && sj_n < 16u) {
        sj_n++;
        lkl_printf("ps5: gpu slow job type=0x%x ctx=%u age=%llums blocked_by type=0x%x ctx=%u for=%llums\n", (unsigned)j->hdr.type, (unsigned)j->hdr.ctx_id, (unsigned long long)age,
                   (unsigned)sj_cur_type, (unsigned)sj_cur_ctx, (unsigned long long)(sj_cur_start != 0 && now >= sj_cur_start ? now - sj_cur_start : 0));
    }
    sj_cur_type = j->hdr.type;
    sj_cur_ctx = j->hdr.ctx_id;
    sj_cur_start = now;
}
#define SJ_NOTE(j) sj_note(j)
#else
#define SJ_NOTE(j) ((void)0)
#endif

static lkl_u64 gpu_handshake_refused;

/* ---- blob export for the bridge (S2) ------------------------------------------------------------------------------------------------------------------ */
/* The bridge sends a Linux dma-buf that is a virtio-gpu blob to a Wayland server as the blob's own FreeBSD shared-memory object: lkl_gpu_blob_export() runs on the BRIDGE thread,
 * the resource table is worker-only, so the descriptors live in this small registry (index = the resource slot) under its own short-section lock.  A reader takes a reference,
 * fget()s the descriptor, installs the file again in the kproc table and drops both; the worker waits for the references of a slot it unpublishes BEFORE it closes the descriptor
 * (so the number cannot be reused under a reader). */
struct gpu_exp { u32 id; u32 refs; int fd; };
static struct {
    void *lock;
    struct gpu_exp *e;                              /* GPU_RES_MAX entries */
    u32 up, users;                                  /* up: the registry is usable; users: threads inside lkl_gpu_blob_export (atomic: the lock itself goes away at release) */
} gx;

static void
gx_wait_ms(void)
{
    lkl_u32 w = 0;

    (void)lkl_host_wait_ms_teardown(&w, 0, 1);      /* nobody changes `w`: a 1 ms sleep */
}

static void
gx_publish(u32 slot, u32 id, int fd)
{
    if (gx.lock == NULL)
        return;
    lkl_host_hlock_lock(gx.lock);
    gx.e[slot].id = id;
    gx.e[slot].refs = 0;
    gx.e[slot].fd = fd;
    lkl_host_hlock_unlock(gx.lock);
}

/* Hide the slot and wait for the exporters that already hold it: afterwards nobody uses the descriptor. */
static void
gx_unpublish(u32 slot)
{
    if (gx.lock == NULL)
        return;
    lkl_host_hlock_lock(gx.lock);
    gx.e[slot].id = 0;
    while (gx.e[slot].refs != 0) {
        lkl_host_hlock_unlock(gx.lock);
        gx_wait_ms();
        lkl_host_hlock_lock(gx.lock);
    }
    gx.e[slot].fd = -1;
    lkl_host_hlock_unlock(gx.lock);
}

int
lkl_gpu_blob_export(lkl_u32 res_id, int *kfd)
{
    struct gpu_exp *ent = NULL;
    void *fp = NULL, *td = dev_curthread();
    u32 i;
    int e, kfd_src = -1;

    if (res_id == 0 || kfd == NULL)
        return GB_EINVAL;
    __atomic_add_fetch(&gx.users, 1, __ATOMIC_SEQ_CST);                  /* the teardown waits for every user before it frees the lock and the table */
    if (!__atomic_load_n(&gx.up, __ATOMIC_SEQ_CST) || dev_ki == NULL || dev_ki->finstall == NULL) {
        __atomic_sub_fetch(&gx.users, 1, __ATOMIC_SEQ_CST);
        return GB_ENOSYS;
    }
    lkl_host_hlock_lock(gx.lock);
    for (i = 0; i < GPU_RES_MAX; i++)
        if (gx.e[i].id == res_id && gx.e[i].fd >= 0) {
            ent = &gx.e[i];
            ent->refs++;
            kfd_src = ent->fd;
            break;
        }
    lkl_host_hlock_unlock(gx.lock);
    if (ent == NULL) {
        __atomic_sub_fetch(&gx.users, 1, __ATOMIC_SEQ_CST);
        return GB_ENOENT;
    }
    e = DK(fget)(td, kfd_src, NULL, &fp);
    if (e == 0) {
        e = DK(finstall)(td, fp, kfd, 0, NULL);
        (void)DK(fdrop)(fp, td);
    }
    lkl_host_hlock_lock(gx.lock);
    ent->refs--;
    lkl_host_hlock_unlock(gx.lock);
    __atomic_sub_fetch(&gx.users, 1, __ATOMIC_SEQ_CST);
    return e;
}

/* ---- small helpers ----------------------------------------------------------------------------------------------------------------------------- */

int
gpu_should_abort(struct gpu_dev *g)
{
    return __atomic_load_n(&g->stopping, __ATOMIC_ACQUIRE) != 0 || lkl_host_is_dead();
}

static void
gpu_kick(struct gpu_dev *g)
{
    __atomic_add_fetch(&g->kick, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&g->kick);
}

static void
gpu_done(struct gpu_dev *g)
{
    __atomic_add_fetch(&g->done, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&g->done);
}

static u32
gpu_next_gen(struct gpu_dev *g)
{
    u32 v = ++g->cookie_seq;

    if (v == 0)
        v = ++g->cookie_seq;
    return v;
}

/* kqueue wrappers (worker thread only; kq_op returns >= 0 or a negated errno) */
static int
kq_add(struct gpu_dev *g, int fd, u64 cookie)
{
    int r = DK(kq_op)(dev_curthread(), LKL_KQ_ADD_READ_ONESHOT, g->kq, fd, (void *)(unsigned long)cookie, NULL, 0, 0);

    return r < 0 ? -r : 0;
}

static void
kq_del(struct gpu_dev *g, int fd)
{
    (void)DK(kq_op)(dev_curthread(), LKL_KQ_DEL, g->kq, fd, NULL, NULL, 0, 0);
}

int
gpu_kq_watch(struct gpu_dev *g, int fd, u64 cookie)
{
    return kq_add(g, fd, cookie);
}

void
gpu_kq_unwatch(struct gpu_dev *g, int fd)
{
    kq_del(g, fd);
}

/* ---- jobs: the inbox, the free list, scatter/gather over the descriptor chain --------------------------------------------------------------------- */

static struct gpu_job *
job_get(struct gpu_dev *g)
{
    struct gpu_job *j;

    lkl_host_hlock_lock(g->lock);
    j = g->free_jobs;
    if (j != NULL) {
        g->free_jobs = j->next;
        g->njobs++;
    }
    lkl_host_hlock_unlock(g->lock);
    if (j != NULL)
        dev_memset(j, 0, sizeof(*j));
    return j;
}

#if LKL_CORE_TEST
unsigned long gpu_job_leaks;
void (*gpu_test_hook)(unsigned point);
#endif

static void
job_put(struct gpu_dev *g, struct gpu_job *j)
{
#if LKL_CORE_TEST
    if (j->req != NULL && !j->completed && !gpu_should_abort(g)) {
        __atomic_add_fetch(&gpu_job_leaks, 1, __ATOMIC_RELAXED);
        lkl_printf("ps5: gpu LEAK: job type=0x%x ctx=%u recycled without completing its request\n", j->hdr.type, j->hdr.ctx_id);
    }
#endif
    GPU_PF_DO(if (j->pf_id && !j->pf_answered) {
        GPU_PF_UNWAIT(j);
        GPU_PF_POINT(GPU_JOB_CANCEL, j->pf_id, 0, 0);
    });
    if (j->tl0_in)
        sc_tl0_forget(g, j);                        /* dropped without an answer (the device stops): never left in the fence-order list */
    if (j->heap)
        dev_free(j->iov);
    lkl_host_hlock_lock(g->lock);
    j->next = g->free_jobs;
    g->free_jobs = j;
    g->njobs--;
    lkl_host_hlock_unlock(g->lock);
}

/* Fill j->iov/wr/niov and the byte totals from the request's chain.  0, or -1 when the chain does not fit in memory. */
static int
job_chain(struct gpu_job *j)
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
            j->in_bytes += (u32)j->iov[i].iov_len;
        else
            j->out_bytes += (u32)j->iov[i].iov_len;
    }
    return 0;
}

/* Copy up to n bytes of the device-readable stream starting at `off` into dst; returns the bytes copied. */
u32
jr(const struct gpu_job *j, u64 off, void *dst, u32 n)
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
jw(const struct gpu_job *j, u64 off, const void *src, u32 n)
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

/* The segments of guest memory that hold readable bytes [off, off + len): up to max entries; returns how many, or 0 when they do not fit / are not all present. */
static u32
jslice(const struct gpu_job *j, u64 off, u64 len, struct dev_iovec *out, u32 max)
{
    u64 pos = 0, cur = off, end = off + len;
    u32 n = 0, i;

    for (i = 0; i < j->niov && cur < end; i++) {
        u64 slen;

        if (j->wr[i])
            continue;
        slen = j->iov[i].iov_len;
        if (cur < pos + slen) {
            u64 start = cur - pos, take = slen - start;

            if (take > end - cur)
                take = end - cur;
            if (n >= max)
                return 0;
            out[n].iov_base = (u8 *)j->iov[i].iov_base + start;
            out[n].iov_len = (unsigned long)take;
            n++;
            cur += take;
        }
        pos += slen;
    }
    return cur == end ? n : 0;
}

#if LKL_PF
static void
gpu_pf_header(struct gpu_job *j, u64 t)
{
    u64 window = lkl_pf_window(t) + 1;

    if (!t || j->pf_metadata_window == window)
        return;
    j->pf_metadata_window = window;
    GPU_PF_REC(GPU_JOB_HEADER, t, j->pf_id, gpu_pf_pair(j->hdr.ctx_id, j->hdr.type), j->hdr.fence_id);
    GPU_PF_REC(GPU_JOB_BYTES, t, j->pf_id, gpu_pf_pair(j->out_bytes, j->in_bytes),
               gpu_pf_pair(j->hdr.flags, j->hdr.ring_idx));
}

/* Call under g->lock after unlinking; the depth/oldest snapshot is O(1). */
static void
gpu_pf_take(struct gpu_dev *g, struct gpu_job *j)
{
    u64 t = gpu_pf_stamp(), oldest = g->in_head != NULL ? g->in_head->pf_inbox_at : 0;

    --g->pf_inbox_depth;
    j->pf_take_at = t;
    if (t) {
        u64 age = t - gpu_pf_start(oldest, t);

        lkl_pf_rec(GPU_JOB_TAKE, gpu_pf_tid(), gpu_pf_start(j->pf_inbox_at, t), t,
                   j->pf_id, j->pf_vq, gpu_pf_pair(g->pf_inbox_depth, age > UINT32_MAX ? UINT32_MAX : (u32)age));
    }
    gpu_pf_wait_end(j, t);
}

static u64
gpu_pf_bypass(struct dev_vreq *req, u32 reason)
{
    u64 t = gpu_pf_stamp();
    u64 key, id;

    id = dev_virtio_pf_job(req, &key, NULL);
    if (!t)
        return id;
    GPU_PF_REC(GPU_JOB_ENQUEUE, t, id, key, 0);
    GPU_PF_REC(GPU_JOB_BYPASS, t, id, reason, req->total_len);
    GPU_PF_REC(GPU_JOB_RESULT, t, id, 0, 0);
    return id;
}

static void
gpu_pf_context(struct gpu_ctx *c)
{
    u64 t = gpu_pf_stamp(), window = lkl_pf_window(t) + 1;

    if (!t || c->c.pf_context_window == window)
        return;
    c->c.pf_context_window = window;
    GPU_PF_REC(GPU_CONTEXT, t, c->id, c->capset_id, c->c.pf_conn);
}

/* Venus protocol's leading command is type:u32, flags:u32. Read only the
 * prefix: the rest of the stream has no generic command length, and some
 * VFIFO packets point at streams in shared resources rather than this SG. */
static void
gpu_pf_venus(struct gpu_job *j, u32 bytes)
{
    enum { CREATE_RING = 188, DESTROY_RING, NOTIFY_RING, WRITE_RING_EXTRA,
           SUBMIT_VQ_SEQ = 251, WAIT_VQ_SEQ, WAIT_RING_SEQ };
    u32 word[6];
    u64 t = gpu_pf_stamp(), ring = 0, seq = 0;
    u32 n;
    int has_seq = 0;

    if (!t || bytes < 2 * sizeof(u32))
        return;
    n = jr(j, sizeof(struct vgpu_cmd_submit), word, bytes < sizeof(word) ? bytes : sizeof(word));
    if (n < 2 * sizeof(u32))
        return;
    switch (word[0]) {
    case CREATE_RING:
    case DESTROY_RING:
    case NOTIFY_RING:
    case WRITE_RING_EXTRA:
    case SUBMIT_VQ_SEQ:
    case WAIT_RING_SEQ:
        if (n >= 4 * sizeof(u32))
            ring = gpu_pf_pair(word[3], word[2]);
        if (word[0] == NOTIFY_RING && n >= 5 * sizeof(u32)) {
            seq = word[4];
            has_seq = 1;
        } else if ((word[0] == WAIT_RING_SEQ || word[0] == SUBMIT_VQ_SEQ) && n >= sizeof(word)) {
            seq = gpu_pf_pair(word[5], word[4]);
            has_seq = 1;
        }
        break;
    case WAIT_VQ_SEQ:
        if (n >= 4 * sizeof(u32)) {
            seq = gpu_pf_pair(word[3], word[2]);
            has_seq = 1;
        }
        break;
    }
    GPU_PF_REC(GPU_VENUS_CMD, t, j->pf_id, gpu_pf_pair(word[0], word[1]), ring);
    if (has_seq)
        GPU_PF_REC(GPU_VENUS_SEQ, t, j->pf_id, word[0], seq);
}

#endif

/* Function timers (docs/PS5_FN_TIMERS.md): the guest-visible latency of the two commands whose answer comes late, queued -> answered (fence signalled / frame shown). */
static void
gpu_ft_done(u32 type, lkl_u64 enq)
{
    lkl_u64 t1;

    if (type != VGPU_CMD_SUBMIT_3D && type != VGPU_CMD_RESOURCE_FLUSH)
        return;
    t1 = lkl_ft_tsc();
    if (type == VGPU_CMD_SUBMIT_3D) {
        LKL_FT_SPAN("gpu.submit3d_total", enq, t1);
    } else {
        LKL_FT_SPAN("gpu.flush_total", enq, t1);
    }
}

#if LKL_TARGET_GPU_PIPE
static void gpc_record(const struct gpu_job *j, u64 end);
#endif

/* ---- per-frame tracking and the stall watchdog ----------------------------------------------------------------------------------------------------
 * One lossless record per guest flush fence (the fence id IS the guest's commit sequence: it is in the guest's virtgpu-flip trace and in every DRM_* pf record):
 *   RECV     the flush reached the worker                    -> PRESENT  its merged frame went to the presenter (img_seq = present(seq), the compositor's COMP_ZC_RECV a=seq)
 *   DONE     the presenter answered / the flush was dropped  -> ANSWER   used ring published + irq raised (used_idx recorded)
 *   FIN      the guest drained the used ring past it and acknowledged the interrupt
 * lkl_gpu_frame_watch() runs on an independent host thread (the lease sampler): a frame that sits >= 100 ms in one stage is reported ONCE, with what that stage waits on.
 * "Drained" is the driver's EVENT_IDX used_event passing the answer: the guest worker took the entry; whether its callbacks and the fence signal ran is guest-side (virtgpu-fence-stall). */
static const char *const gft_name[GFT_NSTAGE] = { "-", "RECV", "PRESENT", "DONE", "ANSWER", "FIN" };
unsigned gpu_ft_reports;                    /* stalls reported since load (host tests) */
unsigned gpu_ft_overflows;                  /* unresolved records overwritten by a newer flush (the table is sized for 64 frames in flight; a guest cannot have more than a handful) */
unsigned gpu_ft_last_stage;
unsigned long long gpu_ft_last_fence;
extern int lkl_host_thread_runstate(void *td) __attribute__((weak));

static inline int
gft_flush(const struct gpu_job *j)
{
    return j->hdr.type == VGPU_CMD_RESOURCE_FLUSH && (j->hdr.flags & VGPU_FLAG_FENCE) != 0 && j->hdr.fence_id != 0;
}

static struct gpu_ftrack *
gft_find(struct gpu_dev *g, u64 fence)
{
    struct gpu_ftrack *t = &g->ft[fence % GFT_SLOTS];

    return __atomic_load_n(&t->fence, __ATOMIC_ACQUIRE) == fence ? t : NULL;
}

void
gpu_ft_recv(struct gpu_dev *g, const struct gpu_job *j)
{
    struct gpu_ftrack *t;

    if (!gft_flush(j))
        return;
    t = &g->ft[j->hdr.fence_id % GFT_SLOTS];
    if (t->fence != 0 && t->fence != j->hdr.fence_id && t->stage < GFT_ANSWER)
        gpu_ft_overflows++;                     /* an older frame the core has not answered yet lost its record: >= GFT_SLOTS flush fences in flight */
    /* the watchdog reads beside this: it drops what it read when the fence id changed meanwhile */
    __atomic_store_n(&t->fence, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&t->img_seq, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&t->used_idx, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&t->t_ns[GFT_RECV], lkl_mw_now(), __ATOMIC_RELEASE);
    __atomic_store_n(&t->stage, GFT_RECV, __ATOMIC_RELEASE);
    __atomic_store_n(&t->fence, j->hdr.fence_id, __ATOMIC_RELEASE);
}

void
gpu_ft_job(struct gpu_dev *g, const struct gpu_job *j, u32 stage, u32 seq)
{
    struct gpu_ftrack *t;

    if (!gft_flush(j) || (t = gft_find(g, j->hdr.fence_id)) == NULL)
        return;
    __atomic_store_n(&t->t_ns[stage], lkl_mw_now(), __ATOMIC_RELEASE);
    if (seq != 0)
        __atomic_store_n(&t->img_seq, seq, __ATOMIC_RELEASE);
    __atomic_store_n(&t->stage, stage, __ATOMIC_RELEASE);
}

void
gpu_ft_list(struct gpu_dev *g, const struct gpu_job *head, u32 stage, u32 seq)
{
    for (; head != NULL; head = head->snext)
        gpu_ft_job(g, head, stage, seq);
}

static void
gft_answered(struct gpu_dev *g, const struct gpu_job *j)
{
    struct gpu_ftrack *t;
    struct dev_vq_peek pk;

    if (!gft_flush(j) || (t = gft_find(g, j->hdr.fence_id)) == NULL)
        return;
    if (dev_virtio_queue_peek(&g->dev, 0, &pk) == 0)
        __atomic_store_n(&t->used_idx, pk.used_idx, __ATOMIC_RELEASE);
    gpu_ft_job(g, j, GFT_ANSWER, 0);
}

/* The scanout, the presenter and the jobs belong to the thread that has the device (run_word).  While no thread has it, g->lock keeps it that way: copy what a report says into g->stall
 * (the watchdog's own).  0: a thread has the device. */
static int
gft_state(struct gpu_dev *g)
{
    const struct gpu_scanout *sc = &g->sc;
    struct gpu_stall_state *s = &g->stall;
    int idle;

    lkl_host_hlock_lock(g->lock);
    idle = g->run_word == 0;
    if (idle) {
        s->connected = sc->connected;
        s->bound = sc->bound;
        s->pending_flush = sc->wait_head != NULL;
        s->writers = sc->wait_writers;
        s->infl_idx = sc->infl_idx;
        s->tl0_fence = sc->tl0_head != NULL ? sc->tl0_head->hdr.fence_id : 0;
        gpu_wl_stall_state(g, &s->wl);
    }
    lkl_host_hlock_unlock(g->lock);
    return idle;
}

static void
gft_report(struct gpu_dev *g, u64 fence, u32 img_seq, u32 used_idx, u32 stage, u64 age_ms, u64 total_ms, int state, u64 now)
{
    const struct gpu_stall_state *s = &g->stall;
    void *td = __atomic_load_n(&g->worker_td, __ATOMIC_ACQUIRE);
    int rs = lkl_host_thread_runstate != NULL && td != NULL ? lkl_host_thread_runstate(td) : -1;
    u64 hb = __atomic_load_n(&g->hb_ns, __ATOMIC_RELAXED);
    u64 pass_ms = hb && now > hb ? (now - hb) / 1000000ull : 0;

    lkl_printf("ps5: frame-stall fence=%llu img_seq=%u stage=%s age_ms=%llu total_ms=%llu\n", (unsigned long long)fence, img_seq, gft_name[stage],
               (unsigned long long)age_ms, (unsigned long long)total_ms);
    if (stage < GFT_ANSWER && !state) {
        lkl_printf("ps5: frame-stall fence=%llu blocked: a thread is at work on the device | lkl-gpu worker runstate=%d timed_kick_wait=%u last_pass_ms=%llu in_service=%d\n",
                   (unsigned long long)fence, rs, __atomic_load_n(&g->worker_wait, __ATOMIC_RELAXED), (unsigned long long)pass_ms, __atomic_load_n(&g->in_service, __ATOMIC_RELAXED));
        return;
    }
    switch (stage) {
    case GFT_RECV:
    case GFT_PRESENT:
        lkl_printf("ps5: frame-stall fence=%llu blocked: scanout connected=%d bound=%u pending_flush=%d writers=%d infl_idx=%d rb_state=%u | lkl-gpu worker runstate=%d timed_kick_wait=%u last_pass_ms=%llu in_service=%d\n",
                   (unsigned long long)fence, s->connected, s->bound, s->pending_flush, s->writers, s->infl_idx,
                   (u32)__atomic_load_n(&g->sc.rb_state, __ATOMIC_RELAXED), rs,
                   __atomic_load_n(&g->worker_wait, __ATOMIC_RELAXED), (unsigned long long)pass_ms, __atomic_load_n(&g->in_service, __ATOMIC_RELAXED));
        if (stage == GFT_PRESENT)
            gpu_wl_stall_print(&s->wl, now);
        break;
    case GFT_DONE:
        lkl_printf("ps5: frame-stall fence=%llu blocked: completion order tl0_head_fence=%llu (a flush behind an earlier unanswered fenced job of the device-wide timeline)\n",
                   (unsigned long long)fence, (unsigned long long)s->tl0_fence);
        break;
    case GFT_ANSWER: {
        struct dev_vq_peek pk;

        if (dev_virtio_queue_peek(&g->dev, 0, &pk) == 0)
            lkl_printf("ps5: frame-stall fence=%llu blocked: guest has not finished with the answer: ctrlq used_idx=%u (answer at %u) used_event=%u avail_idx=%u int_status=0x%x irq_unacked_ms=%llu irq=%d\n",
                       (unsigned long long)fence, pk.used_idx, used_idx, pk.used_event, pk.avail_idx, pk.int_status,
                       (unsigned long long)(pk.irq_pend_ns / 1000000ull), __atomic_load_n(&g->dev.irq, __ATOMIC_RELAXED));
        break;
    }
    }
}

static int
gft_watch(struct gpu_dev *g, u64 now)
{
    int guest = 0;
    u32 i;

    if (__atomic_load_n(&g->stopping, __ATOMIC_ACQUIRE) || lkl_host_is_dead())
        return 0;
    if (now == 0)
        now = lkl_mw_now();
    for (i = 0; i < GFT_SLOTS; i++) {
        struct gpu_ftrack *t = &g->ft[i];
        u64 fence = __atomic_load_n(&t->fence, __ATOMIC_ACQUIRE), recv, since;
        u32 stage, img_seq, used_idx;
        int state = 0;

        if (fence == 0)
            continue;
        stage = __atomic_load_n(&t->stage, __ATOMIC_ACQUIRE);
        recv = __atomic_load_n(&t->t_ns[GFT_RECV], __ATOMIC_ACQUIRE);
        since = __atomic_load_n(&t->t_ns[stage], __ATOMIC_ACQUIRE);
        img_seq = __atomic_load_n(&t->img_seq, __ATOMIC_ACQUIRE);
        used_idx = __atomic_load_n(&t->used_idx, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&t->fence, __ATOMIC_ACQUIRE) != fence)
            continue;                                   /* a newer frame took the record */
        if (t->seen_recv != recv) {
            t->seen_recv = recv;
            t->reported = 0;
        }
        if (t->reported & (1u << stage | 1u << GFT_FIN))
            continue;
        if (stage == GFT_ANSWER) {
            struct dev_vq_peek pk;

            if (dev_virtio_queue_peek(&g->dev, 0, &pk) == 0 && (u16)(pk.used_event - (u16)used_idx) < 0x8000u && pk.int_status == 0) {
                t->reported |= 1u << GFT_FIN;
                continue;
            }
        }
        if (now < since || now - since < GFT_STALL_NS)
            continue;
        if (stage < GFT_ANSWER && !(state = gft_state(g)) && now - since < 2u * GFT_STALL_NS)
            continue;                                   /* a thread has the device right now: ask again at the next tick */
        t->reported |= 1u << stage;
        gpu_ft_reports++;
        gpu_ft_last_stage = stage;
        gpu_ft_last_fence = fence;
        gft_report(g, fence, img_seq, used_idx, stage, (now - since) / 1000000ull, now > recv ? (now - recv) / 1000000ull : 0, state, now);
        if (stage == GFT_ANSWER)
            guest = 1;
    }
    return guest;
}

/* The sampler thread's entry: it (like lkl_dev_gpu_hold) may only touch the device between gpu_ft_users++ and --, and teardown unpublishes gpu_dev0 and waits for the users to leave before it frees the device. */
static unsigned gpu_ft_users;

int
lkl_gpu_frame_watch(u64 now)
{
    struct gpu_dev *g;
    int guest = 0;

    __atomic_add_fetch(&gpu_ft_users, 1, __ATOMIC_SEQ_CST);
    g = __atomic_load_n(&gpu_dev0, __ATOMIC_SEQ_CST);
    if (g != NULL)
        guest = gft_watch(g, now);
    __atomic_sub_fetch(&gpu_ft_users, 1, __ATOMIC_SEQ_CST);
    return guest;
}

/* Unpublish the device, then wait until no sampler call is inside it.  The wait has no bound on purpose: a timeout would let teardown free the device under a user.  The users run a few
 * hundred instructions and only g->lock, for a copy (gft_state), so they always leave. */
static void
gft_detach(void)
{
    __atomic_store_n(&gpu_dev0, NULL, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&gpu_ft_users, __ATOMIC_SEQ_CST) != 0)
        __builtin_ia32_pause();
}

/* The request is done: publish the used ring (never while the core is DEAD or the device stops: the guest is gone) and recycle the job. */
void
job_finish(struct gpu_dev *g, struct gpu_job *j, u32 used)
{
    struct dev_vreq *req = j->req;
    u32 ft_type = j->hdr.type;
    lkl_u64 ft_enq = j->ft_enq;

    if (!gpu_should_abort(g)) {
#if LKL_CORE_TEST
        j->completed = 1;
#endif
        GPIPE_RESULT(j);                           /* direct completions, including cursorq */
        GPU_PF_RESULT(j, 0);
        dev_virtio_req_complete(req, used);
        gft_answered(g, j);
        GPU_PF_DO({
            u64 t = gpu_pf_stamp();

            if (t) {
                gpu_pf_header(j, t);
                GPU_PF_REC(GPU_JOB_ANSWER, t, j->pf_id, j->pf_frame, used);
            }
            j->pf_answered = 1;
        });
        GPIPE_NOTIFIED(j);
    }
    GPIPE_JOB_DONE(g, j);
    gpu_ft_done(ft_type, ft_enq);
    job_put(g, j);
}

static void gpu_why_fill(struct gpu_dev *g, struct gpu_job *j, u32 type);

/* Write the response (header with the echoed fence, then the payload) and finish. */
void
job_resp(struct gpu_dev *g, struct gpu_job *j, u32 type, const void *payload, u32 plen)
{
    struct vgpu_hdr r;
    u32 w = 0;

    GPIPE_RESULT(j);
    GPU_PF_RESULT(j, type);
    dev_memset(&r, 0, sizeof(r));
    r.type = type;
    if (j->hdr.flags & VGPU_FLAG_FENCE) {
        r.flags = j->hdr.flags & (VGPU_FLAG_FENCE | VGPU_FLAG_INFO_RING_IDX);
        r.fence_id = j->hdr.fence_id;
        r.ctx_id = j->hdr.ctx_id;
        r.ring_idx = j->hdr.ring_idx;
    }
    if (type >= 0x1200u) {                          /* the reason (dev_gpu_why.h): the guest driver prints it, the host logged it */
        gpu_why_fill(g, j, type);
        r.pad[0] = j->why;
        r.pad[1] = j->why_lost;
    }
    if (j->hdr.type == VGPU_CMD_RESOURCE_FLUSH && (j->hdr.flags & VGPU_FLAG_FENCE)) {
        GPU_PF_POINT(GPU_FLUSH_FENCE_ANSWER, j->hdr.fence_id, j->pf_id,
                     gpu_pf_pair(j->hdr.flags, type));
        if (g->sc.boot_fences_logged < 8) {
            g->sc.boot_fences_logged++;
            lkl_printf("ps5: gpu boot flush fence id=%llu ctx=%u ring=%u flags=0x%x response=0x%x\n",
                       (unsigned long long)j->hdr.fence_id, j->hdr.ctx_id,
                       j->hdr.ring_idx, j->hdr.flags, type);
        }
    }
    if (j->in_bytes >= sizeof(r)) {
        w = jw(j, 0, &r, sizeof(r));
        if (plen != 0)
            w += jw(j, sizeof(r), payload, plen);
    }
    gpu_trace_response(g, j, type);
    if (type >= 0x1200u)
        GST_ADD(g, resp_err, 1);
    else
        GST_ADD(g, resp_ok, 1);
    job_finish(g, j, w);
}

/* ---- contexts and fence rings ---------------------------------------------------------------------------------------------------------------------- */

static struct gpu_ctx *
ctx_find(struct gpu_dev *g, u32 id)
{
    u32 i;

    if (id == 0)
        return NULL;
    for (i = 0; i < GPU_CTX_TABLE; i++)
        if (g->ctx[i].state != GC_FREE && g->ctx[i].id == id && !g->ctx[i].ending)
            return &g->ctx[i];
    return NULL;
}

/* An error answer names its reason: the one the command set (j->why), else the one its context implies.  A command of a context that is gone says so
 * and why it is gone (the context keeps the kind that took it until CTX_DESTROY). */
static void
gpu_why_fill(struct gpu_dev *g, struct gpu_job *j, u32 type)
{
    struct gpu_ctx *c = j->hdr.ctx_id != 0 ? ctx_find(g, j->hdr.ctx_id) : NULL;

    if (c != NULL && c->lost_why != GL_NONE) {
        j->why_lost = c->lost_why;
        if (j->why == GW_NONE)
            j->why = GW_CTX_NOT_LIVE;
    } else if (c == NULL && j->why == GW_NONE && j->hdr.ctx_id != 0 && type == VGPU_RESP_ERR_INVALID_CONTEXT_ID) {
        j->why = GW_CTX_UNKNOWN;
    }
}

/* The budget of the lines about a lost context and the submits it refuses: 8 per 10 s, the rest counted and reported with the next line that gets through. */
#define GPU_WHY_LINES 8u
#define GPU_WHY_WINDOW_MS 10000u
static int
gpu_why_take(struct gpu_dev *g, u32 *supp)
{
    u64 now = gpu_now_ms(), win = __atomic_load_n(&g->why_win_ms, __ATOMIC_RELAXED);

    if (win == 0 || now - win >= GPU_WHY_WINDOW_MS) {
        __atomic_store_n(&g->why_win_ms, now, __ATOMIC_RELAXED);
        __atomic_store_n(&g->why_win_n, 0, __ATOMIC_RELAXED);
    }
    if (__atomic_add_fetch(&g->why_win_n, 1, __ATOMIC_RELAXED) > GPU_WHY_LINES) {
        __atomic_add_fetch(&g->why_supp, 1, __ATOMIC_RELAXED);
        return 0;
    }
    *supp = __atomic_exchange_n(&g->why_supp, 0, __ATOMIC_RELAXED);
    return 1;
}

/* A SUBMIT_3D that is refused because its context is unknown or lost.  The first, second, fourth, eighth ... refusal of a context is logged (within the budget): a game that keeps
 * submitting to a dead context produces a handful of lines, not one per frame. */
static void
gpu_why_refused(struct gpu_dev *g, const struct gpu_job *j, const struct gpu_ctx *c)
{
    u32 supp = 0;

    if (c != NULL && (c->refused & (c->refused - 1u)) != 0)
        return;
    if (!gpu_why_take(g, &supp))
        return;
    if (c == NULL)
        lkl_printf("ps5: gpu SUBMIT_3D refused ctx=%u why=%s suppressed=%u\n", j->hdr.ctx_id, gpu_why_name(GW_CTX_UNKNOWN), supp);
    else
        lkl_printf("ps5: gpu SUBMIT_3D refused ctx=%u why=%s lost=%s origin=%s:%u refused=%u suppressed=%u\n", c->id, gpu_why_name(GW_CTX_NOT_LIVE),
                   gpu_lost_name(c->lost_why), c->lost_func != NULL ? c->lost_func : "?", c->lost_line, c->refused, supp);
}

static u32
ctx_slot(const struct gpu_dev *g, const struct gpu_ctx *c)
{
    return (u32)(c - g->ctx);
}

/* A context socket watches the active transaction's direction, or EOF when idle. */
static void
socket_watch_pause(struct gpu_dev *g, struct vt_conn *vc, int *armed, u32 *gen)
{
    if (*armed != 0) {
        if (*armed == LKL_KQ_ADD_WRITE_ONESHOT)
            (void)DK(kq_op)(dev_curthread(), LKL_KQ_DEL_WRITE, g->kq, vc->fd, NULL, NULL, 0, 0);
        else
            kq_del(g, vc->fd);
        *armed = 0;
        *gen = 0;                               /* any queued event for the old registration is stale */
    }
}

/* 0 or a FreeBSD errno (the registration failed: the caller loses the context). */
static int
socket_watch_arm(struct gpu_dev *g, struct vt_conn *vc, u32 kind, u32 slot, int *armed, u32 *watch_gen)
{
    u32 gen;
    int e, op = LKL_KQ_ADD_READ_ONESHOT;
    u64 cookie;

    if (vc->fd < 0 || *armed != 0)
        return 0;
    gen = gpu_next_gen(g);
    cookie = GPU_CK_MAKE(kind, slot, 0, gen);
    if (vt_fixed_writing(vc)) {
        if (!g->no_write_watch) {
            int r = DK(kq_op)(dev_curthread(), LKL_KQ_ADD_WRITE_ONESHOT, g->kq, vc->fd,
                             (void *)(unsigned long)cookie, NULL, 0, 0);

            if (r >= 0) {
                op = LKL_KQ_ADD_WRITE_ONESHOT;
                goto armed;
            }
            if (r != -GB_EINVAL && r != -GB_ENOSYS)
                return -r;
            g->no_write_watch = 1;
        }
        /* An older loader cannot wake a blocked writer. Keep the old TX
         * wait for this pairing only, starting at the exact unsent byte. */
        e = vt_fixed_send_step(g, vc, 1);
        if (e != 0)
            return e;
    }
    e = kq_add(g, vc->fd, cookie);
    if (e != 0)
        return e;
armed:
    *armed = op;
    *watch_gen = gen;
    return 0;
}

static void
watch_pause(struct gpu_dev *g, struct gpu_ctx *c)
{
    socket_watch_pause(g, &c->c, &c->watch_armed, &c->watch_gen);
}

static int
watch_arm(struct gpu_dev *g, struct gpu_ctx *c)
{
    return socket_watch_arm(g, &c->c, GPU_CK_SOCK, ctx_slot(g, c), &c->watch_armed, &c->watch_gen);
}

/* Append a job to its ring's FIFO (ascending seq) with the response it gets when the fence completes. */
static void
ring_append(struct gpu_dev *g, struct gpu_ring *r, struct gpu_job *j, u64 seq, u32 type, const void *payload, u32 plen)
{
    j->seq = seq;
    j->fence_ms = gpu_now_ms();
    j->resp_type = type;
    j->plen = plen;
    if (plen != 0)
        dev_memcpy(j->payload, payload, plen);
    j->next = NULL;
    if (r->tail != NULL)
        r->tail->next = j;
    else
        r->head = j;
    r->tail = j;
    GST_ADD(g, fences_pending, 1);
    gpu_pk32(&gpu_gx.pk_fences, GST_GET(g, fences_pending));
}

/* The early-signal hazard (docs/PS5_FENCE_TIMELINES.md "Per-file render timelines"): a fence WITHOUT ring info is on the guest's device-wide dma-fence context, and the stock driver signals every older fence of that context when
 * a newer one is answered.  Answering j while an older such fence of ANOTHER context is still pending (in a ring, or its stream still in flight) makes the guest signal that older fence before its work ran: its waiter (the
 * compositor sampling the client's buffer) reads a half-rendered frame.  Counted, never changed: a guest that gives every file its own fence context (ring info on every render fence) leaves this at 0. */
static int
fence_inverted(struct gpu_dev *g, const struct gpu_job *j)
{
    u32 ci, ri;

    for (ci = 0; ci < GPU_CTX_TABLE; ci++) {
        const struct gpu_ctx *o = &g->ctx[ci];

        if (o->state != GC_LIVE)
            continue;
        for (ri = 0; o->rings != NULL && ri < o->max_rings; ri++) {
            const struct gpu_job *h = o->rings[ri].head;

            if (h != NULL && h != j && (h->hdr.flags & VGPU_FLAG_FENCE) && !(h->hdr.flags & VGPU_FLAG_INFO_RING_IDX) && h->hdr.fence_id < j->hdr.fence_id)
                return 1;
        }
        if (o->vs.job != NULL && o->vs.job != j && o->vs.fenced && (o->vs.job->hdr.flags & VGPU_FLAG_FENCE) && !(o->vs.job->hdr.flags & VGPU_FLAG_INFO_RING_IDX) &&
            o->vs.job->hdr.fence_id < j->hdr.fence_id)
            return 1;
    }
    return 0;
}

static void
ring_complete_upto(struct gpu_dev *g, struct gpu_ctx *c, struct gpu_ring *r, u64 seq, u64 bell_tsc)
{
    struct gpu_job *j;

    (void)bell_tsc;
    while ((j = r->head) != NULL && j->seq <= seq) {
        r->head = j->next;
        if (r->head == NULL)
            r->tail = NULL;
        /* Other jobs held behind the same ring already had a result. */
        GPIPE_FENCE_DONE(j, j->pp_done != 0 ? j->pp_done : bell_tsc);
        GPU_PF_DO({
            u64 t = gpu_pf_stamp();

            if (t && !j->pf_result && r->pf_observed >= j->pf_wait_at)
                t = gpu_pf_start(r->pf_observed, t);
            gpu_pf_result(j, j->resp_type, t);
        });
        GST_SUB(g, fences_pending, 1);
        GST_ADD(g, fences_completed, 1);
        if (c->capset_id != GPU_CAPSET_ID && (j->hdr.flags & VGPU_FLAG_FENCE)) {
            if (j->hdr.flags & VGPU_FLAG_INFO_RING_IDX) {
                GPU_AS_NOTE(g, fence_ringinfo);
            } else {
                GPU_AS_NOTE(g, fence_legacy);
                if (fence_inverted(g, j))
                    GPU_AS_NOTE(g, fence_inv);
            }
        }
        /* A virgl ring-0 fence without INFO_RING_IDX is on the display
         * timeline too.  The renderer may finish before an older page flip,
         * but the guest must observe that flip's fence first.  Venus keeps
         * its existing per-ring completion behavior. */
        if (c->capset_id != GPU_CAPSET_ID &&
            !(j->hdr.flags & VGPU_FLAG_INFO_RING_IDX) &&
            sc_defer_fenced(g, j, j->resp_type, j->payload, j->plen))
            continue;
        job_resp(g, j, j->resp_type, j->payload, j->plen);
    }
    gpu_sc_fence_done(g);                         /* a pending scanout can now read the completed writer */
}

static int
ctx_fences_pending(const struct gpu_ctx *c)
{
    u32 i;

    for (i = 0; c->rings != NULL && i < c->max_rings; i++)
        if (c->rings[i].head != NULL)
            return 1;
    return 0;
}

/* The server proved that everything the context submitted has run: its pending fences are answered without their doorbells. */
static void
ctx_fences_done(struct gpu_dev *g, struct gpu_ctx *c)
{
    u32 i;

    for (i = 0; c->rings != NULL && i < c->max_rings; i++)
        if (c->rings[i].head != NULL)
            ring_complete_upto(g, c, &c->rings[i], ~0ull, 0);
}

/* Complete every pending fence of every ring with ERR_UNSPEC (the context is lost): Linux's fences signal, nothing hangs. */
static void
ctx_fail_fences(struct gpu_dev *g, struct gpu_ctx *c)
{
    u32 i;

    for (i = 0; c->rings != NULL && i < c->max_rings; i++) {
        struct gpu_ring *r = &c->rings[i];
        struct gpu_job *j;

        while ((j = r->head) != NULL) {
            r->head = j->next;
            if (r->head == NULL)
                r->tail = NULL;
            GST_SUB(g, fences_pending, 1);
            GST_ADD(g, fences_failed, 1);
            GPIPE_FENCE_FAIL(j);
            j->why = GW_FENCE_LOST;
            j->why_lost = c->lost_why;                   /* an ending context is not found by its id */
            job_resp(g, j, VGPU_RESP_ERR_UNSPEC, NULL, 0);
        }
    }
}

int
res_has_import(const struct gpu_res *r, u32 slot)
{
    return (r->imports[slot / 64u] & (1ull << (slot % 64u))) != 0;
}

static void
res_set_import(struct gpu_res *r, u32 slot)
{
    r->imports[slot / 64u] |= 1ull << (slot % 64u);
}

/* `slot` has just imported `r`: it now shares a resource with every other context that holds it.  The control queue is ordered and the stock guest relies on that between contexts (the Linux virtio-gpu
 * driver has no implicit cross-context sync in execbuffer: a buffer rendered by one process, copied by Xorg and sampled by KWin is ordered only by arrival at the host), so a job of one sharing context waits for the
 * other's pending SUBMIT_STATUS (handle_job). */
static void
ctx_share_note(struct gpu_dev *g, const struct gpu_res *r, u32 slot)
{
    u32 s;

    for (s = 0; s < GPU_CTX_TABLE; s++) {
        if (s == slot || !res_has_import(r, s))
            continue;
        g->ctx[slot].share[s / 64u] |= 1ull << (s % 64u);
        g->ctx[s].share[slot / 64u] |= 1ull << (slot % 64u);
    }
}

/* The context slot is released: it shares nothing any more. */
static void
ctx_share_clear(struct gpu_dev *g, u32 slot)
{
    u32 s;

    for (s = 0; s < GPU_CTX_TABLE; s++)
        g->ctx[s].share[slot / 64u] &= ~(1ull << (slot % 64u));
    for (s = 0; s < GPU_CTX_TABLE / 64u; s++)
        g->ctx[slot].share[s] = 0;
}

static void
res_clear_import(struct gpu_res *r, u32 slot)
{
    r->imports[slot / 64u] &= ~(1ull << (slot % 64u));
}

/* The server dropped every resource this context had imported when its connection ended: forget them (blob slots are scanned: the table is small and this is a rare event). */
static void
res_forget_imports(struct gpu_dev *g, struct gpu_ctx *c)
{
    u32 i, slot = ctx_slot(g, c);

    for (i = 0; i < GPU_RES_MAX; i++)
        g->res[i].wants[slot / 64u] &= ~(1ull << (slot % 64u));
    for (i = 0; i < GPU_RES_MAX; i++)
        if (g->res[i].state != GR_FREE && res_has_import(&g->res[i], slot)) {
            res_clear_import(&g->res[i], slot);
            if (g->res[i].kind == GRK_BLOB)
                GST_SUB(g, imports_live, 1);
        }
}

/* Release everything a context holds (not its table entry): doorbells, socket, rings.  Pending fences complete with ERR_UNSPEC unless the device is stopping. */
static void job_err(struct gpu_dev *g, struct gpu_job *j, u32 type);
static void job_fail(struct gpu_dev *g, struct gpu_job *j, u32 type, u8 why);
static void vs_pending_set(struct gpu_dev *g, struct gpu_ctx *c);
static void blob_pages_end(struct gpu_ctx *c, int uncertain);
static void vs_pending_clear(struct gpu_dev *g, struct gpu_ctx *c);
static void ctx_replay_deferred(struct gpu_dev *g, struct gpu_ctx *c);
static void ctx_replay_all(struct gpu_dev *g, struct gpu_ctx *c);
static int lifetime_job(const struct gpu_job *j);
static struct gpu_res *res_find(struct gpu_dev *g, u32 id);
static void virgl_attach_finish(struct gpu_dev *g, struct gpu_job *j, struct gpu_ctx *c, struct gpu_res *r, int e, u32 status);
static void retire_connection_lost(struct gpu_dev *g, struct gpu_ctx *c);
static void retire_resume(struct gpu_dev *g);
static void retire_poke(struct gpu_dev *g, struct gpu_ctx *c);
static void retire_start_job(struct gpu_dev *g, struct gpu_job *j, struct gpu_res *r,
                             struct gpu_ctx *c, u32 kind);
static void backing_want_next(struct gpu_dev *g);
static void ctx_free(struct gpu_dev *g, struct gpu_ctx *c);
static void virgl_stage_clear(struct gpu_dev *g, struct gpu_ctx *c);
static void virgl_stage_resume(struct gpu_dev *g, struct gpu_ctx *c);
static int virgl_stage_arm(struct gpu_dev *g, struct gpu_ctx *c);

/* A guest-page blob's RESOURCE_UNREF for a connection that owes a reply: it goes out once the connection is free (ctx_unref_flush).  0 or GB_ENOMEM. */
static int
ctx_unref_defer(struct gpu_ctx *c, u32 srv_id)
{
    if (c->nunref == c->unref_cap) {
        const u32 cap = c->unref_cap != 0 ? c->unref_cap * 2u : 16u;
        u32 *ids = dev_alloc(cap * sizeof(*ids));

        if (ids == NULL)
            return GB_ENOMEM;
        if (c->nunref != 0)
            dev_memcpy(ids, c->unref_ids, c->nunref * sizeof(*ids));
        dev_free(c->unref_ids);
        c->unref_ids = ids;
        c->unref_cap = cap;
    }
    c->unref_ids[c->nunref++] = srv_id;
    return 0;
}

/* The connection is inside an exchange (a reply owed, a chunked BLOB_PAGES between two chunks, a ring wait): nothing else may go out on it now. */
static int
ctx_wire_taken(const struct gpu_ctx *c)
{
    return vt_fixed_active(&c->c) || c->blob.job != NULL || c->pending_wait_ring != 0;
}

/* The context's connection owes a reply, its stream is held for the guest's CPU backing, or it waits for a staged transfer to run: its later jobs (and the jobs that must follow them) wait. */
static int
ctx_busy(const struct gpu_ctx *c)
{
    return vt_fixed_active(&c->c) || c->vs.hold_res != 0 || c->vs.stage != VS_STAGE_NONE;
}

/* Jobs that arrived earlier than a new one may be parked behind a context: one is busy, or a job is inside a call that gave the device away (gpu_hold). */
static u32
gpu_vs_busy(struct gpu_dev *g)
{
    return __atomic_load_n(&g->vs_pending, __ATOMIC_ACQUIRE) | g->vs_held | g->vs_staged | g->dq_rests | (g->holds != NULL);
}

/* The context's queue counts for the jobs that come later: it is busy, or jobs wait in the queue.  (A context that is not busy with jobs in its queue is between two steps of the transaction they wait for,
 * in a call that gave the device away: its end replays them, ctx_reply_resumed.) */
static int
ctx_queued(const struct gpu_ctx *c)
{
    return ctx_busy(c) || c->dq_head != NULL;
}

static void
ctx_release(struct gpu_dev *g, struct gpu_ctx *c)
{
    u32 i;

    GPU_RT('X', c->id, 0, 0);
    retire_connection_lost(g, c);
    res_forget_imports(g, c);
    ctx_share_clear(g, ctx_slot(g, c));
    c->watch_armed = 0;                         /* closing the socket drops the registration */
    vs_pending_clear(g, c);
    virgl_stage_clear(g, c);                    /* a staged transfer's wait: its doorbell goes */
    dev_free(c->unref_ids);                     /* the server drops the connection's resources with it */
    c->unref_ids = NULL;
    c->nunref = c->unref_cap = 0;
    g->res_promised -= c->tickets;              /* what it announced fails from now on */
    c->tickets = 0;
    if (c->vs.hold_res != 0) {                  /* held for CPU backing: no longer */
        c->vs.hold_res = 0;
        g->vs_held--;
        backing_want_next(g);
    }
    if (c->vs.job != NULL) {                    /* a SUBMIT_3D that waited for its status: the context is gone, the guest's submit fails */
        struct gpu_job *vj = c->vs.job;

        c->vs.job = NULL;
        if (c->vs.heap)
            dev_free(c->vs.seg);
        c->vs.seg = NULL;
        c->vs.heap = 0;
        if (__atomic_load_n(&g->stopping, __ATOMIC_ACQUIRE))
            job_put(g, vj);
        else
            job_fail(g, vj, VGPU_RESP_ERR_UNSPEC, GW_PENDING_LOST);
        while (c->vs.nmore != 0) {                  /* the jobs that went out in the same submit */
            vj = c->vs.more[--c->vs.nmore];
            if (__atomic_load_n(&g->stopping, __ATOMIC_ACQUIRE))
                job_put(g, vj);
            else
                job_fail(g, vj, VGPU_RESP_ERR_UNSPEC, GW_PENDING_LOST);
        }
    }
    if (c->attach_job != NULL) {
        struct gpu_job *j = c->attach_job;

        c->attach_job = NULL;
        c->attach_import = 0;
        g->pending_attaches--;
        if (__atomic_load_n(&g->stopping, __ATOMIC_ACQUIRE))
            job_put(g, j);
        else
            job_fail(g, j, VGPU_RESP_ERR_UNSPEC, GW_PENDING_LOST);
    }
    if (c->blob.job != NULL) {
        struct gpu_job *j = c->blob.job;

        gpu_res_put(g, c->blob.res);
        if (c->blob.runs != NULL)
            blob_pages_end(c, 1);                /* a guest-page blob in flight: whether the server mapped its pages is unknown */
        c->blob.job = NULL;
        g->pending_blobs--;
        if (__atomic_load_n(&g->stopping, __ATOMIC_ACQUIRE))
            job_put(g, j);
        else
            job_fail(g, j, VGPU_RESP_ERR_UNSPEC, GW_PENDING_LOST);
    }
    if (c->pending_wait_ring != 0) {
        c->pending_wait_ring = 0;
        g->pending_sync_waits--;
    }
    GPU_PF_DO(for (u64 mask = c->rewait_rings; mask != 0; mask &= mask - 1) {
        struct gpu_ring *r = &c->rings[__builtin_ctzll(mask)];

        if (r->head != NULL)
            GPU_PF_SPAN(GPU_BELL_REWAIT, r->pf_rewait_at, r->head->pf_id,
                        gpu_pf_pair(c->id, r->sync_id), r->head->seq);
    });
    c->rewait_rings = 0;
    if (c->dq_head != NULL) {                   /* jobs that waited for it: handled again, they find a lost context and fail like any other job of one */
        if (__atomic_load_n(&g->stopping, __ATOMIC_ACQUIRE)) {
            struct gpu_job *dj;

            while ((dj = c->dq_head) != NULL) {
                c->dq_head = dj->next;
                g->parked_lifetimes -= lifetime_job(dj);
                g->parked_binds -= dj->hdr.type == VGPU_CMD_SET_SCANOUT_BLOB;
                g->parked_creates -= dj->hdr.type == VGPU_CMD_RESOURCE_CREATE_BLOB;
                job_put(g, dj);
            }
            c->dq_tail = NULL;
            g->dq_rests -= c->dq_rest;
            c->dq_rest = 0;
        } else {
            ctx_replay_all(g, c);
        }
    }
    for (i = 0; c->rings != NULL && i < c->max_rings; i++) {
        if (c->rings[i].bell_fd >= 0)
            vt_fd_close(g, c->rings[i].bell_fd);
        c->rings[i].bell_fd = -1;
        c->rings[i].bell_gen = 0;
    }
    if (c->rings != NULL) {
        struct gpu_job *j;

        if (__atomic_load_n(&g->stopping, __ATOMIC_ACQUIRE)) {  /* the guest is gone: drop the jobs without completing them */
            for (i = 0; i < c->max_rings; i++)
                while ((j = c->rings[i].head) != NULL) {
                    c->rings[i].head = j->next;
                    GST_SUB(g, fences_pending, 1);
                    job_put(g, j);
                }
        } else {
            ctx_fail_fences(g, c);
        }
        dev_free(c->rings);
        c->rings = NULL;
    }
    gpu_sc_fence_done(g);                         /* a lost writer must not strand its earlier flush */
    c->max_rings = 0;
    vt_close(g, &c->c);
}

#if LKL_TARGET_GPU_CTX_TRACE
void
gpu_io_err_note(struct gpu_dev *g, const char *file, unsigned line)
{
    static u32 n;
    u32 k = __atomic_add_fetch(&n, 1, __ATOMIC_RELAXED);
    const char *b = file;
    const char *p;

    (void)g;
    for (p = file; *p != '\0'; p++)
        if (*p == '/')
            b = p + 1;
    if (k <= 64u)
        lkl_printf("ps5: gpu io_error #%u at %s:%u\n", (unsigned)k, b, line);
}
#endif

/* A live context is lost: the server went away, broke the protocol or timed out.  The counters move before the pending fences complete: whoever sees a
 * failed fence also sees the context lost.  `why` (GL_*) is the kind and the call site names the rest: both go into the host line and, with every answer
 * the context's commands fail with from now on, into the response header (dev_gpu_why.h). */
static void
ctx_lose_at(struct gpu_dev *g, struct gpu_ctx *c, unsigned why, const char *func, u32 line)
{
    u32 supp = 0;

    if (c->state != GC_LIVE)
        return;
    if (c->c.held) {                                /* another thread is in a call on the connection: the worker loop applies the loss when it is done */
        if (c->lose_later == 0)
            c->lose_later = (u8)(why + 1u);
        g->lose_pending = 1;
        return;
    }
    c->lost_why = (u8)why;
    c->lost_func = func;
    c->lost_line = line;
    if (gpu_why_take(g, &supp))
#if LKL_TARGET_GPU_CTX_TRACE
        lkl_printf("ps5: gpu ctx LOST id=%u cap=%u origin=%s:%u why=%s wire=0x%x phase=%s err=%d fences_pending=%llu live=%llu suppressed=%u\n",
                   c->id, c->capset_id, func, line, gpu_lost_name(why), c->c.trace_cmd,
                   c->c.trace_phase != NULL ? c->c.trace_phase : "no-wire-error", c->c.trace_error,
                   (unsigned long long)GST_GET(g, fences_pending), (unsigned long long)GST_GET(g, ctx_live), supp);
#else
        lkl_printf("ps5: gpu ctx LOST id=%u cap=%u origin=%s:%u why=%s fences_pending=%llu live=%llu suppressed=%u\n",
                   c->id, c->capset_id, func, line, gpu_lost_name(why),
                   (unsigned long long)GST_GET(g, fences_pending), (unsigned long long)GST_GET(g, ctx_live), supp);
#endif
    c->state = GC_LOST;
    GST_SUB(g, ctx_live, 1);
    GST_ADD(g, ctx_lost_live, 1);
    GST_ADD(g, ctx_lost, 1);
    ctx_release(g, c);
}
#define ctx_lose(g, c, why) ctx_lose_at((g), (c), (why), __func__, __LINE__)

/* CTX_DESTROY / teardown: the entry becomes free. */
static void
ctx_free(struct gpu_dev *g, struct gpu_ctx *c)
{
    g->ctx_ending -= c->ending;
    if (c->state == GC_LIVE) {
        GST_SUB(g, ctx_live, 1);
        if (!ctx_fences_pending(c))
            gpu_sc_writer_done(g, ctx_slot(g, c), c->gen);
        c->lost_why = GL_DESTROYED;                 /* the commands still waiting fail with this reason */
        ctx_release(g, c);
    } else if (c->state == GC_LOST) {
        GST_SUB(g, ctx_lost_live, 1);
        if (c->refused != 0) {                      /* the summary of what the guest kept submitting to the lost context */
            u32 supp = 0;

            if (gpu_why_take(g, &supp))
                lkl_printf("ps5: gpu ctx destroyed id=%u cap=%u after loss lost=%s origin=%s:%u refused_submits=%u suppressed=%u\n", c->id, c->capset_id,
                           gpu_lost_name(c->lost_why), c->lost_func != NULL ? c->lost_func : "?", c->lost_line, c->refused, supp);
        }
    }
    dev_memset(c, 0, sizeof(*c));
    c->c.fd = -1;
    c->state = GC_FREE;
}

/* Destroyed contexts whose last fence has been answered, or whose server is gone (their fences failed with that loss), are freed.  Freeing one earlier would fail fences whose work the
 * server still runs: the program's last frame, which the desktop is about to show. */
static void
ctx_endings(struct gpu_dev *g)
{
    u32 i;

    for (i = 0; g->ctx_ending != 0 && i < GPU_CTX_TABLE; i++) {
        struct gpu_ctx *c = &g->ctx[i];

        if (!c->ending || (c->state == GC_LIVE && (vt_busy(&c->c) || ctx_fences_pending(c))))
            continue;
        ctx_free(g, c);
        GST_ADD(g, ctx_destroyed, 1);
    }
}

#if LKL_PF
static void
gpu_pf_rewait_start(struct gpu_ctx *c, u32 ring)
{
    struct gpu_ring *r = &c->rings[ring];

    if ((c->rewait_rings & (1ull << ring)) != 0)
        return;
    r->pf_rewait_at = gpu_pf_stamp();
    if (r->pf_rewait_at)
        GPU_PF_REC(GPU_BELL_REWAIT_BEGIN, r->pf_rewait_at, r->head->pf_id,
                   gpu_pf_pair(c->id, r->sync_id), r->head->seq);
}
#endif

/* Receive the fd, then arm the fence. Neither event alone proves the
 * other happened, and unrelated contexts can use the worker in between. */
static int ring_wait(struct gpu_dev *g, struct gpu_ctx *c, u32 ring);

static int
ring_wait_progress(struct gpu_dev *g, struct gpu_ctx *c)
{
    u32 ring = c->pending_wait_ring - 1u;
    struct gpu_ring *r = &c->rings[ring];
    int fd, e;
    u32 gen;

    if (c->c.fixed.tx[1] == VT_CMD_SYNC_READ) {     /* the sync's current value: every fence it already covers completes now, then the wait goes on for the oldest that is left */
        u64 value;

        e = vt_sync_read_step(g, &c->c, &value);
        if (e != 0)
            return e;
        c->pending_wait_ring = 0;
        g->pending_sync_waits--;
        vs_pending_clear(g, c);
        ring_complete_upto(g, c, r, value, 0);
        return ring_wait(g, c, ring);
    }
    e = vt_sync_wait_step(g, &c->c, &fd);
    if (e != 0)
        return e;
    GPU_PF_SPAN(GPU_BELL_FD, r->pf_wait_at, r->head->pf_id, gpu_pf_pair(c->id, r->sync_id), r->bell_seq);
    gen = gpu_next_gen(g);
    r->bell_fd = fd;
    r->bell_gen = gen;
    e = kq_add(g, fd, GPU_CK_MAKE(GPU_CK_BELL, ctx_slot(g, c), ring, gen));
    if (e != 0)
        return e;
    GPU_PF_POINT(GPU_BELL_ARM, GPU_CK_MAKE(GPU_CK_BELL, ctx_slot(g, c), ring, gen),
                 gpu_pf_pair(c->id, r->sync_id), r->bell_seq);
    GST_ADD(g, waits_armed, 1);
    c->pending_wait_ring = 0;
    g->pending_sync_waits--;
    vs_pending_clear(g, c);
    return 0;
}

/* Wait for the oldest fence, not the newest: later work can depend on
 * the guest waking up for the first fence. The caller owns the watch. */
static int
ring_wait(struct gpu_dev *g, struct gpu_ctx *c, u32 ring)
{
    struct gpu_ring *r = &c->rings[ring];
    int e;

    if (r->bell_fd >= 0 || r->head == NULL)
        return 0;
    if (vt_fixed_active(&c->c)) {
        GPU_PF_DO(gpu_pf_rewait_start(c, ring));
        c->rewait_rings |= 1ull << ring;
        return 0;
    }
    r->bell_seq = r->head->seq;
    GPU_PF_DO(r->pf_wait_at = gpu_pf_stamp();
        if (r->pf_wait_at) GPU_PF_REC(GPU_BELL_WAIT, r->pf_wait_at, r->head->pf_id,
                         gpu_pf_pair(c->id, r->sync_id), r->bell_seq));
    GPU_PF_DO(c->c.pf_job = r->head->pf_id);
    e = vt_sync_wait_start(g, &c->c, r->sync_id, r->bell_seq);
    GPU_PF_DO(c->c.pf_job = 0);
    if (e != 0)
        return e;
    c->pending_wait_ring = ring + 1u;
    g->pending_sync_waits++;
    vs_pending_set(g, c);
    e = ring_wait_progress(g, c);
    return e == GB_EAGAIN ? 0 : e;
}

/* The doorbell of the oldest fence fired.  With two or more fences still pending behind it, ask for the sync's current value (one round trip) instead of waiting for each
 * of them in turn (one round trip each): everything it already covers completes at once.  The wait stays on the oldest fence that is left. */
u32 gpu_sync_read = 1;

static int
ring_catch_up(struct gpu_dev *g, struct gpu_ctx *c, u32 ring)
{
    struct gpu_ring *r = &c->rings[ring];
    int e;

    if (!__atomic_load_n(&gpu_sync_read, __ATOMIC_RELAXED) || r->head == NULL || r->head->next == NULL || r->bell_fd >= 0 || vt_busy(&c->c))
        return ring_wait(g, c, ring);
    r->bell_seq = r->head->seq;
    e = vt_sync_read_start(g, &c->c, r->sync_id);
    if (e != 0)
        return e;
    c->pending_wait_ring = ring + 1u;
    g->pending_sync_waits++;
    vs_pending_set(g, c);
    e = ring_wait_progress(g, c);
    return e == GB_EAGAIN ? 0 : e;
}

/* ---- capset cache ------------------------------------------------------------------------------------------------------------------------------ */

/* Cache Venus at BOOT.  Host virgl is an explicit opt-in: without that flag,
 * do not query 1/2, preserving the Venus-only device and handshake bytes. */
/* The guest's pool: config lkl_pool_chunks_wanted is the server's newest POOL_SUBSCRIBE answer (docs/PS5_GPU_GUEST_MEMORY.md); every answer after BOOT raises LKL_EVENT_POOL, also an unchanged
 * one (the server repeats it while its arena holds fewer or more chunks than wanted: the guest tries again). */
static void
pool_wanted_set(struct gpu_dev *g, u32 wanted, int notify)
{
    u32 *cfg = (u32 *)&g->config[GPU_CFG_POOL_WANTED];

    if (wanted > GPU_POOL_MAX)
        wanted = GPU_POOL_MAX;
    __atomic_store_n(cfg, wanted, __ATOMIC_RELEASE);
    if (notify)
        gpu_cfg_event(g, VGPU_EVENT_LKL_POOL);
}

static int mem_conn_get(struct gpu_dev *g);

/* The connection that read the BOOT capsets becomes the pool subscription (it is used for nothing else after POOL_SUBSCRIBE). */
static int
pool_sub_open(struct gpu_dev *g, struct vt_conn *c)
{
    u32 wanted = 0;
    int e = vt_pool_subscribe(g, c, &wanted);

    if (e != 0) {
        vt_close(g, c);
        return e;
    }
    dev_memcpy(&g->pool_sub, c, sizeof(g->pool_sub));
    e = socket_watch_arm(g, &g->pool_sub, GPU_CK_POOL, 0, &g->pool_sub_armed, &g->pool_sub_gen);
    if (e != 0) {
        vt_close(g, &g->pool_sub);
        return e;
    }
    pool_wanted_set(g, wanted, 0);
    return 0;
}

/* The server's capsets.  BOOT (refresh 0): the server must offer guest memory (VT_PARAM_GUEST_GPU), the Venus capset is cached if it is offered already (the PS5's server offers none before
 * SET_LIMITS) and the pool subscription opened (its first answer is in the config before the guest's driver probes).  LKL_SET_LIMITS (refresh 1): the guest has given its pool chunks and
 * limits, so the server's devices can exist now: the Venus capset is read again, now mandatory, and, with the BOOT opt-in, the virgl capsets and the zero-copy gate (in-place backing, scanout
 * export) run; a gate that fails refuses the SET_LIMITS. */
static int
capset_fetch(struct gpu_dev *g, int refresh)
{
    struct vt_conn boot, *cp = &boot;
    u8 buf[GPU_CAPSET_MAX];
    u32 len = 0, vl[2] = { 0, 0 }, i;
    int e;

    if (refresh) {                                  /* SET_LIMITS: on the server-global requests' connection */
        cp = &g->mem_conn;
        e = mem_conn_get(g);
    } else {
        e = vt_connect(g, cp);
        if (e != 0) {
            GST_ADD(g, connect_failures, 1);
            return e;
        }
        GST_ADD(g, connects, 1);
        e = vt_handshake(g, cp);
    }
#define c (*cp)
    if (e == 0)
        e = vt_probe_guest_gpu(g, &c);             /* no server without guest memory */
    if (e == 0 && refresh) {                       /* a Vulkan server's ability: virgl or not */
        int tickets, programs;

        e = vt_probe_blob_tickets(g, &c, &tickets);
        if (e == 0)
            e = vt_probe_program(g, &c, &programs);
        if (e == 0) {
            g->blob_tickets = tickets;
            g->programs = programs;
        }
    }
    if (e == 0) {
        e = vt_get_capset_id(g, &c, GPU_CAPSET_ID, buf, sizeof(buf), &len);
        if (e == GB_ENOENT)
            e = refresh ? GB_EPROTO : 0;           /* not offered: `len` stays 0 */
    }
    if (e == 0 && refresh && (g->cfg.flags & LKL_GPU_F_VIRGL) != 0)
        c.probe_deadline_ms = gpu_now_ms() + GPU_VIRGL_PROBE_MS;
    for (i = 0; e == 0 && c.probe_deadline_ms != 0 && i < 2; i++) {
        int x = vt_get_capset_id(g, &c, i + 1, g->virgl_capset[i], sizeof(g->virgl_capset[i]), &vl[i]);

        if (x != 0) {
            /* Virgl is optional, even with the BOOT opt-in. A Venus-only
             * gpud may close or not answer unknown capset queries; discard
             * this socket but publish the already validated Venus bytes. */
            vl[0] = vl[1] = 0;
            vt_close(g, &c);
            break;
        }
    }
    if (e == 0 && vl[0] >= 300 && vl[1] >= vl[0]) {
        e = vt_probe_retirement(g, &c);          /* refuse an unprovable VirGL peer before publishing its capsets */
        if (e == 0)
            e = vt_probe_retire_list(g, &c, &g->retire_lists);
        if (e == 0)
            e = vt_probe_retire_lost(g, &c, &g->retire_lost);
    }
    if (e == 0 && vl[0] >= 300 && vl[1] >= vl[0] && !__atomic_load_n(&gpu_staging, __ATOMIC_RELAXED)) {
        /* Zero-copy target: virgl is offered to the guest only when the server can map guest RAM in place (and, with zero-copy presentation, export its scanout image).  The server's answer
         * becomes valid only after its own start-up checks: wait here (bounded) so the guest never meets a server that says no later (no silent llvmpipe guest). */
        u64 deadline = gpu_now_ms() + __atomic_load_n(&gpu_virgl_gate_ms, __ATOMIC_RELAXED);
        int ok = 0, ok2 = 1;
        int x = 0;

        for (;;) {
            lkl_u32 w = 0;

            c.probe_deadline_ms = gpu_now_ms() + GPU_VIRGL_PROBE_MS;
            x = vt_probe_runs(g, &c, &ok);
            if (x == 0 && ok && __atomic_load_n(&gpu_zc_present, __ATOMIC_RELAXED))
                x = vt_probe_scanout(g, &c, &ok2);
            if (x != 0 || (ok && ok2) || gpu_now_ms() >= deadline)
                break;
            {
                const int away = c.hold != NULL && gpu_yield(g, c.hold);

                (void)lkl_host_wait_ms_teardown(&w, 0, 100);
                if (away)
                    gpu_resume(g);
            }
        }
        if (x != 0 || !ok || !ok2) {
            lkl_printf("ps5: gpu virgl: the server did not become ready for zero-copy (in-place backing %d, scanout export %d, err %d) within %u ms: virgl refused\n", ok, ok2, x, (unsigned)__atomic_load_n(&gpu_virgl_gate_ms, __ATOMIC_RELAXED));
            e = x != 0 ? x : GB_EPROTO;
        }
    }
    c.probe_deadline_ms = 0;
#undef c
    if (refresh ? e != 0 : (e != 0 || g->pool_sub.fd >= 0))
        vt_close(g, cp);
    if (e == 0 && (refresh || __atomic_load_n(&g->capset_len, __ATOMIC_ACQUIRE) == 0)) {
        dev_memcpy(g->capset, buf, len);
        __atomic_store_n(&g->capset_len, len, __ATOMIC_RELEASE);
        __atomic_store_n(&gpu_st.capset_size, len, __ATOMIC_RELEASE);
        /* vrend's v1 capability block has a 300-byte common prefix;
         * v2 extends v1. Do not advertise truncated replies to Mesa. */
        if (vl[0] >= 300 && vl[1] >= vl[0]) {
            for (i = 0; i < 2; i++) {
                g->virgl_capset_len[i] = vl[i];
            }
#ifdef LKL_SMP
            __atomic_store_n(&g->config[12], 3, __ATOMIC_RELEASE);
#else
            g->config[12] = 3;
#endif
        }
    }
    if (e == 0 && !refresh && g->pool_sub.fd < 0)
        e = pool_sub_open(g, cp);                   /* its first answer is in the config before the guest's driver probes */
    if (e == 0 && refresh && g->pool_sub.fd < 0) {  /* the subscription was lost with a server that went away: a new one */
        e = vt_connect(g, &boot);
        if (e == 0)
            e = vt_handshake(g, &boot);
        if (e == 0)
            e = pool_sub_open(g, &boot);
        else
            vt_close(g, &boot);
    }
    return e;
}

static int
capset_ensure(struct gpu_dev *g)
{
    int e;

    if (__atomic_load_n(&g->capset_len, __ATOMIC_ACQUIRE) != 0)
        return 0;
    e = capset_fetch(g, 0);
    return e == 0 && __atomic_load_n(&g->capset_len, __ATOMIC_ACQUIRE) == 0 ? GB_ENOENT : e;
}

/* ---- request handlers ------------------------------------------------------------------------------------------------------------------------------- */

/* The response of a command: a fenced command behind pending fences of its ring is held until they complete (fence ids of a ring never complete out of order). */
static void
job_reply(struct gpu_dev *g, struct gpu_job *j, u32 type, const void *payload, u32 plen)
{
    GPIPE_RESULT(j);
    GPU_PF_RESULT(j, type);
    if ((j->hdr.flags & VGPU_FLAG_FENCE) && !(j->hdr.flags & VGPU_FLAG_INFO_RING_IDX) && plen <= sizeof(j->payload) && sc_defer_fenced(g, j, type, payload, plen))
        return;                                     /* behind a fenced flush still waiting for its frame: the driver signals every smaller fence of the timeline */
    if ((j->hdr.flags & VGPU_FLAG_FENCE) && plen <= sizeof(j->payload)) {
        struct gpu_ctx *c = ctx_find(g, j->hdr.ctx_id);
        u32 ring = (j->hdr.flags & VGPU_FLAG_INFO_RING_IDX) ? j->hdr.ring_idx : 0;

        if (c != NULL && c->state == GC_LIVE && ring < c->max_rings && c->rings[ring].head != NULL) {
            GPU_PF_WAIT(j, GPF_WAIT_RING_ORDER, c->rings[ring].seq_sub);
            ring_append(g, &c->rings[ring], j, c->rings[ring].seq_sub, type, payload, plen);
            return;
        }
    }
    job_resp(g, j, type, payload, plen);
}

static void
job_err(struct gpu_dev *g, struct gpu_job *j, u32 type)
{
    job_reply(g, j, type, NULL, 0);
}

/* An error answer with the reason the command itself failed (dev_gpu_why.h GW_*); what took the context, if it is gone, is added from the context. */
static void
job_fail(struct gpu_dev *g, struct gpu_job *j, u32 type, u8 why)
{
    j->why = why;
    job_err(g, j, type);
}

static void
do_capset_info(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_get_capset_info cmd;
    struct { u32 id, max_version, max_size, pad; } ri;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd) || cmd.capset_index >= g->config[12]) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    if (capset_ensure(g) != 0) {
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    ri.id = cmd.capset_index == 0 ? GPU_CAPSET_ID : cmd.capset_index;
    ri.max_version = ri.id == GPU_CAPSET_ID ? 0 : (ri.id == 1 ? 1 : 2);
    ri.max_size = ri.id == GPU_CAPSET_ID ? __atomic_load_n(&g->capset_len, __ATOMIC_ACQUIRE) : g->virgl_capset_len[ri.id - 1];
    ri.pad = 0;
    job_reply(g, j, VGPU_RESP_OK_CAPSET_INFO, &ri, sizeof(ri));
}

static void
do_capset(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_get_capset cmd;
    u32 w = 0;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd) ||
        (cmd.capset_id != GPU_CAPSET_ID && (cmd.capset_id < 1 || cmd.capset_id > 2 || g->config[12] != 3)) ||
        cmd.capset_version > (cmd.capset_id == GPU_CAPSET_ID ? 0u : (cmd.capset_id == 1 ? 1u : 2u))) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    if (capset_ensure(g) != 0) {
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    /* header + the cached bytes (truncated to the writable space) */
    GPIPE_RESULT(j);
    {
        struct vgpu_hdr r;

        dev_memset(&r, 0, sizeof(r));
        r.type = VGPU_RESP_OK_CAPSET;
        if (j->hdr.flags & VGPU_FLAG_FENCE) {
            r.flags = j->hdr.flags & (VGPU_FLAG_FENCE | VGPU_FLAG_INFO_RING_IDX);
            r.fence_id = j->hdr.fence_id;
            r.ctx_id = j->hdr.ctx_id;
            r.ring_idx = j->hdr.ring_idx;
        }
        if (j->in_bytes >= sizeof(r)) {
            w = jw(j, 0, &r, sizeof(r));
            if (cmd.capset_id == GPU_CAPSET_ID)
                w += jw(j, sizeof(r), g->capset, __atomic_load_n(&g->capset_len, __ATOMIC_ACQUIRE));
            else
                w += jw(j, sizeof(r), g->virgl_capset[cmd.capset_id - 1], g->virgl_capset_len[cmd.capset_id - 1]);
        }
    }
    GST_ADD(g, resp_ok, 1);
    job_finish(g, j, w);
}

u32 gpu_edid_enable = LKL_GPU_EDID;
#include "dev_gpu_edid.inc"

/* GET_EDID {hdr, scanout, padding} -> OK_EDID {hdr, size, padding, edid[1024]}: the generated EDID of the scanout's CURRENT mode (cfg_w x cfg_h; the presenter's configure / lkl_dev_gpu_display change it and raise the
 * DISPLAY event, after which the Linux driver asks again).  Only a device that offers VIRTIO_GPU_F_EDID answers: otherwise (no scanout, the feature off) the legacy ERR_UNSPEC. */
static void
do_edid(struct gpu_dev *g, struct gpu_job *j)
{
    struct { struct vgpu_hdr h; u32 scanout, pad; } cmd;
    struct { u32 size, pad; u8 edid[1024]; } resp;

    if ((g->dev.device_features >> VGPU_F_EDID & 1u) == 0 || g->sc.cfg_w == 0) {
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd) || cmd.scanout != 0) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    dev_memset(&resp, 0, sizeof(resp));
    resp.size = gpu_edid_build(resp.edid, g->sc.cfg_w, g->sc.cfg_h, g->sc.cfg_mhz, g->sc.monitor);
    job_reply(g, j, VGPU_RESP_OK_EDID, &resp, sizeof(resp));
}

static void
do_display_info(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_display_one pm[VGPU_MAX_SCANOUTS];

    dev_memset(pm, 0, sizeof(pm));                  /* scanout 0 only when configured (plan 3.20); every other one is disabled */
    if (g->sc.cfg_w != 0) {
        pm[0].w = g->sc.cfg_w;
        pm[0].hgt = g->sc.cfg_h;
        pm[0].enabled = __atomic_load_n(&g->sc.connected, __ATOMIC_ACQUIRE) ? 1u : 0u;
    }
    job_resp(g, j, VGPU_RESP_OK_DISPLAY_INFO, pm, sizeof(pm));
}

static void
do_ctx_create(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_ctx_create cmd;
    struct gpu_ctx *c = NULL;
    struct gpu_hold h;
    struct vt_conn conn;
    u8 buf[GPU_CAPSET_MAX];
    u32 i, len = 0, timelines = 0;
    int e, refused;
#if LKL_TARGET_GPU_CTX_TRACE
    const char *stage = "ctx/table-or-quota";
    char name[65];
#endif

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd)) {
        GPU_CTX_LOGX(g, "ps5: gpu ctx refuse id=%u init=unavailable reason=malformed name=?\n",
                    j->hdr.ctx_id);
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
#if LKL_TARGET_GPU_CTX_TRACE
    gpu_trace_ctx_name(name, &cmd);
#endif
    if (j->hdr.ctx_id == 0 || ctx_find(g, j->hdr.ctx_id) != NULL) {
        GPU_CTX_LOGX(g, "ps5: gpu ctx refuse id=%u init=0x%08x reason=%s name=%s\n",
                    j->hdr.ctx_id, cmd.context_init,
                    j->hdr.ctx_id == 0 ? "invalid-id" : "duplicate-id", name);
        job_err(g, j, VGPU_RESP_ERR_INVALID_CONTEXT_ID);
        return;
    }
    for (i = 0; i < GPU_CTX_TABLE; i++)
        if (g->ctx[i].state == GC_FREE) {
            c = &g->ctx[i];
            break;
        }
    if (c == NULL) {
        GPU_CTX_LOGX(g, "ps5: gpu ctx refuse id=%u init=0x%08x reason=table-full name=%s live=%llu\n",
                    j->hdr.ctx_id, cmd.context_init, name,
                    (unsigned long long)GST_GET(g, ctx_live));
        GST_ADD(g, ctx_rejected, 1);
        job_err(g, j, VGPU_RESP_ERR_OUT_OF_MEMORY);
        return;
    }
    dev_memset(c, 0, sizeof(*c));
    c->c.fd = -1;
    c->id = j->hdr.ctx_id;
    c->capset_id = cmd.context_init & 0xffu;
    c->gen = gpu_next_gen(g);
    /* Linux lazily creates an ordinary DRM-file GL context with init=0 and
     * does not wait for its reply.  On a dual-capset device this is QEMU's
     * default VIRGL (v1), not an unsupported Venus context.  NUM_RINGS and
     * POLL_RINGS_MASK are separate ioctls, not upper bits of context_init. */
    if (cmd.context_init == 0 && g->config[12] == 3)
        c->capset_id = 1;
    if (c->capset_id != GPU_CAPSET_ID &&
        ((cmd.context_init & 0xffffff00u) != 0 ||
         (c->capset_id != 1 && c->capset_id != 2) ||
         g->config[12] != 3)) {
        GPU_CREATE_STAGE(unsupported_context_init);
        GST_ADD(g, ctx_rejected, 1);
        e = GB_EINVAL;
        goto lost;                                  /* retain the id until CTX_DESTROY */
    }
    GPU_CREATE_STAGE(ctx_capacity);
    if (GST_GET(g, ctx_live) + g->ctx_creating >= g->cfg.max_contexts) {
        GST_ADD(g, ctx_rejected, 1);
        e = GB_ENOSPC;
        goto lost;
    }
    GPU_CREATE_STAGE(kqueue_broken);
    if (__atomic_load_n(&g->kq_broken, __ATOMIC_ACQUIRE)) {
        e = GB_ECANCELED;
        goto lost;
    }
    GPU_CREATE_STAGE(connect);
    e = vt_connect(g, &conn);
    if (e != 0) {
        GST_ADD(g, connect_failures, 1);
        goto lost;
    }
    GST_ADD(g, connects, 1);
    conn.up_ms = gpu_now_ms();
    dev_memcpy(&c->c, &conn, sizeof(conn));        /* no libc in the core: a struct this size would emit memcpy */
    GPU_PF_DO(c->c.pf_ctx = c->id; c->c.pf_job = j->pf_id);
    /* The server may take long to answer a new connection: this program waits for it, without a deadline and without holding the device. */
    c->state = GC_CREATING;
    g->ctx_creating++;
    c->c.established = 1;
    gpu_hold_begin(g, &h, &c->c, c, j);
    GPU_CREATE_STAGE(handshake);
    e = vt_handshake(g, &c->c);
    if (e == 0 && c->capset_id != GPU_CAPSET_ID)
        e = vt_probe_submit_status(g, &c->c);
    if (e == 0 && c->capset_id != GPU_CAPSET_ID)
        e = vt_probe_transfer_status(g, &c->c);
    if (e == 0 && c->capset_id != GPU_CAPSET_ID)
        e = vt_probe_retirement(g, &c->c);
    if (e == 0)
        GPU_CREATE_STAGE(capset);
    if (e == 0) {
        if (c->capset_id == GPU_CAPSET_ID)
            e = vt_get_capset(g, &c->c, buf, sizeof(buf), &len);
        else
            e = vt_get_capset_id(g, &c->c, c->capset_id, buf, sizeof(buf), &len);
    }
    if (e == 0) {
        u32 cached = c->capset_id == GPU_CAPSET_ID ? __atomic_load_n(&g->capset_len, __ATOMIC_ACQUIRE) : g->virgl_capset_len[c->capset_id - 1];
        const u8 *old = c->capset_id == GPU_CAPSET_ID ? g->capset : g->virgl_capset[c->capset_id - 1];
        u32 k;

        if (cached == 0 && c->capset_id == GPU_CAPSET_ID) {
            dev_memcpy(g->capset, buf, len);
            __atomic_store_n(&g->capset_len, len, __ATOMIC_RELEASE);
            __atomic_store_n(&gpu_st.capset_size, len, __ATOMIC_RELEASE);
        } else {
            for (k = 0; k < len && cached == len && old[k] == buf[k]; k++)
                ;
            if (cached != len || k != len) {
                GST_ADD(g, capset_mismatch, 1);
                e = GB_EPROTO;
            }
        }
    }
    if (e == 0)
        GPU_CREATE_STAGE(timelines);
    if (e == 0)
        e = vt_get_timelines(g, &c->c, &timelines);
    /* RESOURCE_IMPORT shares Venus SHM with virgl; preserve old-server virgl. */
    if (e == 0)
        e = vt_probe_import(g, &c->c, &c->can_import);
    if (e == 0)
        GPU_CREATE_STAGE(context_init);
    if (e == 0)
        e = c->capset_id == GPU_CAPSET_ID && g->programs && cmd.h.fence_id != 0 ?    /* the program: the header's fence id, without the fence flag */
            vt_context_init_program(g, &c->c, cmd.h.fence_id) : vt_context_init_id(g, &c->c, c->capset_id);
    gpu_hold_end(g, &h);
    g->ctx_creating--;
    if (e == 0)
        GPU_CREATE_STAGE(allocate_rings);
    if (e == 0) {
        c->max_rings = c->capset_id == GPU_CAPSET_ID ?
            (timelines == 0 ? 1u : (timelines > GPU_RING_MAX ? GPU_RING_MAX : timelines)) : 1u;
        c->rings = dev_alloc(c->max_rings * sizeof(struct gpu_ring));
        if (c->rings == NULL) {
            c->max_rings = 0;
            e = GB_ENOMEM;
        } else {
            for (i = 0; i < c->max_rings; i++)
                c->rings[i].bell_fd = -1;
        }
    }
    if (e != 0)
        goto lost;
    c->state = GC_LIVE;
    GPU_PF_DO(c->c.pf_job = 0);
    GPU_PF_DO(gpu_pf_context(c));
    GST_ADD(g, ctx_live, 1);
    gpu_pk32(&gpu_gx.pk_ctx, GST_GET(g, ctx_live));
    GST_ADD(g, ctx_created, 1);
    GPIPE_CTX_CREATE(g, ctx_slot(g, c), c->id, cmd.debug_name);
    GPU_CTX_LOG(g, "ps5: gpu ctx create id=%u cap=%u init=0x%08x name=%s live=%llu\n",
                c->id, c->capset_id, cmd.context_init, name,
                (unsigned long long)GST_GET(g, ctx_live));
    if (watch_arm(g, c) != 0) {
        ctx_lose(g, c, GL_WATCH_ARM);
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
    return;
lost:
    /* vtest has no busy reply: a server at its connection limit accepts and
     * immediately closes. Report capacity to Linux, not a missing device. An
     * absent server fails connect with ECONNREFUSED and remains ENODEV. */
    refused = e == GB_EPIPE || e == GB_ECONNRESET;
    if (refused)
        __atomic_add_fetch(&gpu_handshake_refused, 1, __ATOMIC_RELAXED);
    GPU_CTX_LOGX(g, "ps5: gpu ctx refuse id=%u init=0x%08x reason=%s name=%s err=%d\n",
                c->id, cmd.context_init, stage, name, e);
    c->lost_why = (u8)gpu_lost_from_errno(e, GL_WIRE_IO);   /* the context exists in the table as lost: every command for its id answers with this reason */
    c->lost_func = "ctx-create";
    c->lost_line = 0;
#if LKL_TARGET_GPU_CTX_TRACE
    GPU_CTX_LOGX(g, "ps5: gpu ctx LOST id=%u cap=%u init=0x%x origin=create/%s why=%s wire=0x%x phase=%s err=%d live=%llu\n",
                c->id, c->capset_id, cmd.context_init, stage, gpu_lost_name(c->lost_why), c->c.trace_cmd,
                c->c.trace_phase != NULL ? c->c.trace_phase : "no-wire-error",
                e, (unsigned long long)GST_GET(g, ctx_live));
#else
    {
        u32 supp = 0;

        if (gpu_why_take(g, &supp))
            lkl_printf("ps5: gpu ctx LOST id=%u cap=%u init=0x%x origin=ctx-create why=%s err=%d refused=%d live=%llu suppressed=%u\n",
                       c->id, c->capset_id, cmd.context_init, gpu_lost_name(c->lost_why), e, refused, (unsigned long long)GST_GET(g, ctx_live), supp);
    }
#endif
    vt_close(g, &c->c);
    if (c->rings != NULL) {
        dev_free(c->rings);
        c->rings = NULL;
    }
    c->max_rings = 0;
    c->state = GC_LOST;
    GST_ADD(g, ctx_lost, 1);
    GST_ADD(g, ctx_lost_live, 1);
    job_err(g, j, (e == GB_ENOSPC || refused) ? VGPU_RESP_ERR_OUT_OF_MEMORY : VGPU_RESP_ERR_UNSPEC);
}

static void
do_ctx_destroy(struct gpu_dev *g, struct gpu_job *j)
{
    struct gpu_ctx *c = ctx_find(g, j->hdr.ctx_id);

    if (c == NULL) {
        job_err(g, j, VGPU_RESP_ERR_INVALID_CONTEXT_ID);
        return;
    }
    GPU_CTX_LOGX(g, "ps5: gpu ctx destroy id=%u cap=%u live=%llu\n",
                c->id, c->capset_id, (unsigned long long)GST_GET(g, ctx_live));
    if (c->state == GC_LIVE && c->capset_id != GPU_CAPSET_ID) {
        retire_start_job(g, j, NULL, c, VT_RET_CLOSE);
        return;
    }
    c->ending = 1;                                  /* its guest-page blobs are proved by id on the server-global connection (GUEST_BLOB), not through this one */
    g->ctx_ending++;
    ctx_endings(g);
    job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
}

u32 gpu_async_status = LKL_GPU_ASYNC_STATUS;
u32 gpu_coalesce_max = LKL_GPU_COALESCE;
u32 gpu_settle_targeted = LKL_GPU_SETTLE_TARGETED;
u32 gpu_cursor_lane = LKL_GPU_CURSOR_LANE;
u32 gpu_staging = LKL_GPU_STAGING;
u32 gpu_zc_present = LKL_GPU_ZC_PRESENT;
#ifndef LKL_GPU_ZC_CACHE_MAX
#define LKL_GPU_ZC_CACHE_MAX 8u             /* minimum cache occupancy; grows when the guest binds more distinct images */
#endif
u32 gpu_zc_cache_max = LKL_GPU_ZC_CACHE_MAX;
u32 gpu_virgl_gate_ms = GPU_VIRGL_GATE_MS;
static int virgl_status_apply(struct gpu_dev *g, struct gpu_ctx *c, u32 status);

/* Register the single worker-owned continuation and its absolute deadline. */
static int ctx_settle_status(struct gpu_dev *g, struct vt_conn *vc);
static void vs_status_fail(struct gpu_dev *g, struct gpu_ctx *c, const char *phase, int err);
static struct gpu_res *res_find_blob(struct gpu_dev *g, u32 id);
static void blob_status_step(struct gpu_dev *g, struct gpu_ctx *c);
static void
vs_pending_set(struct gpu_dev *g, struct gpu_ctx *c)
{
    const u64 check = vt_fixed_next_check(g, &c->c);

    __atomic_add_fetch(&g->vs_pending, 1, __ATOMIC_ACQ_REL);
    if (g->vs_deadline_ms == 0 || check < g->vs_deadline_ms)
        g->vs_deadline_ms = check;
    c->c.settle = ctx_settle_status;
}

static void
vs_pending_clear(struct gpu_dev *g, struct gpu_ctx *c)
{
    if (c->c.settle != NULL && __atomic_sub_fetch(&g->vs_pending, 1, __ATOMIC_ACQ_REL) == 0)
        g->vs_deadline_ms = 0;
    c->c.settle = NULL;
    c->c.fixed.len = 0;
}
typedef char gpu_vsub_seg_size_check[(sizeof(((struct gpu_vsub *)0)->seg_small) == DEV_VIRTIO_REQ_MAX_BUFS * sizeof(struct dev_iovec)) ? 1 : -1];

static int virgl_submit_run(struct gpu_dev *g, struct gpu_ctx *c);

/* Replay in guest order even if two context replies arrive in reverse order. */
static void
replay_jobs(struct gpu_dev *g, struct gpu_job *h, struct gpu_job *t)
{
#if LKL_PF
    u32 added = 0;
    u64 now = gpu_pf_stamp();

    for (struct gpu_job *j = h; j != NULL; j = j->next) {
        gpu_pf_wait_begin(j, GPF_WAIT_REPLAY, 0, now);
        j->pf_inbox_at = now;
        added++;
    }
#endif
    lkl_host_hlock_lock(g->lock);
    GPU_PF_DO(g->pf_inbox_depth += added);
    if (g->in_head == NULL || t->order < g->in_head->order) {
        t->next = g->in_head;
        g->in_head = h;
        if (g->in_tail == NULL)
            g->in_tail = t;
    } else {
        struct gpu_job **at = &g->in_head;

        while (h != NULL) {
            struct gpu_job *n = h->next;

            while (*at != NULL && (*at)->order < h->order)
                at = &(*at)->next;
            if (*at == NULL)
                g->in_tail = h;
            h->next = *at;
            *at = h;
            at = &h->next;
            h = n;
        }
    }
    lkl_host_hlock_unlock(g->lock);
    gpu_kick(g);
}

/* The jobs parked behind c run again.  With `split`, a Venus context's own jobs only up to its next blob create, which takes the connection again: a program that loads has dozens of creates in the queue, and each
 * answer would otherwise take all of them out and park them again.  The rest stays (dq_rest) until that create is answered, or did not get as far as the server (handle_job). */
static void
ctx_replay(struct gpu_dev *g, struct gpu_ctx *c, int split)
{
    struct gpu_job *h = NULL, *t = NULL, *n, *j = c->dq_head;
    int create = 0;

    c->dq_head = c->dq_tail = NULL;
    for (; j != NULL; j = n) {
        const int own = split && j->hdr.ctx_id == c->id;

        n = j->next;
        j->next = NULL;
        if (own && create) {
            if (c->dq_tail != NULL)
                c->dq_tail->next = j;
            else
                c->dq_head = j;
            c->dq_tail = j;
            continue;
        }
        if (j->hdr.type == VGPU_CMD_RESOURCE_CREATE_BLOB) {
            g->parked_creates--;
            create |= own;
        }
        g->parked_lifetimes -= lifetime_job(j);
        g->parked_binds -= j->hdr.type == VGPU_CMD_SET_SCANOUT_BLOB;
        if (t != NULL)
            t->next = j;
        else
            h = j;
        t = j;
    }
    g->dq_rests -= c->dq_rest;
    c->dq_rest = c->dq_head != NULL;
    g->dq_rests += c->dq_rest;
    if (h != NULL)
        replay_jobs(g, h, t);
    retire_resume(g);
}

static void
ctx_replay_deferred(struct gpu_dev *g, struct gpu_ctx *c)
{
    ctx_replay(g, c, c->state == GC_LIVE && c->capset_id == GPU_CAPSET_ID);
}

static void
ctx_replay_all(struct gpu_dev *g, struct gpu_ctx *c)
{
    ctx_replay(g, c, 0);
}

/* The queue that holds an earlier job of context `id` (a parked job waits in its own context's queue or in a PEER's: handle_job), NULL when none of its jobs is parked. */
static struct gpu_ctx *
ctx_parked_queue(struct gpu_dev *g, const struct gpu_job *j)
{
    u32 i;

    for (i = 0; i < GPU_CTX_TABLE; i++) {
        struct gpu_ctx *q = &g->ctx[i];
        struct gpu_job *dj;

        if (q->state != GC_LIVE)
            continue;
        for (dj = q->dq_head; dj != NULL && dj->order < j->order; dj = dj->next)
            if (dj->hdr.ctx_id == j->hdr.ctx_id)
                return q;
    }
    return NULL;
}

static void
ctx_park_job(struct gpu_dev *g, struct gpu_ctx *q, struct gpu_job *j)
{
    j->deferred = 1;
    g->parked_lifetimes += lifetime_job(j);
    g->parked_binds += j->hdr.type == VGPU_CMD_SET_SCANOUT_BLOB;
    g->parked_creates += j->hdr.type == VGPU_CMD_RESOURCE_CREATE_BLOB;
    if (q->dq_tail == NULL || q->dq_tail->order < j->order) {
        j->next = NULL;
        if (q->dq_tail != NULL)
            q->dq_tail->next = j;
        else
            q->dq_head = j;
        q->dq_tail = j;
    } else {
        struct gpu_job **at = &q->dq_head;

        while ((*at)->order < j->order)
            at = &(*at)->next;
        j->next = *at;
        *at = j;
    }
}

/* The tail of a SUBMIT_3D once its stream is on the wire and its (optional) status answered: `e` is the result of the stream (0, an errno, GPU_VIRGL_SUBMIT_REJECTED).  The job and everything it needs are in c->vs. */
static void
submit_finish_inner(struct gpu_dev *g, struct gpu_ctx *c, int e)
{
    GPIPE_STATUS(g, c);
    struct gpu_vsub *vs = &c->vs;
    struct gpu_job *jobs[GPU_COALESCE_CAP];
    struct gpu_ring *r = &c->rings[vs->ring];
    const u32 fenced = vs->fenced;
    const u32 cmd_size = vs->cmd_bytes;
    const u64 base = vs->sync_value - vs->nfence;   /* the context's seq_sub before this submit: the k-th fenced job (arrival order) is base + k */
    u32 n = 1 + vs->nmore, k, nf = 0;
    u8 queued[GPU_COALESCE_CAP];
    int invalid_stream;
    const u8 submit_why = vs->why != GW_NONE ? vs->why : GW_SUBMIT_FAILED;
    const u32 left_out = vs->left_out;

    jobs[0] = vs->job;
    for (k = 1; k < n; k++)
        jobs[k] = vs->more[k - 1];
    dev_memset(queued, 0, sizeof(queued));
    vs->job = NULL;
    vs->nmore = 0;
    if (vs->heap)
        dev_free(vs->seg);
    vs->seg = NULL;
    vs->heap = 0;
    vs->resume = VSR_NONE;
    vs->why = GW_NONE;
    invalid_stream = c->capset_id != GPU_CAPSET_ID && e == GB_EINVAL;
    if (e == GPU_VIRGL_SUBMIT_REJECTED) {
        /* A renderer decode failure is not a malformed guest stream or a
         * socket failure.  No more segments from this submission are sent. */
        if (watch_arm(g, c) != 0)
            ctx_lose(g, c, GL_WATCH_ARM);
        for (k = 0; k < n; k++)
            job_fail(g, jobs[k], VGPU_RESP_ERR_INVALID_PARAMETER, GW_STREAM_REJECTED);
        return;
    }
    if (invalid_stream) {
        /* A malformed virgl command is a request error, not a broken renderer context.
         * The stream is parsed in-band; the socket remains aligned for the next submit. */
#if LKL_TARGET_GPU_CTX_TRACE
        if (++c->trace_stream_invalid == 1 || (c->trace_stream_invalid & 255u) == 0)
            GPU_CTX_LOG(g, "ps5: gpu virgl invalid stream id=%u count=%u wire=0x%x check=%s\n",
                        c->id, c->trace_stream_invalid, c->c.trace_cmd,
                        c->c.trace_phase != NULL ? c->c.trace_phase : "unknown");
#endif
        GST_ADD(g, malformed, 1);
        if (watch_arm(g, c) != 0)
            ctx_lose(g, c, GL_WATCH_ARM);
        for (k = 0; k < n; k++)
            job_fail(g, jobs[k], VGPU_RESP_ERR_INVALID_PARAMETER, GW_STREAM_INVALID);
        return;
    }
    if (e == 0) {
        GST_ADD(g, submits, n);
        GST_ADD(g, submit_bytes, cmd_size);
        GPIPE_SUBMIT(g, c, n, cmd_size);
        if (fenced) {
            for (k = 0; k < n; k++)
                if ((jobs[k]->hdr.flags & VGPU_FLAG_FENCE) != 0) {
                    GPIPE_FENCE_ARM(jobs[k]);
                    GPU_PF_WAIT(jobs[k], GPF_WAIT_GPU, base + nf + 1u);
                    if ((left_out >> k & 1u) != 0)
                        jobs[k]->why = GW_NO_MEMORY;
                    ring_append(g, r, jobs[k], base + ++nf, (left_out >> k & 1u) != 0 ? VGPU_RESP_ERR_OUT_OF_MEMORY : VGPU_RESP_OK_NODATA, NULL, 0);    /* in arrival order: the ring answers them in order when the one sync of the submit signals */
                    queued[k] = 1;
                    GST_ADD(g, fences_submitted, 1);
                }
            r->seq_sub = vs->sync_value;
            e = ring_wait(g, c, vs->ring);
        }
    }
    if (e != 0) {
        if (e != GB_ECANCELED)
            GPU_IO_ERR(g);
        ctx_lose(g, c, gpu_lost_from_errno(e, GL_WIRE_IO));    /* fails every pending fence, the queued jobs' included */
        for (k = 0; k < n; k++)
            if (!queued[k])
                job_fail(g, jobs[k], VGPU_RESP_ERR_UNSPEC, submit_why);
        return;
    }
    if ((fenced || c->capset_id != GPU_CAPSET_ID) && watch_arm(g, c) != 0) {
        ctx_lose(g, c, GL_WATCH_ARM);               /* fails the queued fences; the jobs not in a ring still owe their answer */
        for (k = 0; k < n; k++)
            if (!queued[k])
                job_fail(g, jobs[k], VGPU_RESP_ERR_UNSPEC, GW_SUBMIT_FAILED);
        return;
    }
    for (k = 0; k < n; k++) {
        if (queued[k])
            continue;
        if ((left_out >> k & 1u) != 0)
            job_fail(g, jobs[k], VGPU_RESP_ERR_OUT_OF_MEMORY, GW_NO_MEMORY);
        else
            job_reply(g, jobs[k], VGPU_RESP_OK_NODATA, NULL, 0);
    }
}

static void
ctx_unref_flush(struct gpu_dev *g, struct gpu_ctx *c)
{
    struct gpu_hold h;
    u32 *ids, n, i;
    int e = 0;

    if (c->nunref == 0 || c->state != GC_LIVE || ctx_wire_taken(c))
        return;
    ids = c->unref_ids;                                 /* more may be posted while a send has given the device away */
    n = c->nunref;
    c->unref_ids = NULL;
    c->nunref = c->unref_cap = 0;
    watch_pause(g, c);
    gpu_hold_begin(g, &h, &c->c, c, NULL);
    for (i = 0; i < n && e == 0; i++)
        e = ids[i] != 0 ? vt_res_unref(g, &c->c, ids[i]) : vt_context_closing(g, &c->c);
    gpu_hold_end(g, &h);
    dev_free(ids);
    if (c->state == GC_LIVE && (e != 0 || watch_arm(g, c) != 0))
        ctx_lose(g, c, GL_BLOB);
    else if (h.yielded)
        gpu_ctx_resumed(g, c);                          /* a fence wait that found the wire taken */
}

/* A message without an answer (RESOURCE_UNREF, CONTEXT_CLOSING) from inside other work: it goes out from the worker loop, or before the context's next job. */
static int
ctx_post(struct gpu_dev *g, struct gpu_ctx *c, u32 srv_id)
{
    g->posts = 1;
    return ctx_unref_defer(c, srv_id);
}

static void
posts_send(struct gpu_dev *g)
{
    u32 i;

    if (!g->posts)
        return;
    g->posts = 0;
    for (i = 0; i < GPU_CTX_TABLE; i++) {
        struct gpu_ctx *c = &g->ctx[i];

        if (c->nunref == 0 || c->state != GC_LIVE)
            continue;
        if (ctx_wire_taken(c) || vt_busy(&c->c))
            g->posts = 1;
        else
            ctx_unref_flush(g, c);
    }
}

static void
ctx_reply_resumed(struct gpu_dev *g, struct gpu_ctx *c)
{
    GPU_TEST_HOOK(GTH_RESUMED);
    while (c->state == GC_LIVE && c->rewait_rings != 0 && !vt_busy(&c->c)) {
        u32 ring = (u32)__builtin_ctzll(c->rewait_rings);
        int e;

        GPU_PF_DO({
            struct gpu_ring *r = &c->rings[ring];

            if (r->head != NULL)
                GPU_PF_SPAN(GPU_BELL_REWAIT, r->pf_rewait_at, r->head->pf_id,
                            gpu_pf_pair(c->id, r->sync_id), r->head->seq);
        });
        c->rewait_rings &= c->rewait_rings - 1u;
        watch_pause(g, c);
        e = ring_wait(g, c, ring);
        if (e == 0)
            e = watch_arm(g, c);
        if (e != 0) {
            if (e != GB_ECANCELED)
                GPU_IO_ERR(g);
            ctx_lose(g, c, gpu_lost_from_errno(e, GL_WIRE_IO));
        }
    }
    if (!vt_busy(&c->c)) {
        g->posts |= c->nunref != 0;             /* the RESOURCE_UNREFs of guest-page blobs answered while the wire was taken */
        retire_poke(g, c);                      /* a pending proof gets the idle wire before the deferred jobs take it */
        if (c->vs.stage == VS_STAGE_FIRED && !vt_busy(&c->c))
            virgl_stage_resume(g, c);           /* the staged transfer ran while the wire was taken: its stream goes on now */
        else if (!ctx_busy(c))
            ctx_replay_deferred(g, c);
    }
}

void
gpu_ctx_resumed(struct gpu_dev *g, struct gpu_ctx *c)
{
    if (c->state == GC_LIVE)
        ctx_reply_resumed(g, c);
}

static void
submit_finish(struct gpu_dev *g, struct gpu_ctx *c, int e)
{
    const int was_fenced = c->vs.fenced != 0 && c->vs.ring == 0;

    submit_finish_inner(g, c, e);
    if (was_fenced)
        gpu_sc_fence_done(g);
    ctx_reply_resumed(g, c);
}

static void submit_dispatch(struct gpu_dev *g, struct gpu_ctx *c);
static void submit_continue(struct gpu_dev *g, struct gpu_ctx *c, int e);

#if LKL_PF
static void
gpu_pf_submit_wait(struct gpu_vsub *vs, u32 reason, u32 ctx)
{
    u64 t = gpu_pf_stamp();

    if (vs->job == NULL)
        return;
    if (reason)
        gpu_pf_wait_begin(vs->job, reason, ctx, t);
    else
        gpu_pf_wait_end(vs->job, t);
    for (u32 i = 0; i < vs->nmore; ++i) {
        if (reason)
            gpu_pf_wait_begin(vs->more[i], reason, ctx, t);
        else
            gpu_pf_wait_end(vs->more[i], t);
    }
}
#endif

/* The server answered the RESOURCE_IMPORT of c->attach_job.  The blob may have gone meanwhile (its owner was destroyed): the server's alias is then dropped again. */
static void
import_finish(struct gpu_dev *g, struct gpu_ctx *c, u32 status)
{
    struct gpu_job *j = c->attach_job;
    struct gpu_res *r = res_find_blob(g, c->attach_id);
    const u32 srv_id = c->attach_import, slot = ctx_slot(g, c);
    int e = 0;

    GPU_PF_UNWAIT(j);
    c->attach_job = NULL;
    c->attach_import = 0;
    g->pending_attaches--;
    if (r != NULL && (r->srv_id != srv_id || r->state == GR_FREE))
        r = NULL;
    if (r == NULL && status == 0)
        e = ctx_post(g, c, srv_id);
    if (e != 0 || watch_arm(g, c) != 0) {
        ctx_lose(g, c, GL_WATCH_ARM);
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    if (status != 0 || r == NULL) {
        GST_ADD(g, import_errors, 1);
        job_err(g, j, status == (u32)GB_ENOMEM ? VGPU_RESP_ERR_OUT_OF_MEMORY : VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        return;
    }
    res_set_import(r, slot);
    ctx_share_note(g, r, slot);
    GST_ADD(g, imports, 1);
    GST_ADD(g, imports_live, 1);
    gpu_pk32(&gpu_gx.pk_imports, (u32)GST_GET(g, imports_live));
    job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
}

/* Resume the fixed wire transaction, then release its guest continuation.
 * A legacy synchronous operation on this same socket can drain it in place. */
static int
vs_status_step(struct gpu_dev *g, struct gpu_ctx *c, int block)
{
    for (;;) {
        u32 status = 0;
        int e;

        if (!vt_fixed_active(&c->c))
            return 0;
        watch_pause(g, c);
        if (c->attach_job != NULL && c->attach_import != 0 && c->c.fixed.fd1 != 0) {   /* the socket was full: the descriptor still goes out, so the blob it belongs to must still be there */
            const struct gpu_res *r = res_find_blob(g, c->attach_id);

            if (r == NULL || r->srv_id != c->attach_import || r->fd != c->c.fixed.fd1 - 1) {
                vs_status_fail(g, c, "import/resource-gone", GB_ENOENT);
                return GB_ENOENT;
            }
        }
        if (c->vs.stage == VS_STAGE_REPLY) {        /* a staged transfer's SYNC_WAIT: its doorbell goes on the pump and the wire is free until it fires */
            e = virgl_stage_arm(g, c);
            if (e == GB_EAGAIN) {
                e = watch_arm(g, c);
                if (e != 0)
                    vs_status_fail(g, c, "staging/wait-watch", e);
                return e;
            }
            if (e != 0) {
                vs_status_fail(g, c, "staging/wait-reply", e);
                return e;
            }
            vs_pending_clear(g, c);
            if (watch_arm(g, c) != 0) {
                ctx_lose(g, c, GL_WATCH_ARM);
                return GB_ECONNRESET;
            }
            ctx_reply_resumed(g, c);
            return c->state == GC_LIVE ? 0 : GB_ECONNRESET;
        }
        if (c->c.fixed.tx[1] == VT_CMD_SYNC_CREATE) {
            struct gpu_ring *r = &c->rings[c->vs.ring];

            e = vt_sync_create_step(g, &c->c, &r->sync_id);
            if (e == GB_EAGAIN) {
                e = watch_arm(g, c);
                if (e != 0)
                    vs_status_fail(g, c, "fence/create-watch", e);
                return e;
            }
            if (e != 0) {
                vs_status_fail(g, c, "fence/create-reply", e);
                return e;
            }
            vs_pending_clear(g, c);
            GPU_PF_DO(gpu_pf_submit_wait(&c->vs, 0, c->id));
            c->vs.sync_id = r->sync_id;
            submit_dispatch(g, c);
            return c->state == GC_LIVE ? 0 : GB_ECONNRESET;
        }
        e = vt_fixed_step(g, &c->c, block, &status);
        if (e != 0) {
            if (e == GB_EAGAIN)
                e = watch_arm(g, c);
            if (e != 0)
                vs_status_fail(g, c, "event/fixed-progress", e);
            return e;
        }
        vs_pending_clear(g, c);
        if (c->attach_job != NULL && c->attach_import != 0) {
            import_finish(g, c, status);
            ctx_reply_resumed(g, c);
            return c->state == GC_LIVE ? 0 : GB_ECONNRESET;
        }
        if (c->attach_job != NULL) {
            struct gpu_job *j = c->attach_job;
            struct gpu_res *r = res_find(g, c->attach_id);
            GPU_PF_UNWAIT(j);

            c->attach_job = NULL;
            g->pending_attaches--;
            if (r != NULL && (r->vseq != c->attach_vseq || r->ctx_gen != g->virgl_anchor_gen))
                r = NULL;
            virgl_attach_finish(g, j, c, r, e, status);
            ctx_reply_resumed(g, c);
            return c->state == GC_LIVE ? 0 : GB_ECONNRESET;
        }
        GPU_PF_DO(gpu_pf_submit_wait(&c->vs, 0, c->id));
        GPU_PF_DO(c->c.pf_job = c->vs.job != NULL ? c->vs.job->pf_id : 0);
        e = virgl_status_apply(g, c, status);
        if (e == 0)
            e = virgl_submit_run(g, c);             /* the rest of the stream: it may send more and pend again, or be held for CPU backing */
        GPU_PF_DO(c->c.pf_job = 0);
        if (e == GPU_VIRGL_SUBMIT_PENDING) {
            GPU_AS_NOTE(g, pend_again);
            if (block) {
                GPU_PF_DO(gpu_pf_submit_wait(&c->vs, GPF_WAIT_SUBMIT_STATUS, c->id));
                continue;
            }
        } else if (e != GPU_VIRGL_SUBMIT_HELD) {
            GPU_AS_NOTE(g, completed);
        }
        submit_continue(g, c, e);
        return c->state == GC_LIVE ? 0 : GB_ECONNRESET;
    }
}

static int
lifetime_job(const struct gpu_job *j)
{
    switch (j->hdr.type) {
    case VGPU_CMD_DETACH_BACKING:
    case VGPU_CMD_ATTACH_BACKING:
    case VGPU_CMD_RESOURCE_UNREF:
    case VGPU_CMD_CTX_DETACH_RESOURCE:
    case VGPU_CMD_RESOURCE_UNMAP_BLOB:
        return 1;
    default:
        return 0;
    }
}

/* Explicit resource IDs; a VirGL submit can reference any of its imports. */
static u32
job_resource(const struct gpu_job *j)
{
    u32 id, off = sizeof(j->hdr);

    switch (j->hdr.type) {
    case VGPU_CMD_SET_SCANOUT:
    case VGPU_CMD_SET_SCANOUT_BLOB:
        off = __builtin_offsetof(struct vgpu_set_scanout, resource_id);
        break;
    case VGPU_CMD_RESOURCE_FLUSH:
        off = __builtin_offsetof(struct vgpu_res_flush, resource_id);
        break;
    case VGPU_CMD_TRANSFER_TO_HOST_2D:
        off = __builtin_offsetof(struct vgpu_xfer_2d, resource_id);
        break;
    case VGPU_CMD_TRANSFER_TO_HOST_3D:
    case VGPU_CMD_TRANSFER_FROM_HOST_3D:
        off = __builtin_offsetof(struct vgpu_xfer_3d, resource_id);
        break;
    case VGPU_CMD_RESOURCE_CREATE_2D:
    case VGPU_CMD_RESOURCE_CREATE_3D:
    case VGPU_CMD_RESOURCE_CREATE_BLOB:
    case VGPU_CMD_RESOURCE_MAP_BLOB:
    case VGPU_CMD_RESOURCE_UNMAP_BLOB:
    case VGPU_CMD_RESOURCE_UNREF:
    case VGPU_CMD_ATTACH_BACKING:
    case VGPU_CMD_DETACH_BACKING:
    case VGPU_CMD_CTX_ATTACH_RESOURCE:
    case VGPU_CMD_CTX_DETACH_RESOURCE:
        break;
    default:
        return 0;
    }
    return jr(j, off, &id, sizeof(id)) == sizeof(id) ? id : 0;
}

/* MAP and other resource-local work can arrive without a context ID before
 * the full blob reply. UNREF also writes to the owner and its importers. */
static struct gpu_ctx *
fixed_resource_dependency(struct gpu_dev *g, const struct gpu_job *j)
{
    u32 rid = job_resource(j);
    struct gpu_res *r;

    if (rid == 0)
        return NULL;
    r = j->hdr.type == VGPU_CMD_RESOURCE_UNREF ? res_find(g, rid) : NULL;
    if (g->pending_blobs == 0 && (r == NULL || r->kind != GRK_BLOB))
        return NULL;
    for (u32 i = 0; i < GPU_CTX_TABLE; i++) {
        struct gpu_ctx *q = &g->ctx[i];

        /* (A guest-page blob's own UNREF does not wait for its owner's busy wire: the guest is answered at once and the server's RESOURCE_UNREF follows when the wire is free, ctx_unref_defer.) */
        if ((q->blob.job != NULL && q->blob.job->order < j->order &&
             q->blob.res->id == rid) ||
            ((q->blob.job != NULL || q->pending_wait_ring != 0) &&
             r != NULL && r->kind == GRK_BLOB &&
             ((r->ctx_slot == i && r->ctx_gen == q->gen && r->gents == NULL) || res_has_import(r, i))))
            return q;
    }
    return NULL;
}

/* The guest does not wait for a blob's create (tickets): another program's attach, or the scanout, can name the blob while the create is still parked behind its own program's earlier ones. */
static struct gpu_ctx *
parked_create_dependency(struct gpu_dev *g, const struct gpu_job *j)
{
    const u32 rid = job_resource(j);
    u32 i;

    if (rid == 0 || gpu_res_find(g, rid) != NULL)
        return NULL;
    for (i = 0; i < GPU_CTX_TABLE; i++) {
        const struct gpu_job *dj;

        for (dj = g->ctx[i].dq_head; dj != NULL && dj->order < j->order; dj = dj->next)
            if (dj->hdr.type == VGPU_CMD_RESOURCE_CREATE_BLOB && job_resource(dj) == rid)
                return &g->ctx[i];
    }
    return NULL;
}

/* A lifetime change must follow earlier uses of that resource, including an
 * attach parked before its submit. Leave the worker free for other resources. */
static struct gpu_ctx *
lifetime_dependency(struct gpu_dev *g, const struct gpu_job *j)
{
    u32 rid = job_resource(j);
    struct gpu_res *r = rid != 0 ? res_find(g, rid) : NULL;
    struct gpu_ctx *x = j->hdr.type == VGPU_CMD_CTX_DETACH_RESOURCE ? ctx_find(g, j->hdr.ctx_id) : NULL;
    int all = !gpu_settle_targeted || (j->hdr.type == VGPU_CMD_CTX_DETACH_RESOURCE ? x == NULL : r == NULL);
    u32 i;

    for (i = 0; i < GPU_CTX_TABLE; ++i) {
        struct gpu_ctx *q = &g->ctx[i];
        const struct gpu_job *dj;

        if (q->state != GC_LIVE || !ctx_queued(q))               /* a proof frame in flight counts: the jobs deferred behind it precede a later lifetime change */
            continue;
        if (q->vs.job != NULL && q->vs.job->order < j->order &&
            (all || (x != NULL ? q == x : res_has_import(r, i) || (r->kind == GRK_BLOB && r->ctx_slot == i))))
            return q;
        if (q->attach_job != NULL && q->attach_job->order < j->order &&
            (all || (x != NULL ? q == x : rid == q->attach_id)))
            return q;
        for (dj = q->dq_head; dj != NULL && dj->order < j->order; dj = dj->next) {
            const struct gpu_ctx *writer;

            if (all || (x != NULL && dj->hdr.ctx_id == x->id))
                return q;
            if (x != NULL)
                continue;
            if (job_resource(dj) == rid)
                return q;
            if (dj->hdr.type == VGPU_CMD_SUBMIT_3D &&
                (writer = ctx_find(g, dj->hdr.ctx_id)) != NULL &&
                res_has_import(r, ctx_slot(g, writer)))
                return q;
        }
        GPU_AS_NOTE(g, settle_skipped);
    }
    return NULL;
}

/* A newer job may not overtake a parked lifetime change on a resource it
 * names or may use. Replay checks the dependency again in original order. */
static struct gpu_ctx *
parked_lifetime_dependency(struct gpu_dev *g, const struct gpu_job *j)
{
    u32 rid = job_resource(j), i;
    struct gpu_ctx *user = j->hdr.type == VGPU_CMD_SUBMIT_3D ? ctx_find(g, j->hdr.ctx_id) : NULL;

    if (rid == 0 && user == NULL)
        return NULL;
    for (i = 0; i < GPU_CTX_TABLE; ++i) {
        struct gpu_ctx *q = &g->ctx[i];
        const struct gpu_job *dj;

        for (dj = q->dq_head; dj != NULL && dj->order < j->order; dj = dj->next) {
            struct gpu_res *r;
            u32 barrier;

            if (!lifetime_job(dj) || (barrier = job_resource(dj)) == 0)
                continue;
            if (rid == barrier || (user != NULL && (r = res_find(g, barrier)) != NULL &&
                                   res_has_import(r, ctx_slot(g, user))))
                return q;
        }
    }
    return NULL;
}

/* An import isn't visible to share[] until it succeeds. A submit already
 * parked behind that import still precedes a later peer using it. */
static struct gpu_ctx *
pending_import_writer(struct gpu_dev *g, const struct gpu_job *j, struct gpu_ctx *c)
{
    u32 rid = job_resource(j), slot = ctx_slot(g, c);

    if (rid == 0 && j->hdr.type != VGPU_CMD_SUBMIT_3D)
        return NULL;
    for (u32 i = 0; i < GPU_CTX_TABLE; i++) {
        struct gpu_ctx *q = &g->ctx[i];
        const struct gpu_job *d;
        struct gpu_res *r;

        if (q->attach_job == NULL || q->attach_job->order >= j->order ||
            (rid != 0 && rid != q->attach_id))
            continue;
        r = res_find(g, q->attach_id);
        if (r == NULL || !res_has_import(r, slot))
            continue;
        for (d = q->dq_head; d != NULL && d->order < j->order; d = d->next)
            if (d->hdr.ctx_id == q->id && d->hdr.type == VGPU_CMD_SUBMIT_3D)
                return q;
    }
    return NULL;
}

/* vt_conn.settle: a command is about to be sent on a connection whose status reply is pending (every job of this context is deferred, so this is the safety net: an exotic path, a resource owner's socket). */
static int
ctx_settle_status(struct gpu_dev *g, struct vt_conn *vc)
{
    struct gpu_ctx *c = (struct gpu_ctx *)((char *)vc - __builtin_offsetof(struct gpu_ctx, c));

    if (!vt_fixed_active(vc))
        return 0;                                   /* no answer is due (a chunked BLOB_PAGES between two chunks) */
    /* Resource and context dependencies are parked by the reactor.
     * Do not drain a potentially slow reply on the main worker. */
    if (c->blob.job != NULL || c->pending_wait_ring != 0 || c->c.fixed.tx[1] == VT_CMD_SYNC_CREATE || c->vs.stage == VS_STAGE_REPLY ||
        vt_fixed_retire(&c->c))
        return GB_EPROTO;

    GPU_AS_NOTE(g, drained);
    return vs_status_step(g, c, 1);
}

/* A pending status gave up (the server did not answer within the step bound) or the connection failed: the context is lost, the held job fails. */
static void
vs_status_fail(struct gpu_dev *g, struct gpu_ctx *c, const char *phase, int err)
{
    (void)phase;
    if (err == GB_EINVAL)                           /* a watcher/transport error is not a malformed guest stream */
        err = GB_EPROTO;
    VT_TRACE_FAIL(&c->c, phase, err);
    if (c->attach_job != NULL && c->attach_import != 0)
        GST_ADD(g, import_errors, 1);
    vs_pending_clear(g, c);
    GPU_AS_NOTE(g, failed);
    watch_pause(g, c);
    if (err == GB_ETIMEDOUT)
        GST_ADD(g, io_timeouts, 1);
    else if (err != GB_ECANCELED && (c->attach_job != NULL || c->blob.job != NULL || c->pending_wait_ring != 0))
        GPU_IO_ERR(g);
    if (c->blob.job != NULL)
        GST_ADD(g, blob_errors, 1);
    if (c->attach_job != NULL || c->blob.job != NULL || c->pending_wait_ring != 0)
        ctx_lose(g, c, gpu_lost_from_errno(err, GL_WIRE_IO));
    else
        submit_finish(g, c, err);
}

#if LKL_PF
static u32
gpu_pf_fixed_reason(const struct gpu_ctx *c, u32 otherwise)
{
    if (c->blob.job != NULL)
        return GPF_WAIT_BLOB;
    if (c->pending_wait_ring != 0)
        return GPF_WAIT_SYNC;
    if (c->attach_job != NULL)
        return GPF_WAIT_CTX_IMPORT;
    if (c->c.fixed.tx[1] == VT_CMD_SYNC_CREATE)
        return GPF_WAIT_CTX_SYNC_CREATE;
    return otherwise;
}
#endif

/* The first command stream of a context: the renderer textures of the dumb buffers it attached before (do_attach) are made and attached to it, ahead of the stream. */
static void
ctx_mirror_wanted(struct gpu_dev *g, struct gpu_ctx *c, const struct gpu_job *j)
{
    const u32 slot = ctx_slot(g, c);
    const u64 bit = 1ull << (slot % 64u);
    u32 i, yielded = 0;

    c->wants2d = 0;
    for (i = 0; i < GPU_RES_MAX && c->state == GC_LIVE; i++) {
        struct gpu_res *r = &g->res[i];
        struct gpu_hold h;
        u32 status = 0;
        int e;

        if (r->state == GR_FREE || r->kind != GRK_2D || !(r->wants[slot / 64u] & bit))
            continue;
        r->wants[slot / 64u] &= ~bit;
        gpu_hold_begin(g, &h, &g->virgl_anchor, NULL, j);
        h.rid = r->id;                              /* its UNREF waits */
        e = gpu_virgl_mirror_create(g, r);
        gpu_hold_end(g, &h);
        if (e != 0) {
            g->virgl_mirror_fallbacks++;            /* as for an attach: a resource the renderer cannot hold is not an error */
            continue;
        }
        if (c->state != GC_LIVE || g->virgl_anchor.fd < 0 || r->ctx_gen != g->virgl_anchor_gen || res_has_import(r, slot))
            continue;
        watch_pause(g, c);
        gpu_hold_begin(g, &h, &c->c, c, j);
        h.rid = r->id;
        e = vt_virgl_attach(g, &c->c, r->id, &status);
        gpu_hold_end(g, &h);
        yielded |= h.yielded;
        if (e != 0 || watch_arm(g, c) != 0) {
            GPU_IO_ERR(g);
            ctx_lose(g, c, gpu_lost_from_errno(e, GL_ATTACH));
        } else if (status == 0) {
            res_set_import(r, slot);
            ctx_share_note(g, r, slot);
        }
    }
    if (yielded)
        gpu_ctx_resumed(g, c);
}

static int job_waits(struct gpu_dev *g, struct gpu_job *j);

static void
do_submit(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_cmd_submit cmd;
    struct gpu_ctx *c;
    struct gpu_vsub *vs;
    struct gpu_ring *r = NULL;
    struct dev_iovec *seg;
    u32 nseg, ring, fenced = (j->hdr.flags & VGPU_FLAG_FENCE) != 0;
    u64 seq = 0;
    int e = 0, heap = 0;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd) || cmd.size > GPU_SUBMIT_MAX || (cmd.size & 3u) != 0 ||
        (u64)sizeof(cmd) + cmd.size > j->out_bytes) {
        GST_ADD(g, malformed, 1);
        job_fail(g, j, VGPU_RESP_ERR_INVALID_PARAMETER, GW_BAD_SUBMIT);
        return;
    }
    c = ctx_find(g, j->hdr.ctx_id);
    if (c == NULL) {
        gpu_why_refused(g, j, NULL);
        job_fail(g, j, VGPU_RESP_ERR_INVALID_CONTEXT_ID, GW_CTX_UNKNOWN);
        return;
    }
    if (c->state != GC_LIVE) {
        c->refused++;
        gpu_why_refused(g, j, c);
        job_fail(g, j, VGPU_RESP_ERR_UNSPEC, GW_CTX_NOT_LIVE);
        return;
    }
    gpu_frame_gap_submit(&g->sc.gap, &c->gap_epoch, &c->gap_submits);
    GPU_PF_DO(gpu_pf_context(c));
    GPU_PF_DO(if (c->capset_id == GPU_CAPSET_ID) gpu_pf_venus(j, cmd.size));
    ring = (j->hdr.flags & VGPU_FLAG_INFO_RING_IDX) ? j->hdr.ring_idx : 0;
    if (ring >= c->max_rings) {
        job_fail(g, j, VGPU_RESP_ERR_INVALID_PARAMETER, GW_BAD_RING);
        return;
    }
    if (c->renderer_error) {
        u32 n = ++c->renderer_error_replies;

        if (n == 1 || (n & 1023u) == 0)
            lkl_printf("ps5: gpu virgl renderer quarantined id=%u blocked=%u consecutive=%u\n",
                       c->id, n, c->renderer_status_failures);
        job_fail(g, j, VGPU_RESP_ERR_INVALID_PARAMETER, GW_QUARANTINED);
        return;
    }
    if (ctx_busy(c)) {
        GPU_PF_WAIT(j, gpu_pf_fixed_reason(c, GPF_WAIT_CTX_STATUS), c->id);
        ctx_park_job(g, c, j);
        return;
    }
    if (cmd.size != 0 && c->capset_id != GPU_CAPSET_ID) {
        c->renders = 1;
        if (c->wants2d) {
            ctx_mirror_wanted(g, c, j);
            if (c->state != GC_LIVE) {
                job_fail(g, j, VGPU_RESP_ERR_UNSPEC, GW_CTX_NOT_LIVE);
                return;
            }
            if (ctx_busy(c)) {                      /* a proof poll took the wire meanwhile */
                ctx_park_job(g, c, j);
                return;
            }
        }
    }
    vs = &c->vs;
    dev_memset(vs, 0, sizeof(*vs));
    /* docs/PS5_GPU_COALESCE.md: the consecutive SUBMIT_3D jobs of this context that wait right behind this one in the inbox (they were parked behind its predecessor's status and came back together, already parsed)
     * go out in the SAME SUBMIT_CMD2: the renderer's submit path costs ~1.3 ms each, a frame has 20-40.  Only virgl (a Venus stream is not concatenated), only ring 0, only jobs that pass the same size checks; the
     * first job that does not match ends the run (arrival order kept, nothing overtakes anything). */
    {
        u32 total = cmd.size, niov = j->niov, maxn = gpu_coalesce_max > GPU_COALESCE_CAP ? GPU_COALESCE_CAP : gpu_coalesce_max;

        vs->nmore = 0;
        if (maxn > 1 && c->capset_id != GPU_CAPSET_ID && ring == 0 && __atomic_load_n(&gpu_async_status, __ATOMIC_RELAXED) != 0 && c->c.submit_status_supported) {
            lkl_host_hlock_lock(g->lock);
            while (1u + vs->nmore < maxn) {
                struct gpu_job *f = g->in_head;
                struct vgpu_cmd_submit fc;
                int waits;

                if (f == NULL || !f->deferred || f->hdr.type != VGPU_CMD_SUBMIT_3D || f->hdr.ctx_id != j->hdr.ctx_id)
                    break;
                if ((f->hdr.flags & VGPU_FLAG_INFO_RING_IDX) != 0 && f->hdr.ring_idx != 0)
                    break;
                if (jr(f, 0, &fc, sizeof(fc)) < sizeof(fc) || fc.size > GPU_SUBMIT_MAX || (fc.size & 3u) != 0 || (u64)sizeof(fc) + fc.size > f->out_bytes ||
                    total + fc.size > GPU_SUBMIT_MAX || fc.size == 0 || niov + f->niov > 256u)
                    break;
                g->in_head = f->next;
                if (g->in_head == NULL)
                    g->in_tail = NULL;
                f->next = NULL;
                f->deferred = 0;
                GPU_PF_DO(gpu_pf_take(g, f));
                lkl_host_hlock_unlock(g->lock);
                waits = job_waits(g, f);            /* e.g. the attach of a resource it names is parked in another queue: it and the ones behind it come later */
                lkl_host_hlock_lock(g->lock);
                if (waits)
                    break;
                vs->more[vs->nmore++] = f;
                total += fc.size;
                niov += f->niov;
            }
            lkl_host_hlock_unlock(g->lock);
        }
        if (vs->nmore != 0) {
            GPU_AS_NOTE(g, coalesce_batches);
            __atomic_add_fetch(&gpu_as.coalesced, vs->nmore, __ATOMIC_RELAXED);
        }
        cmd.size = total;                           /* the whole run: its first job's header + the followers' sizes */
        seg = vs->seg_small;
        if (niov > DEV_VIRTIO_REQ_MAX_BUFS) {
            seg = dev_alloc(niov * sizeof(struct dev_iovec));
            if (seg == NULL) {
                lkl_host_hlock_lock(g->lock);       /* the followers go back to the front of the inbox in their order */
                while (vs->nmore != 0) {
                    struct gpu_job *f = vs->more[--vs->nmore];

                    f->deferred = 1;
                    f->next = g->in_head;
                    g->in_head = f;
                    if (g->in_tail == NULL)
                        g->in_tail = f;
                    GPU_PF_DO(++g->pf_inbox_depth; f->pf_inbox_at = gpu_pf_stamp());
                    GPU_PF_WAIT(f, GPF_WAIT_REPLAY, 0);
                }
                lkl_host_hlock_unlock(g->lock);
                job_fail(g, j, VGPU_RESP_ERR_OUT_OF_MEMORY, GW_NO_MEMORY);
                return;
            }
            heap = 1;
        }
        GPU_PF_DO(for (u32 k = 0; k < vs->nmore; k++)
            GPU_PF_POINT(GPU_JOB_DISPATCH, vs->more[k]->pf_id, j->pf_id, 0));
#if LKL_TARGET_GPU_PIPE
        for (u32 k = 0; k < vs->nmore; k++)
            GPIPE_BATCH_START(vs->more[k], j);
#endif
        {
            u32 k, off = 0, got;
            struct gpu_job *jj;

            nseg = 0;
            for (k = 0; k <= vs->nmore; k++) {
                struct vgpu_cmd_submit sc;
                u32 cap = heap ? niov : DEV_VIRTIO_REQ_MAX_BUFS;

                jj = k == 0 ? j : vs->more[k - 1];
                if (jr(jj, 0, &sc, sizeof(sc)) < sizeof(sc))
                    sc.size = 0;
                if (sc.size == 0) {
                    if (k == 0 && cmd.size != 0 && vs->nmore == 0)
                        break;
                    continue;
                }
                got = jslice(jj, sizeof(sc), sc.size, seg + off, cap - off);
                if (got == 0) {
                    nseg = 0;
                    break;
                }
                off += got;
                nseg = off;
            }
        }
    }
    if (cmd.size != 0 && nseg == 0) {
        GST_ADD(g, malformed, 1);
        if (heap)
            dev_free(seg);
        job_fail(g, j, VGPU_RESP_ERR_INVALID_PARAMETER, GW_BAD_SUBMIT);
        while (vs->nmore != 0)
            job_fail(g, vs->more[--vs->nmore], VGPU_RESP_ERR_INVALID_PARAMETER, GW_BAD_SUBMIT);
        return;
    }
    r = &c->rings[ring];
    {   /* the fences of the run: one sync (the last) for the whole submit, job k of the fenced ones is answered at seq_sub + k */
        u32 k;

        vs->nfence = fenced ? 1u : 0u;
        for (k = 0; k < vs->nmore; k++)
            if ((vs->more[k]->hdr.flags & VGPU_FLAG_FENCE) != 0)
                vs->nfence++;
        fenced = vs->nfence != 0;
    }
    if (fenced || c->capset_id != GPU_CAPSET_ID)
        watch_pause(g, c);
    if (fenced)
        seq = r->seq_sub + vs->nfence;
    vs->job = j;
    vs->seg = seg;
    vs->nseg = nseg;
    vs->heap = heap;
    vs->cmd_bytes = cmd.size;
    vs->ring = ring;
    vs->fenced = fenced;
    vs->sync_id = fenced ? r->sync_id : 0;
    vs->sync_value = seq;
    vs->started_ms = gpu_now_ms();
    if (fenced && r->sync_id == 0) {
        GPU_PF_DO(gpu_pf_submit_wait(vs, GPF_WAIT_SYNC_CREATE, c->id));
        GPU_PF_DO(c->c.pf_job = j->pf_id);
        e = vt_sync_create_start(g, &c->c);
        GPU_PF_DO(c->c.pf_job = 0);
        if (e != 0) {
            vs->why = GW_SYNC_CREATE;
            submit_finish(g, c, e);
            return;
        }
        vs_pending_set(g, c);
        (void)vs_status_step(g, c, 0);
        return;
    }
    submit_dispatch(g, c);
}

static void
submit_dispatch(struct gpu_dev *g, struct gpu_ctx *c)
{
    struct gpu_vsub *vs = &c->vs;
    int e;

    GPU_PF_DO(c->c.pf_job = vs->job->pf_id);
    if (c->capset_id == GPU_CAPSET_ID) {
        struct gpu_hold h;

        gpu_hold_begin(g, &h, &c->c, c, vs->job);
        e = vt_submit(g, &c->c, vs->ring, vs->seg, vs->nseg, vs->cmd_bytes, vs->sync_id, vs->sync_value);
        gpu_hold_end(g, &h);
        GPU_PF_DO(c->c.pf_job = 0);
    } else {
        e = virgl_submit_run(g, c);
        GPU_PF_DO(c->c.pf_job = 0);
        if (e == GPU_VIRGL_SUBMIT_PENDING)
            GPU_AS_NOTE(g, started);
        submit_continue(g, c, e);
        return;
    }
    submit_finish(g, c, e);
}

/* A virgl stream returned from virgl_submit_run: waiting for its status, held for CPU backing, or done (`e` its result). */
static void
submit_continue(struct gpu_dev *g, struct gpu_ctx *c, int e)
{
    if (e == GPU_VIRGL_SUBMIT_PENDING) {
        GPU_PF_DO(gpu_pf_submit_wait(&c->vs, GPF_WAIT_SUBMIT_STATUS, c->id));
#if LKL_TARGET_GPU_PIPE
        c->vs.pp_sent = gpu_now_ns();
#endif
    }
    if (e == GPU_VIRGL_SUBMIT_PENDING || e == GPU_VIRGL_SUBMIT_HELD) {
        e = watch_arm(g, c);
        if (e != 0)
            vs_status_fail(g, c, "event/fixed-watch", e);
        return;
    }
    submit_finish(g, c, e);
}

/* Use the earliest absolute deadline for the worker sleep. Recompute it
 * only when due; clearing a transaction may leave one extra early wake. */
static void
vs_deadline_scan(struct gpu_dev *g)
{
    u32 i;
    u64 now;

    if (g->vs_deadline_ms == 0)
        return;
    now = gpu_now_ms();
    if (now < g->vs_deadline_ms)
        return;
    GPU_PF_VAR(pf_t, gpu_pf_stamp());
    g->vs_deadline_ms = 0;
    for (i = 0; i < GPU_CTX_TABLE; i++) {
        struct gpu_ctx *c = &g->ctx[i];
        u64 deadline;

        if (c->state != GC_LIVE || vt_fixed_retire(&c->c) || !vt_fixed_active(&c->c))
            continue;
        /* A trace checkpoint only wakes the reactor to emit diagnostics.
         * It is not the wire deadline, even if this worker woke late. */
        if (now >= c->c.fixed.deadline_ms) {
            vs_status_fail(g, c, "event/fixed-timeout", GB_ETIMEDOUT);
            continue;
        }
        deadline = vt_fixed_next_check(g, &c->c);
        if (g->vs_deadline_ms == 0 || deadline < g->vs_deadline_ms)
            g->vs_deadline_ms = deadline;
    }
    GPU_PF_SPAN(GPU_WORKER, pf_t, GPF_WORK_DEADLINE, 0, 0);
}

/* ---- blobs ------------------------------------------------------------------------------------------------------------------------------------- */

static u32
res_bucket(u32 id)
{
    return (id * 2654435761u) >> 16 & (GPU_RES_HASH - 1u);
}

struct gpu_res *
gpu_res_find(struct gpu_dev *g, u32 id)
{
    u32 n;

    if (id == 0)
        return NULL;
    for (n = g->res_head[res_bucket(id)]; n != 0; n = g->res[n - 1].hnext)
        if (g->res[n - 1].id == id && !g->res[n - 1].orphan)
            return &g->res[n - 1];
    return NULL;
}

/* A CREATE must not take an id that a live resource has, or that a pinned orphan still has: the renderer keeps the orphan's host object (and its native storage) under that id until its proof, so a second
 * resource with the id could never be created there, and a guest command naming the id must never reach the old object.  The guest answers an UNREF as the end of the id; the Linux driver does not reuse ids
 * unless virtio_gpu.virglhack=0, so this refusal is the (clean) outcome for a driver that does. */
int
gpu_res_id_taken(struct gpu_dev *g, u32 id)
{
    u32 n;

    if (id == 0)
        return 0;
    for (n = g->res_head[res_bucket(id)]; n != 0; n = g->res[n - 1].hnext)
        if (g->res[n - 1].id == id) {
            if (g->res[n - 1].orphan) {
                u64 k = GSS_ADD(retire_id_refused, 1);

                if (k <= 16u || (k & (k - 1u)) == 0)
                    lkl_printf("ps5: gpu create refused id=%u: the id is pinned by a resource the guest already unref'd (its renderer proof never came) refused=%llu\n",
                               id, (unsigned long long)k);
            }
            return 1;
        }
    return 0;
}

struct gpu_res *
gpu_res_get(struct gpu_dev *g)
{
    struct gpu_res *r;

    if (g->res_nfree <= g->res_promised)            /* the rest are for blobs the guest announced (blob_create_pages takes its own back first) */
        return NULL;
    r = &g->res[g->res_free[--g->res_nfree]];
    dev_memset(r, 0, sizeof(*r));
    r->fd = -1;
    return r;
}

void
gpu_res_publish(struct gpu_dev *g, struct gpu_res *r)
{
    u32 *head = &g->res_head[res_bucket(r->id)];

    r->hnext = *head;
    *head = (u32)(r - g->res) + 1u;
}

void
gpu_res_put(struct gpu_dev *g, struct gpu_res *r)
{
    u32 *p = &g->res_head[res_bucket(r->id)];
    u32 idx = (u32)(r - g->res) + 1u;

    while (*p != 0 && *p != idx)
        p = &g->res[*p - 1].hnext;
    if (*p == idx)
        *p = r->hnext;
    g->res_free[g->res_nfree++] = idx - 1u;
}

/* ---- guest pages handed to the GPU server (docs/PS5_GPU_GUEST_MEMORY.md) ------------------------------------------------------------------------------- */

/* The guest's entries as wire runs: on the PS5 offsets into the donation, on FreeBSD physical addresses (its guest frames are pages of the page allocator, not contiguous: an entry becomes one run
 * per stretch of consecutive frames).  Every address and length a multiple of `unit` (1 = byte granular: CPU backing). */
#if !LKL_TARGET_RAM_DONATION
static u32
gpu_guest_pieces(const struct vgpu_mem_entry *ents, u32 n, u64 base, struct vgpu_mem_entry *out)
{
    u32 i, k = 0;

    for (i = 0; i < n; i++) {
        u64 o = ents[i].addr - base, rem = ents[i].length;
        const u32 first = k;                          /* runs follow the guest's entries: only pieces of one entry merge */

        while (rem != 0) {
            const u64 in = o % GPU_PAGE, take = GPU_PAGE - in < rem ? GPU_PAGE - in : rem, pa = lkl_ram_frame_pa(o / GPU_PAGE) + in;

            if (out != NULL && k != first && out[k - 1].addr + out[k - 1].length == pa) {
                out[k - 1].length += (u32)take;
            } else {
                if (out != NULL) {
                    out[k].addr = pa;
                    out[k].length = (u32)take;
                    out[k].pad = 0;
                }
                k++;
            }
            o += take;
            rem -= take;
        }
    }
    return k;
}
#endif

int
gpu_guest_runs(const struct vgpu_mem_entry *ents, u32 n, u64 unit, struct vgpu_mem_entry **runs, u32 *nruns, u64 *bytes)
{
    const u64 base = (u64)lkl_host_ram_base(), size = (u64)lkl_host_ram_size();
    struct vgpu_mem_entry *out;
    u64 total = 0;
    u32 i, cap;

    if (base == 0 || n == 0 || unit == 0 || (unit & (unit - 1)) != 0)
        return GB_EINVAL;
    for (i = 0; i < n; i++) {
        const u64 a = ents[i].addr, l = ents[i].length;

        if (l == 0 || a < base || ((a - base) | l) & (unit - 1) || a - base > size || l > size - (a - base))
            return GB_EINVAL;                       /* alignment is of the offset into guest RAM (the donation's pieces are 16 KiB pages of it) */
        total += l;
    }
#if LKL_TARGET_RAM_DONATION
    cap = n;
#else
    cap = gpu_guest_pieces(ents, n, base, NULL);  /* an upper bound: every piece of a frame, unmerged */
#endif
    out = dev_alloc((unsigned long)cap * sizeof(*out));
    if (out == NULL)
        return GB_ENOMEM;
#if LKL_TARGET_RAM_DONATION
    for (i = 0; i < n; i++) {
        out[i].addr = ents[i].addr - base;            /* the offset into the donation: the server maps its own direct memory there */
        out[i].length = ents[i].length;
        out[i].pad = 0;
    }
    *nruns = n;
#else
    *nruns = gpu_guest_pieces(ents, n, base, out);
#endif
    *runs = out;
    *bytes = total;
    return 0;
}

/* Enter (add) or leave the record: the byte count, and on a target with a page-ownership ledger the pages' class (GUEST <-> GPU). */
static void
gpu_guest_record(const struct vgpu_mem_entry *ents, u32 n, u64 bytes, int add)
{
#if LKL_TARGET_RAM_DONATION
    const u64 base = (u64)lkl_host_ram_base();

    for (u32 i = 0; i < n; i++) {
        u64 f = (ents[i].addr - base) / GPU_PAGE, end = f + ents[i].length / GPU_PAGE;

        while (f < end) {
            u64 pa = lkl_ram_frame_pa(f), len = GPU_PAGE;

            for (f++; f < end && lkl_ram_frame_pa(f) == pa + len; f++)
                len += GPU_PAGE;
            if (add)
                lkl_pgown_claim("gpu-guest-pages", pa, len, PGO_GUEST, PGO_GPU, 0, PGO_HERE);
            else
                lkl_pgown_release("gpu-guest-pages", pa, len, PGO_GPU, PGO_GUEST, 0, PGO_HERE);
        }
    }
#else
    (void)ents;
    (void)n;
#endif
    if (add)
        __atomic_add_fetch(&lkl_host_gpu_guest_bytes, bytes, __ATOMIC_ACQ_REL);
    else
        __atomic_sub_fetch(&lkl_host_gpu_guest_bytes, bytes, __ATOMIC_ACQ_REL);
}

/* The guest's UNREF of a resource over its own pages (guest-page storage, a Venus guest-page blob) is answered at once (docs/PS5_GPU_GUEST_MEMORY.md): nobody waits for the GPU, no control-queue slot
 * is held.  The proof runs on a heap job of its own without a deadline (the server proves it once the pages are unmapped, also for a lost or closing context) and reports the id through LKL_PROOFS;
 * until then the guest keeps the pages and the id.  No memory for the job: the guest gets ERR_UNSPEC, which it handles the same way (the id then never comes back). */
static void
guest_proof_start(struct gpu_dev *g, struct gpu_job *j, struct gpu_res *r)
{
    struct gpu_job *o = dev_alloc(sizeof(*o));

    if (o == NULL) {
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    dev_memset(o, 0, sizeof(*o));
    dev_memcpy(&o->hdr, &j->hdr, sizeof(o->hdr));
    o->ret_orphan = 1;
    o->ret_guest = 1;
    retire_start_job(g, o, r, NULL, VT_RET_OWNER);
    job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
}

/* A proved id for the guest's next LKL_PROOFS read. */
static void
guest_proof_push(struct gpu_dev *g, u32 id)
{
    if (g->proved == NULL || g->nproved >= GPU_RES_MAX)
        return;                                     /* every live resource at most once: cannot overflow */
    g->proved[g->nproved++] = id;
    gpu_cfg_event(g, VGPU_EVENT_LKL_PROOFS);
}

/* A resource's guest-page storage goes: `proved` = the server proved it no longer maps the pages (the record lets them go), else they stay in the record for good. */
static void
gpu_guest_drop(struct gpu_res *r, int proved)
{
    if (r->gents == NULL)
        return;
    if (proved)
        gpu_guest_record(r->gents, r->ngents, r->gbytes, 0);
    dev_free(r->gents);
    r->gents = NULL;
    r->ngents = 0;
    r->gbytes = 0;
}

/* Read and validate the guest's entries of a request at byte `off` (`n` of them): *ents (dev_alloc'ed), *runs (the wire runs), *bytes.  0 or the virtio error to answer. */
static u32
gpu_guest_entries(struct gpu_dev *g, struct gpu_job *j, u64 off, u32 n, struct vgpu_mem_entry **ents, struct vgpu_mem_entry **runs, u32 *nruns, u64 *bytes)
{
    const u64 len = (u64)n * sizeof(**ents);
    int e;

    *ents = NULL;
    *runs = NULL;
    if (n == 0 || n > GPU_GUEST_ENTRIES_MAX || off + len > j->out_bytes) {
        GST_ADD(g, malformed, 1);
        return VGPU_RESP_ERR_INVALID_PARAMETER;
    }
    *ents = dev_alloc((unsigned long)len);
    if (*ents == NULL)
        return VGPU_RESP_ERR_OUT_OF_MEMORY;
    if (jr(j, off, *ents, (u32)len) != (u32)len) {
        e = GB_EINVAL;
    } else {
        e = gpu_guest_runs(*ents, n, GPU_GUEST_UNIT, runs, nruns, bytes);
    }
    if (e != 0) {
        dev_free(*ents);
        *ents = NULL;
        if (e == GB_EINVAL)
            GST_ADD(g, malformed, 1);
        return e == GB_ENOMEM ? VGPU_RESP_ERR_OUT_OF_MEMORY : VGPU_RESP_ERR_INVALID_PARAMETER;
    }
    return 0;
}

static struct gpu_res *
res_find(struct gpu_dev *g, u32 id)
{
    return gpu_res_find(g, id);
}

/* A blob resource (the 3D commands never see a 2D resource: same id space, other kind). */
static struct gpu_res *
res_find_blob(struct gpu_dev *g, u32 id)
{
    struct gpu_res *r = res_find(g, id);

    return r != NULL && r->kind == GRK_BLOB ? r : NULL;
}

/* The owner context while it is still the same LIVE context, else NULL. */
static struct gpu_ctx *
res_owner(struct gpu_dev *g, const struct gpu_res *r)
{
    struct gpu_ctx *c;

    if (r->ctx_slot >= GPU_CTX_TABLE)
        return NULL;
    c = &g->ctx[r->ctx_slot];
    return c->state == GC_LIVE && c->gen == r->ctx_gen ? c : NULL;
}

static u64
res_span(const struct gpu_res *r)
{
    return (r->size + GPU_PAGE - 1) & ~(GPU_PAGE - 1);
}

static void
res_unmap(struct gpu_dev *g, struct gpu_res *r)
{
    if (r->state != GR_MAPPED)
        return;
    (void)lkl_win_release(r->win_id);               /* ENOENT when the window already drained it: fine */
    r->win_id = 0;
    r->state = GR_CREATED;
    GST_SUB(g, blobs_mapped_live, 1);
    GST_ADD(g, blobs_unmapped, 1);
}

static void virgl_free_res(struct gpu_dev *g, struct gpu_res *r);
static int retire_unref(struct gpu_dev *g, struct gpu_job *j, struct gpu_res *r);
/* Free a resource entry: unmap, drop the descriptor (the shared-memory object), the byte accounting.  The server's side is the caller's business. */
static void
res_free(struct gpu_dev *g, struct gpu_res *r)
{
    if (r->kind == GRK_2D) {
        sc_free_res(g, r);
        return;
    }
    if (r->kind == GRK_3D) {
        virgl_free_res(g, r);
        return;
    }
    sc_res_gone(g, r);
    res_unmap(g, r);
    gx_unpublish((u32)(r - g->res));                /* S2: no exporter is inside this descriptor any more */
    vt_fd_close(g, r->fd);
    GST_SUB(g, blobs_live, 1);
    GST_SUB(g, blob_bytes_live, r->size);
    if (r->gents == NULL)
        HV_SUB(r);
    gpu_guest_drop(r, 0);                           /* not proved (retire_finish proves first): the pages stay in the record */
    gpu_res_put(g, r);
    dev_memset(r, 0, sizeof(*r));
    r->fd = -1;
}

/* The live contexts that imported a blob drop it (the owner's UNREF; importers hold no proof of their own for a Venus blob: the owner's proof covers every import).  A virgl context's import of
 * guest pages stays: an UNREF cannot prove its GL reads finished, the retirement releases it with an OWNER proof on that context's connection (virgl_retire_advance). */
static void
blob_drop_imports(struct gpu_dev *g, struct gpu_res *r)
{
    u32 slot;

    if (r->imports[0] == 0 && r->imports[1] == 0)
        return;
    for (slot = 0; slot < GPU_CTX_TABLE; slot++) {
        struct gpu_ctx *ic = &g->ctx[slot];

        if (!res_has_import(r, slot))
            continue;
        if (r->gents != NULL && ic->state == GC_LIVE && ic->capset_id != GPU_CAPSET_ID)
            continue;
        res_clear_import(r, slot);
        GST_SUB(g, imports_live, 1);
        if (ic->state != GC_LIVE)
            continue;
        GST_ADD(g, import_unrefs, 1);
        if (ctx_post(g, ic, r->srv_id) != 0)
            ctx_lose(g, ic, GL_BLOB);
    }
}

/* A Venus blob over the guest's own pages (docs/PS5_GPU_GUEST_MEMORY.md): RESOURCE_CREATE_BLOB_PAGES on the context's connection.  The server maps the runs; the guest maps the same pages itself
 * (never MAP_BLOB).  The request goes out one chunk at a time and every answer is awaited like a HOST3D blob's (c->blob, the context parked, the worker free for every other context): the server maps
 * a chunk's pages before it answers.  A refusal leaves the pages the guest's (OUT_OF_MEMORY); EIO or a broken connection leaves it uncertain whether the server mapped them: they stay in the record
 * (UNSPEC: never reuse). */
static void blob_pages_step(struct gpu_dev *g, struct gpu_ctx *c);

/* The pending BLOB_PAGES ends: its runs and reservation go; the entries stay only in a resource that holds them. */
static void
blob_pages_end(struct gpu_ctx *c, int uncertain)
{
    if (uncertain)
        gpu_guest_record(c->blob.ents, c->blob.nents, c->blob.gbytes, 1);   /* the server may hold a partial mapping: never given back */
    if (c->blob.ents != NULL)
        dev_free(c->blob.ents);
    dev_free(c->blob.runs);
    c->blob.ents = c->blob.runs = NULL;
}

/* A guest-page blob is not made; nothing of it is mapped.  Its program did not wait for the answer of a create with a ticket and may use the blob in what it sent since: there the context ends. */
static void
blob_pages_refuse(struct gpu_dev *g, struct gpu_job *j, struct gpu_ctx *c, u32 ticket, u32 type)
{
    GST_ADD(g, blob_errors, 1);
    job_err(g, j, type);
    if (ticket != 0)
        ctx_lose(g, c, GL_BLOB);
}

/* The new tickets of an answer, in the form the guest gets them: [n, first, units].  Each takes a resource slot now, so that the core cannot be the one that refuses the blob; without slots to spare the guest
 * waits for its next answers. */
static void
blob_tickets_take(struct gpu_dev *g, struct gpu_ctx *c, const u32 *grant, u32 *out)
{
    u32 n = grant[0];

    if (n > VT_BLOB_TICKETS_MAX || c->tickets + n > VT_BLOB_TICKETS_MAX || g->res_nfree < g->res_promised + n)
        n = 0;
    c->tickets += n;
    g->res_promised += n;
    out[0] = n;
    out[1] = grant[1];
    out[2] = grant[2];
}

/* The chunk of the pending blob's runs that begins at `start`. */
static int
blob_chunk_start(struct gpu_dev *g, struct gpu_ctx *c, u32 start)
{
    const int tickets = c->blob.nhead == 7;

    return vt_runs_chunk_start(g, &c->c, tickets ? VT_CMD_RESOURCE_CREATE_BLOB_TICKET : VT_CMD_RESOURCE_CREATE_BLOB_PAGES, c->blob.head, c->blob.nhead, c->blob.runs, c->blob.nruns, start,
                               &c->blob.next, tickets ? 5 : 2);
}

static void
blob_create_pages(struct gpu_dev *g, struct gpu_job *j, struct gpu_ctx *c, const struct vgpu_res_create_blob *cmd, int report, u32 ticket)
{
    struct vgpu_mem_entry *ents, *runs;
    struct gpu_res *r;
    u32 nruns = 0, err;
    u64 bytes = 0;
    int e;

    if (ticket != 0) {
        if (c->tickets == 0) {
            GST_ADD(g, malformed, 1);
            blob_pages_refuse(g, j, c, ticket, VGPU_RESP_ERR_INVALID_PARAMETER);
            return;
        }
        c->tickets--;
        g->res_promised--;
    }
    if (cmd->resource_id == 0 || gpu_res_id_taken(g, cmd->resource_id)) {
        blob_pages_refuse(g, j, c, ticket, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        return;
    }
    err = gpu_guest_entries(g, j, sizeof(*cmd), cmd->nr_entries, &ents, &runs, &nruns, &bytes);
    if (err == 0 && bytes < cmd->size) {
        GST_ADD(g, malformed, 1);
        dev_free(ents);
        dev_free(runs);
        err = VGPU_RESP_ERR_INVALID_PARAMETER;
    }
    if (err != 0) {
        blob_pages_refuse(g, j, c, ticket, err);
        return;
    }
    r = gpu_res_get(g);
    if (r == NULL) {
        dev_free(ents);
        dev_free(runs);
        blob_pages_refuse(g, j, c, ticket, VGPU_RESP_ERR_OUT_OF_MEMORY);
        return;
    }
    r->id = cmd->resource_id;
    r->size = cmd->size;
    r->flags = cmd->blob_flags;
    c->blob.job = j;
    c->blob.res = r;
    c->blob.report = report;
    c->blob.ents = ents;
    c->blob.runs = runs;
    c->blob.nents = cmd->nr_entries;
    c->blob.nruns = nruns;
    c->blob.gbytes = bytes;
    c->blob.head[0] = VT_BLOB_TYPE_HOST3D;
    c->blob.head[1] = cmd->blob_flags;
    c->blob.head[2] = (u32)cmd->size;
    c->blob.head[3] = (u32)(cmd->size >> 32);
    c->blob.head[4] = (u32)cmd->blob_id;
    c->blob.head[5] = (u32)(cmd->blob_id >> 32);
    c->blob.head[6] = ticket;
    c->blob.nhead = g->blob_tickets || ticket != 0 ? 7 : 6;
    g->pending_blobs++;
    watch_pause(g, c);
    GPU_PF_WAIT(j, GPF_WAIT_BLOB_REPLY, cmd->resource_id);
    {
        struct gpu_hold h;

        gpu_hold_begin(g, &h, &c->c, c, j);
        e = blob_chunk_start(g, c, 0);
        gpu_hold_end(g, &h);
    }
    if (e != 0) {
        vs_status_fail(g, c, "blob-pages/send", e);
        return;
    }
    vs_pending_set(g, c);
    blob_pages_step(g, c);
}

static void
blob_pages_step(struct gpu_dev *g, struct gpu_ctx *c)
{
    struct gpu_job *j = c->blob.job;
    struct gpu_res *r = c->blob.res;
    const u32 ticket = c->blob.head[6];
    u32 st = 0, srv;
    int e;

    for (;;) {
        watch_pause(g, c);
        e = vt_fixed_step(g, &c->c, 0, &st);
        if (e == GB_EAGAIN) {
            e = watch_arm(g, c);
            if (e != 0)
                vs_status_fail(g, c, "blob-pages/watch", e);
            return;
        }
        if (e != 0) {
            vs_status_fail(g, c, "blob-pages/reply", e);
            return;
        }
        srv = c->c.fixed.rx[3];
        if (st != 0 || c->blob.next == c->blob.nruns)
            break;
        c->c.fixed.len = 0;                         /* this chunk is answered: the next one goes out */
        {
            struct gpu_hold h;

            gpu_hold_begin(g, &h, &c->c, c, j);
            e = blob_chunk_start(g, c, c->blob.next);
            gpu_hold_end(g, &h);
        }
        if (e != 0) {
            vs_status_fail(g, c, "blob-pages/send", e);
            return;
        }
    }
    if (st == 0 && (srv == 0 || (ticket != 0 && srv != ticket))) {
        vs_status_fail(g, c, "blob-pages/id", GB_EPROTO);
        return;
    }
    vs_pending_clear(g, c);
    GPU_PF_UNWAIT(j);
    c->blob.job = NULL;
    g->pending_blobs--;
    if (st != 0) {
        gpu_res_put(g, r);
        blob_pages_end(c, st == GB_EIO);         /* EIO: the server could not unmap what it placed */
        blob_pages_refuse(g, j, c, ticket, st == GB_EIO ? VGPU_RESP_ERR_UNSPEC : VGPU_RESP_ERR_OUT_OF_MEMORY);
        if (c->state == GC_LIVE && watch_arm(g, c) != 0)
            ctx_lose(g, c, GL_WATCH_ARM);
        ctx_reply_resumed(g, c);
        return;
    }
    r->state = GR_CREATED;
    r->kind = GRK_BLOB;
    r->srv_id = srv;
    r->ctx_slot = ctx_slot(g, c);
    r->ctx_gen = c->gen;
    r->attached = 1;
    r->gents = c->blob.ents;
    r->ngents = c->blob.nents;
    r->gbytes = c->blob.gbytes;
    c->blob.ents = NULL;                            /* the resource holds them now */
    gpu_guest_record(r->gents, r->ngents, r->gbytes, 1);
    blob_pages_end(c, 0);
    gpu_res_publish(g, r);
    GST_ADD(g, blobs_created, 1);
    GST_ADD(g, blobs_live, 1);
    GST_ADD(g, blob_bytes_live, r->size);
    gpu_pk32(&gpu_gx.pk_blobs, GST_GET(g, blobs_live));
    gpu_pk64(&gpu_gx.pk_bytes, GST_GET(g, blob_bytes_live));
    if (c->blob.report) {
        u32 out[4] = { srv, 0, 0, 0 };

        if (c->blob.nhead == 7)
            blob_tickets_take(g, c, &c->c.fixed.rx[4], out + 1);
        job_reply(g, j, VGPU_RESP_OK_NODATA, out, sizeof(out));
    } else {
        job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
    }
    if (watch_arm(g, c) != 0)
        ctx_lose(g, c, GL_WATCH_ARM);
    ctx_reply_resumed(g, c);
}

static void
do_blob_create(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_res_create_blob cmd;
    struct gpu_ctx *c;
    u32 virgl_id, ticket = 0;
    int e, report;

    LKL_FT_SPAN("gpu.blob_wait", j->ft_enq, lkl_ft_tsc());     /* the guest's synchronous CREATE_BLOB wait (10 s in virtgpu_vq.c) includes this queue time */
    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd)) {
        dev_memset(&cmd, 0, sizeof(cmd));
        report = 0;
    } else {
        report = (cmd.blob_flags & VGPU_BLOB_FLAG_LKL_REPORT_ID) != 0;
        cmd.blob_flags &= ~VGPU_BLOB_FLAG_LKL_REPORT_ID;
        if ((cmd.blob_flags & VGPU_BLOB_FLAG_LKL_TICKET) != 0 && cmd.nr_entries != 0 && (j->hdr.flags & VGPU_FLAG_FENCE) == 0 && (ticket = (u32)j->hdr.fence_id) != 0)
            cmd.blob_flags &= ~VGPU_BLOB_FLAG_LKL_TICKET;
    }
    /* a blob over the guest's pages is as big as those pages: the driver offers games allocations of up to 4 GiB */
    if (cmd.size == 0 || (cmd.nr_entries == 0 && cmd.size > GPU_BLOB_MAX) ||
        (cmd.blob_flags & ~(VGPU_BLOB_FLAG_MAPPABLE | VGPU_BLOB_FLAG_SHAREABLE | VGPU_BLOB_FLAG_CROSS_DEVICE)) != 0) {
        GST_ADD(g, malformed, 1);
        GPU_BLOB_LOG("ps5: gpu blob refused (malformed) ctx=%u res=%u mem=%u fl=%x size=%llx nr=%u\n", j->hdr.ctx_id, cmd.resource_id, cmd.blob_mem, cmd.blob_flags,
                    (unsigned long long)cmd.size, cmd.nr_entries);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);   /* nothing was sent: any pages are the guest's (ERR_UNSPEC would make it keep them) */
        return;
    }
    if (cmd.blob_mem != VGPU_BLOB_MEM_HOST3D) {
        GST_ADD(g, blob_errors, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);   /* GUEST and HOST3D_GUEST blobs are not offered; nothing was sent */
        return;
    }
    c = ctx_find(g, j->hdr.ctx_id);
    if (c == NULL) {
        job_err(g, j, VGPU_RESP_ERR_INVALID_CONTEXT_ID);
        return;
    }
    if (c->state != GC_LIVE) {
        GST_ADD(g, blob_errors, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_CONTEXT_ID);  /* a lost context: nothing was sent (ERR_UNSPEC means "the server may map the pages") */
        return;
    }
    if (cmd.nr_entries != 0) {
        if (c->capset_id != GPU_CAPSET_ID) {        /* guest pages are a Venus allocation; virgl storage is CREATE_3D_STORAGE */
            GST_ADD(g, malformed, 1);
            job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
            return;
        }
        blob_create_pages(g, j, c, &cmd, report, ticket);
        return;
    }
    /* vrend's GL command stream names the Linux resource id verbatim.  A
     * virgl HOST3D blob must use that exact id on the renderer too; capset 4
     * keeps its original six-word vtest contract and server-assigned id. */
    virgl_id = c->capset_id == GPU_CAPSET_ID ? 0 : cmd.resource_id;
    if (virgl_id && (cmd.resource_id >= 0x80000000u ||
                     cmd.size > GPU_VIRGL_HOST3D_BLOB_MAX)) {
        GST_ADD(g, malformed, 1);
        GPU_BLOB_LOG("ps5: gpu blob refused (virgl id/size) ctx=%u res=%u size=%llx fl=%x\n", j->hdr.ctx_id, cmd.resource_id, (unsigned long long)cmd.size, cmd.blob_flags);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    if (cmd.resource_id == 0 || gpu_res_id_taken(g, cmd.resource_id)) {
        job_err(g, j, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        return;
    }
    c->blob.res = gpu_res_get(g);
    if (c->blob.res == NULL) {
        GST_ADD(g, blob_errors, 1);
        job_err(g, j, VGPU_RESP_ERR_OUT_OF_MEMORY);
        return;
    }
    c->blob.job = j;
    c->blob.res->id = cmd.resource_id;
    c->blob.res->size = cmd.size;
    c->blob.res->flags = cmd.blob_flags;
    c->blob.report = report;
    g->pending_blobs++;
    watch_pause(g, c);
    GPU_PF_WAIT(j, GPF_WAIT_BLOB_REPLY, cmd.resource_id);
    GPU_PF_DO(c->c.pf_job = j->pf_id);
    e = vt_blob_start(g, &c->c, cmd.blob_flags, cmd.size, cmd.blob_id, virgl_id);
    GPU_PF_DO(c->c.pf_job = 0);
    if (e != 0) {
        vs_status_fail(g, c, "blob/start", e);
        return;
    }
    vs_pending_set(g, c);
    blob_status_step(g, c);
}

static void
blob_status_step(struct gpu_dev *g, struct gpu_ctx *c)
{
    struct gpu_job *j = c->blob.job;
    struct gpu_res *r = c->blob.res;
    struct vt_blob_reply reply;
    int e;

    watch_pause(g, c);
    e = vt_blob_step(g, &c->c, &reply);
    if (e != 0) {
        if (e == GB_EAGAIN)
            e = watch_arm(g, c);
        if (e != 0)
            vs_status_fail(g, c, "blob/reply", e);
        return;
    }
    vs_pending_clear(g, c);
    GPU_PF_UNWAIT(j);
    c->blob.job = NULL;
    g->pending_blobs--;
    if (reply.peer_errno != 0) {
        GST_ADD(g, blob_errors, 1);
        GPU_BLOB_LOG("ps5: gpu blob refused by server ctx=%u res=%u size=%llx flags=%x errno=%u\n",
                     c->id, r->id, (unsigned long long)r->size, r->flags, reply.peer_errno);
        gpu_res_put(g, r);
        if (watch_arm(g, c) != 0)
            ctx_lose(g, c, GL_WATCH_ARM);
        job_err(g, j, reply.peer_errno == GB_ENOMEM ? VGPU_RESP_ERR_OUT_OF_MEMORY : VGPU_RESP_ERR_INVALID_PARAMETER);
        ctx_reply_resumed(g, c);
        return;
    }
    {
        void *td = dev_curthread(), *fp;
        lkl_u64 osize;
        lkl_u32 oflags;

        e = DK(fget)(td, reply.fd, NULL, &fp);
        if (e == 0) {
            e = DK(shm_file_info)(fp, &osize, &oflags);
            (void)DK(fdrop)(fp, td);
            if (e == 0 && osize < r->size)
                e = GB_EINVAL;
        }
        if (e != 0) {
            GST_ADD(g, blob_errors, 1);
            vt_fd_close(g, reply.fd);
            gpu_res_put(g, r);
            if (ctx_post(g, c, reply.res_id) != 0 || watch_arm(g, c) != 0)
                ctx_lose(g, c, GL_BLOB);
            job_err(g, j, VGPU_RESP_ERR_UNSPEC);
            ctx_reply_resumed(g, c);
            return;
        }
    }
    r->state = GR_CREATED;
    r->srv_id = reply.res_id;
    r->ctx_slot = ctx_slot(g, c);
    r->ctx_gen = c->gen;
    r->virgl_blob = c->capset_id != GPU_CAPSET_ID;
    r->attached = 1;
    r->fd = reply.fd;
    gpu_res_publish(g, r);
    gx_publish((u32)(r - g->res), r->id, r->fd);
    GST_ADD(g, blobs_created, 1);
    GST_ADD(g, blobs_live, 1);
    GST_ADD(g, blob_bytes_live, r->size);
    gpu_pk32(&gpu_gx.pk_blobs, GST_GET(g, blobs_live));
    gpu_pk64(&gpu_gx.pk_bytes, GST_GET(g, blob_bytes_live));
    HV_ADD(g, r);
    if (watch_arm(g, c) != 0) {
        ctx_lose(g, c, GL_WATCH_ARM);               /* the blob itself stays: it is valid but stale */
    }
    if (c->blob.report) {
        u32 ids[2] = { reply.res_id, 0 };

        job_reply(g, j, VGPU_RESP_OK_NODATA, ids, sizeof(ids));
    } else {
        job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
    }
    ctx_reply_resumed(g, c);
}

static void
do_blob_map(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_res_map_blob cmd;
    struct gpu_res *r;
    struct lkl_win_info info;
    struct vgpu_resp_map_info mi;
    u64 span;
    int e;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd)) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    r = res_find_blob(g, cmd.resource_id);
    if (r == NULL) {
        job_err(g, j, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        return;
    }
    span = res_span(r);
    if (r->state != GR_CREATED || !(r->flags & VGPU_BLOB_FLAG_MAPPABLE) || (cmd.offset & (GPU_PAGE - 1)) != 0 ||
        r->gents != NULL ||                                     /* the guest maps its own pages */
        cmd.offset > g->cfg.region_bytes || span > g->cfg.region_bytes - cmd.offset) {
        GPU_BLOB_LOG("ps5: gpu blob map refused res=%u off=%llx span=%llx state=%u fl=%x region=%llx\n", cmd.resource_id, (unsigned long long)cmd.offset, (unsigned long long)span, r->state,
                     r->flags, (unsigned long long)g->cfg.region_bytes);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    e = lkl_win_import_fd_at(r->fd, LKL_GPU_REGION_BASE + cmd.offset, span, &info);
    if (e != 0) {
        GST_ADD(g, blob_errors, 1);
        GPU_BLOB_LOG("ps5: gpu blob map failed res=%u off=%llx span=%llx err=%d\n", cmd.resource_id, (unsigned long long)cmd.offset, (unsigned long long)span, e);
        /* EEXIST: the range overlaps another mapped blob (the window table is the one place that knows every Linux-visible range, in O(log n)) */
        job_err(g, j, e == GB_EEXIST ? VGPU_RESP_ERR_INVALID_PARAMETER :
                      e == GB_ENOMEM || e == GB_ENOSPC || e == 27 ? VGPU_RESP_ERR_OUT_OF_MEMORY : VGPU_RESP_ERR_UNSPEC);
        return;
    }
    r->state = GR_MAPPED;
    r->offset = cmd.offset;
    r->win_id = info.id;
    GST_ADD(g, blobs_mapped, 1);
    GST_ADD(g, blobs_mapped_live, 1);
    dev_memset(&mi, 0, sizeof(mi));
    mi.map_info = VGPU_MAP_CACHE_CACHED;
    job_reply(g, j, VGPU_RESP_OK_MAP_INFO, &mi.map_info, 8);
}

static void
do_blob_unmap(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_res_ref cmd;
    struct gpu_res *r;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd)) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    r = res_find_blob(g, cmd.resource_id);
    if (r == NULL) {
        job_err(g, j, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        return;
    }
    if (r->state != GR_MAPPED) {
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    res_unmap(g, r);
    job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
}

static void
do_res_unref(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_res_ref cmd;
    struct gpu_res *r;
    struct gpu_ctx *c;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd)) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    r = res_find(g, cmd.resource_id);
    if (r == NULL) {
        job_err(g, j, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        return;
    }
    if (retire_unref(g, j, r))
        return;
    if (r->kind == GRK_2D) {
        sc_free_res(g, r);
        job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
        return;
    }
    if (r->kind == GRK_3D) {
        virgl_free_res(g, r);
        job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
        return;
    }
    sc_res_gone(g, r);
    res_unmap(g, r);
    blob_drop_imports(g, r);                        /* importing contexts drop their copies before the owner unrefs */
    c = res_owner(g, r);
    if (r->gents != NULL) {
        /* Guest pages: the owner's connection (while it lives) unrefs, now or, while it owes a reply (another blob being mapped, a ring wait), as soon as it is free; the proof that no GPU
         * memory maps them any more comes later (guest_proof_start).  The guest is answered now either way. */
        if (c != NULL && ctx_post(g, c, r->srv_id) != 0) {
            job_err(g, j, VGPU_RESP_ERR_UNSPEC);   /* as without memory for the proof: the id never comes back, the pages stay recorded */
            return;
        }
        guest_proof_start(g, j, r);
        return;
    }
    if (c != NULL && ctx_post(g, c, r->srv_id) != 0)
        ctx_lose(g, c, GL_BLOB);                    /* closing the connection drops the resource on the server */
    res_free(g, r);
    GST_ADD(g, blobs_unref, 1);
    job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
}

static void virgl_attach(struct gpu_dev *g, struct gpu_job *j, struct gpu_ctx *c, struct gpu_res *r, int attach);
static void
do_attach(struct gpu_dev *g, struct gpu_job *j, int attach)
{
    struct vgpu_res_ref cmd;
    struct gpu_res *r;
    struct gpu_ctx *c;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd)) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    c = ctx_find(g, j->hdr.ctx_id);
    if (c == NULL) {
        job_err(g, j, VGPU_RESP_ERR_INVALID_CONTEXT_ID);
        return;
    }
    r = res_find(g, cmd.resource_id);
    if (r != NULL && r->kind == GRK_3D) {
        virgl_attach(g, j, c, r, attach);
        return;
    }
    if (r != NULL && r->kind == GRK_2D) {
        int e = 0;

        if (g->config[12] != 3) {
            job_err(g, j, VGPU_RESP_ERR_INVALID_RESOURCE_ID); /* Venus-only path is unchanged */
            return;
        }
        if (c->state != GC_LIVE) {
            job_err(g, j, VGPU_RESP_ERR_UNSPEC);
            return;
        }
        if (c->capset_id == GPU_CAPSET_ID) {
            r->attached = attach ? 1u : 0u;        /* dual-capset Venus context: no virgl mirror */
            job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
            return;
        }
        /* The guest kernel attaches every dumb buffer to the context of the file that opens it, whether that program ever renders or not: the texture (a copy of
         * every later transfer) is made once the context sends a command stream (ctx_mirror_wanted). */
        if (attach && !c->renders) {
            r->wants[ctx_slot(g, c) / 64u] |= 1ull << (ctx_slot(g, c) % 64u);
            c->wants2d = 1;
            job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
            return;
        }
        if (!attach)
            r->wants[ctx_slot(g, c) / 64u] &= ~(1ull << (ctx_slot(g, c) % 64u));
        if (attach)
            {
                struct gpu_hold h;

                gpu_hold_begin(g, &h, &g->virgl_anchor, NULL, j);
                e = gpu_virgl_mirror_create(g, r);
                gpu_hold_end(g, &h);
            }
        if (c->state != GC_LIVE) {
            job_err(g, j, VGPU_RESP_ERR_UNSPEC);
            return;
        }
        if (e != 0) {
            /* The unmirrorable or unavailable-server case is harmless for
             * dumb GEM.  QEMU does not make the guest's CTX_ATTACH fail. */
            if (e == GB_EINVAL || e == GB_ENOENT || e == GB_ECONNREFUSED ||
                e == GB_ECONNRESET || e == GB_EPIPE || e == GB_ETIMEDOUT) {
                g->virgl_mirror_fallbacks++;
                job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
                return;
            }
            job_err(g, j, VGPU_RESP_ERR_UNSPEC);
            return;
        }
        if (g->virgl_anchor.fd >= 0 && r->ctx_gen == g->virgl_anchor_gen &&
            (attach || res_has_import(r, ctx_slot(g, c)))) {
            virgl_attach(g, j, c, r, attach);
            return;
        }
        job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
        return;
    }
    r = res_find_blob(g, cmd.resource_id);
    if (r == NULL) {
        job_err(g, j, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        return;
    }
    if (r->ctx_slot != ctx_slot(g, c) || r->ctx_gen != c->gen) {
        /* Venus and virgl contexts consume the same SHM object, but through
         * separate renderer contexts.  Import under the Venus server ID:
         * guest PIPE_RESOURCE_SET_TYPE refers to that high-half ID.  Keep
         * the import until DETACH, UNREF, or connection teardown. */
        u32 slot = ctx_slot(g, c);
        int e;

        if (c->state != GC_LIVE || !c->can_import || r->state == GR_FREE ||
            !(r->flags & VGPU_BLOB_FLAG_SHAREABLE) || (r->fd < 0 && r->gents == NULL)) {
            job_err(g, j, c->state != GC_LIVE ? VGPU_RESP_ERR_UNSPEC : VGPU_RESP_ERR_INVALID_RESOURCE_ID);
            return;
        }
        if (!attach) {
            if (r->retiring != NULL && r->retiring->ret_guest) {
                job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);   /* its import is dropped by the proof, or is already */
                return;
            }
            if (!res_has_import(r, slot)) {
                job_err(g, j, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
                return;
            }
            if (r->gents != NULL && c->capset_id != GPU_CAPSET_ID) {
                job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);   /* guest pages in a virgl context: only an OWNER proof may drop the alias, the blob's retirement asks for it */
                return;
            }
            e = ctx_post(g, c, r->srv_id);
            res_clear_import(r, slot);
            GST_SUB(g, imports_live, 1);
            GST_ADD(g, import_unrefs, 1);
            if (e != 0)
                ctx_lose(g, c, GL_BLOB);
            job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
            return;
        }
        if (res_has_import(r, slot)) {                   /* attached already */
            job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
            return;
        }
        /* The server answers only once the producer's submitted GPU work finished, which may need this worker (a ring notify): the importing context alone waits. */
        watch_pause(g, c);
        e = vt_import_start(g, &c->c, r->srv_id, r->size, r->gents != NULL ? -1 : r->fd);
        if (e != 0) {
            if (e != GB_ECANCELED)
                GPU_IO_ERR(g);
            GST_ADD(g, import_errors, 1);
            ctx_lose(g, c, gpu_lost_from_errno(e, GL_BLOB));
            job_err(g, j, VGPU_RESP_ERR_UNSPEC);
            return;
        }
        c->attach_job = j;
        c->attach_id = r->id;
        c->attach_import = r->srv_id;
        GPU_PF_WAIT(j, GPF_WAIT_IMPORT_REPLY, r->id);
        g->pending_attaches++;
        vs_pending_set(g, c);
        e = watch_arm(g, c);
        if (e != 0)
            vs_status_fail(g, c, "event/import-watch", e);
        return;
    }
    if (c->state != GC_LIVE) {
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    r->attached = attach ? 1u : 0u;
    job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
}

#include "dev_gpu_virgl.inc"
#include "dev_gpu_pipe.inc"

/* ---- guest memory: limits, sizes, the pool (docs/PS5_GPU_GUEST_MEMORY.md) ---------------------------------------------------------------------------- */

/* The connection of the server-global requests, opened on first use; a wire error closes it (the next request opens a new one). */
static int
mem_conn_get(struct gpu_dev *g)
{
    int e;

    if (g->mem_conn.fd >= 0)
        return 0;
    {
        struct gpu_hold *hold = g->mem_conn.hold;    /* a region's connection stays its own across the connect */
        const u8 held = g->mem_conn.held;

        e = vt_connect(g, &g->mem_conn);
        g->mem_conn.hold = hold;
        g->mem_conn.held = held;
    }
    g->mem_conn.teardown = __atomic_load_n(&g->stopping, __ATOMIC_ACQUIRE) != 0;   /* the teardown's release requests are bounded by their own deadline, not ended by the stop */
    if (e == 0)
        e = vt_handshake(g, &g->mem_conn);
    if (e != 0)
        vt_close(g, &g->mem_conn);
    return e;
}

static void
do_lkl_set_limits(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_lkl_set_limits cmd;
    u32 st = 0;
    int e, again;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd)) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    e = mem_conn_get(g);
    if (e == 0)
        e = vt_set_limits(g, &g->mem_conn, cmd.game_heap, cmd.gl_vram, &st);
    if (e != 0) {
        vt_close(g, &g->mem_conn);
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    if (st != 0) {
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    again = g->game_heap != 0 && g->pool_sub.fd >= 0;
    g->game_heap = cmd.game_heap;
    g->gl_vram = cmd.gl_vram;
    if (again) {                                    /* what the next Vulkan program is told: no capset depends on it (gl_vram does not change) */
        job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
        return;
    }
    /* The server's capsets follow the limits, and its devices can exist now that the guest gave its pool chunks: Venus is read again, virgl initialised (contract: boot ordering). */
    e = capset_fetch(g, 1);
    if (e == 0)
        e = sc_rb_thread_start(g);                  /* virgl scanouts read back from now on */
    job_reply(g, j, e == 0 ? VGPU_RESP_OK_NODATA : VGPU_RESP_ERR_UNSPEC, NULL, 0);
}

/* SIZE_3D, POOL_GIVE and MOVE wait for the server without holding the worker (it computes the layout under its renderer lock, maps a chunk's pages, waits for the GPU before it answers): the
 * request is a fixed transaction on mem_conn, its answer an event; the jobs that need mem_conn meanwhile wait in mem_head and run, in order, when it is free again. */
static void mem_step(struct gpu_dev *g, int broken);

static int
mem_watch_arm(struct gpu_dev *g)
{
    return socket_watch_arm(g, &g->mem_conn, GPU_CK_MEM, 0, &g->mem_armed, &g->mem_watch_gen);
}

static void
mem_close(struct gpu_dev *g)
{
    socket_watch_pause(g, &g->mem_conn, &g->mem_armed, &g->mem_watch_gen);
    vt_close(g, &g->mem_conn);
}

static int
mem_job(u32 type)
{
    switch (type) {
    case VGPU_CMD_LKL_SET_LIMITS:
    case VGPU_CMD_LKL_SIZE_3D:
    case VGPU_CMD_LKL_POOL_GIVE:
    case VGPU_CMD_LKL_POOL_TAKE:
    case VGPU_CMD_LKL_MOVE:
        return 1;
    default:
        return 0;
    }
}

/* The jobs that use mem_conn: while a request is in flight on it they wait in mem_head (1 = parked). */
static int
mem_busy_park(struct gpu_dev *g, struct gpu_job *j)
{
    if (!mem_job(j->hdr.type))
        return 0;
    retire_park(j, &g->mem_head, &g->mem_tail);
    return 1;
}

/* The request in flight ends: mem_conn is free, the waiting jobs run in their order, a guest-blob proof that waited for the wire asks now. */
static void
mem_end(struct gpu_dev *g)
{
    struct gpu_job *h = g->mem_head, *t = g->mem_tail;

    socket_watch_pause(g, &g->mem_conn, &g->mem_armed, &g->mem_watch_gen);
    g->mem_conn.fixed.len = 0;
    dev_memset(&g->mq, 0, sizeof(g->mq));
    if (__atomic_load_n(&g->stopping, __ATOMIC_ACQUIRE))
        return;                                     /* the teardown drops the waiting jobs itself */
    g->mem_head = g->mem_tail = NULL;
    if (h != NULL)
        replay_jobs(g, h, t);
    retire_resume(g);
}

/* The pages a POOL_GIVE or MOVE gives the server stay recorded for good: it may hold part of them. */
static void
mem_uncertain(const struct gpu_job *j, const struct vgpu_mem_entry *ents, u32 n, u64 bytes)
{
    const int move = j->hdr.type == VGPU_CMD_LKL_MOVE;

    gpu_guest_record(move ? ents + n / 2 : ents, move ? n / 2 : n, move ? bytes / 2 : bytes, 1);
}

/* A wire error (or the teardown) ends the request in flight: its pages stay recorded, the job is answered UNSPEC. */
static void
mem_fail(struct gpu_dev *g)
{
    struct gpu_job *j = g->mq.job;

    if (g->mq.ents != NULL) {
        mem_uncertain(j, g->mq.ents, g->mq.nents, g->mq.bytes);
        dev_free(g->mq.ents);
        dev_free(g->mq.runs);
    }
    mem_close(g);
    mem_end(g);
    if (__atomic_load_n(&g->stopping, __ATOMIC_ACQUIRE))
        job_put(g, j);
    else
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
}

/* A job that talks to the server on mem_conn: its calls (the connect's handshake, a send into a full socket, a reply) may give the device away. */
static void
mem_region(struct gpu_dev *g, struct gpu_job *j, void (*fn)(struct gpu_dev *, struct gpu_job *))
{
    struct gpu_hold h;

    gpu_hold_begin(g, &h, &g->mem_conn, NULL, j);
    h.limits = j->hdr.type == VGPU_CMD_LKL_SET_LIMITS;
    fn(g, j);
    gpu_hold_end(g, &h);
}

static void
do_lkl_size_3d(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_res_create_3d cmd;
    int e;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd)) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    e = mem_conn_get(g);
    if (e == 0)
        e = vt_size_3d_start(g, &g->mem_conn, &cmd);
    if (e != 0) {
        mem_close(g);
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    g->mq.job = j;
    mem_step(g, 0);
}

/* The entry [addr, addr + len) of a resource's guest pages, cut out of a longer one if need be; NULL: they are not part of it, or there is no memory (*err). */
static struct vgpu_mem_entry *
gpu_guest_entry(struct gpu_res *r, u64 addr, u32 len, u32 *err)
{
    struct vgpu_mem_entry *out, whole;
    u32 at, k = 0, before, after;

    for (at = 0; r != NULL && r->gents != NULL && at < r->ngents; at++)
        if (r->gents[at].addr <= addr && addr + len <= r->gents[at].addr + r->gents[at].length)
            break;
    if (r == NULL || r->gents == NULL || at == r->ngents) {
        *err = VGPU_RESP_ERR_INVALID_PARAMETER;
        return NULL;
    }
    whole = r->gents[at];
    before = (u32)(addr - whole.addr);
    after = whole.length - before - len;
    if (before == 0 && after == 0)
        return &r->gents[at];
    out = dev_alloc((unsigned long)(r->ngents + 2) * sizeof(*out));
    if (out == NULL) {
        *err = VGPU_RESP_ERR_OUT_OF_MEMORY;
        return NULL;
    }
    for (u32 i = 0; i < at; i++)
        out[k++] = r->gents[i];
    if (before != 0)
        out[k++] = (struct vgpu_mem_entry){ whole.addr, before, 0 };
    out[k++] = (struct vgpu_mem_entry){ addr, len, 0 };
    if (after != 0)
        out[k++] = (struct vgpu_mem_entry){ addr + len, after, 0 };
    for (u32 i = at + 1; i < r->ngents; i++)
        out[k++] = r->gents[i];
    dev_free(r->gents);
    r->gents = out;
    r->ngents = k;
    return &out[at + (before != 0)];
}

/* The server moved the first half of the entries to the second: the resources' pages and the record follow. */
static void
mem_moved(struct gpu_dev *g, const struct vgpu_mem_entry *ents, u32 n)
{
    u32 i, err;

    for (i = 0; i < n / 2; i++) {
        struct vgpu_mem_entry *e = gpu_guest_entry(res_find_blob(g, ents[i].pad), ents[i].addr, ents[i].length, &err);

        gpu_guest_record(&ents[n / 2 + i], 1, ents[i].length, 1);
        if (e == NULL)
            continue;                               /* cannot happen, do_lkl_move cut it: both stay recorded */
        e->addr = ents[n / 2 + i].addr;
        gpu_guest_record(&ents[i], 1, ents[i].length, 0);
    }
}

static void
mem_step(struct gpu_dev *g, int broken)
{
    struct gpu_job *j = g->mq.job;
    const u32 cmd = j->hdr.type == VGPU_CMD_LKL_MOVE ? VT_CMD_GUEST_PAGES_MOVE : VT_CMD_POOL_GIVE;
    u32 st = 0;
    int e = broken ? GB_ECONNRESET : 0;

    for (;;) {
        if (e == 0)
            e = vt_fixed_step(g, &g->mem_conn, 0, &st);
        if (e == GB_EAGAIN) {
            e = mem_watch_arm(g);
            if (e == 0)
                return;
        }
        if (e != 0) {
            mem_fail(g);
            return;
        }
        if (j->hdr.type == VGPU_CMD_LKL_SIZE_3D || st != 0 || g->mq.next == g->mq.nruns)
            break;
        g->mem_conn.fixed.len = 0;                  /* this chunk is answered: the next one goes out */
        {
            struct gpu_hold h;

            gpu_hold_begin(g, &h, &g->mem_conn, NULL, g->mq.job);
            e = vt_runs_chunk_start(g, &g->mem_conn, cmd, &g->mq.chunk, 1, g->mq.runs, g->mq.nruns, g->mq.next, &g->mq.next, 1);
            gpu_hold_end(g, &h);
        }
    }
    if (j->hdr.type == VGPU_CMD_LKL_SIZE_3D) {
        struct { u64 bytes; u32 alignment, pad; } out = { 0, 0, 0 };
        const int full = g->mem_conn.fixed.rx_len == 6u * sizeof(u32);

        if (st == 0 && !full) {                     /* success without the size: the wire is out of step */
            mem_fail(g);
            return;
        }
        out.bytes = (u64)g->mem_conn.fixed.rx[3] | (u64)g->mem_conn.fixed.rx[4] << 32;
        out.alignment = g->mem_conn.fixed.rx[5];
        mem_end(g);
        if (st != 0)
            job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        else
            job_reply(g, j, VGPU_RESP_LKL_SIZE, &out, sizeof(out));
        return;
    }
    {   /* POOL_GIVE, MOVE */
        const u32 chunk = g->mq.chunk;
        struct vgpu_mem_entry *ents = g->mq.ents;
        const u32 n = g->mq.nents;
        const u64 bytes = g->mq.bytes;

        dev_free(g->mq.runs);
        g->mq.ents = g->mq.runs = NULL;
        mem_end(g);
        if (st != 0) {
            if (st == GB_EIO)
                mem_uncertain(j, ents, n, bytes);       /* the server could not unmap what it placed: never given back */
            dev_free(ents);
            job_err(g, j, st == GB_EIO ? VGPU_RESP_ERR_UNSPEC : VGPU_RESP_ERR_OUT_OF_MEMORY);
            return;
        }
        if (j->hdr.type == VGPU_CMD_LKL_MOVE) {
            mem_moved(g, ents, n);
            dev_free(ents);
            job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
            return;
        }
        g->pool[chunk].ents = ents;
        g->pool[chunk].n = n;
        g->pool[chunk].bytes = bytes;
        gpu_guest_record(ents, n, bytes, 1);
        job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
    }
}

/* A pool chunk (exactly GPU_POOL_CHUNK of guest pages) for the server's own allocations; it stays in the record until a TAKE of it succeeded. */
static void
do_lkl_pool_give(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_lkl_pool cmd;
    struct vgpu_mem_entry *ents, *runs;
    u32 nruns = 0, err;
    u64 bytes = 0;
    int e;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd) || cmd.chunk >= GPU_POOL_MAX || g->pool[cmd.chunk].ents != NULL) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    err = gpu_guest_entries(g, j, sizeof(cmd), cmd.nr_entries, &ents, &runs, &nruns, &bytes);
    if (err == 0 && bytes != GPU_POOL_CHUNK) {
        GST_ADD(g, malformed, 1);
        dev_free(ents);
        dev_free(runs);
        err = VGPU_RESP_ERR_INVALID_PARAMETER;
    }
    if (err != 0) {
        job_err(g, j, err);
        return;
    }
    e = mem_conn_get(g);
    if (e != 0) {                                   /* nothing was sent: the pages are the guest's */
        dev_free(runs);
        dev_free(ents);
        job_err(g, j, VGPU_RESP_ERR_OUT_OF_MEMORY);
        return;
    }
    g->mq.job = j;
    g->mq.ents = ents;
    g->mq.runs = runs;
    g->mq.nents = cmd.nr_entries;
    g->mq.nruns = nruns;
    g->mq.chunk = cmd.chunk;
    g->mq.bytes = bytes;
    e = vt_runs_chunk_start(g, &g->mem_conn, VT_CMD_POOL_GIVE, &g->mq.chunk, 1, runs, nruns, 0, &g->mq.next, 1);
    mem_step(g, e != 0);                            /* a send that failed part-way: uncertain */
}

/* The guest wants other pages behind parts of its programs' blobs (the memory of a screen image back that it lent to a game).  It has unmapped them; the blobs live until the answer. */
static void
do_lkl_move(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_lkl_pool cmd;
    struct vgpu_mem_entry *ents = NULL, *runs = NULL;
    u32 nruns = 0, err, i, half;
    u64 bytes = 0;
    int e;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd) || cmd.nr_entries % 2 != 0) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    half = cmd.nr_entries / 2;
    err = gpu_guest_entries(g, j, sizeof(cmd), cmd.nr_entries, &ents, &runs, &nruns, &bytes);
    for (i = 0; err == 0 && i < half; i++) {
        if (ents[i].length != ents[half + i].length)
            err = VGPU_RESP_ERR_INVALID_PARAMETER;
        else
            (void)gpu_guest_entry(res_find_blob(g, ents[i].pad), ents[i].addr, ents[i].length, &err);
    }
    if (err == 0 && mem_conn_get(g) != 0)           /* nothing was sent: nothing moved */
        err = VGPU_RESP_ERR_OUT_OF_MEMORY;
    if (err != 0) {
        dev_free(runs);
        dev_free(ents);
        job_err(g, j, err);
        return;
    }
    g->mq.job = j;
    g->mq.ents = ents;
    g->mq.runs = runs;
    g->mq.nents = cmd.nr_entries;
    g->mq.nruns = nruns;
    g->mq.chunk = 0;
    g->mq.bytes = bytes;
    e = vt_runs_chunk_start(g, &g->mem_conn, VT_CMD_GUEST_PAGES_MOVE, &g->mq.chunk, 1, runs, nruns, 0, &g->mq.next, 1);
    mem_step(g, e != 0);
}

/* The server gives a chunk back (it proves nothing of it is mapped any more), for GPU_POOL_ANY one it chooses: *chunk; EBUSY: still in use, the guest keeps it and asks again at the next pool event. */
static int
pool_take(struct gpu_dev *g, u32 *chunk, u32 spare)
{
    const u32 asked = *chunk;
    struct gpu_pool_chunk *pc;
    u32 st = 0;
    int e = mem_conn_get(g);

    if (e == 0)
        e = vt_pool_take(g, &g->mem_conn, chunk, spare, &st);
    if (e == 0 && st == 0 && ((asked != GPU_POOL_ANY && *chunk != asked) || *chunk >= GPU_POOL_MAX || g->pool[*chunk].ents == NULL))
        e = GB_EPROTO;
    if (e != 0) {
        vt_close(g, &g->mem_conn);
        return e;
    }
    if (st != 0)
        return (int)st;
    pc = &g->pool[*chunk];
    gpu_guest_record(pc->ents, pc->n, pc->bytes, 0);
    dev_free(pc->ents);
    pc->ents = NULL;
    pc->n = 0;
    pc->bytes = 0;
    return 0;
}

static void
do_lkl_pool_take(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_lkl_pool cmd;
    struct { u32 chunk, pad; } out = { 0 };
    int st;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd) || (cmd.chunk != GPU_POOL_ANY && (cmd.chunk >= GPU_POOL_MAX || g->pool[cmd.chunk].ents == NULL))) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    out.chunk = cmd.chunk;
    st = pool_take(g, &out.chunk, cmd.nr_entries);
    if (st == 0)
        job_reply(g, j, VGPU_RESP_LKL_POOL_CHUNK, &out, sizeof(out));
    else if (st == GB_EBUSY && cmd.chunk == GPU_POOL_ANY)
        job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
    else
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
}

/* LKL_PROOFS: the ids whose guest pages the server proved unmapped since the last read, oldest first; the guest reads again while the answer is full. */
static void
do_lkl_proofs(struct gpu_dev *g, struct gpu_job *j)
{
    struct { u32 count, pad; u32 id[GPU_PROOFS_PER_READ]; } out;
    const u32 n = g->nproved < GPU_PROOFS_PER_READ ? g->nproved : GPU_PROOFS_PER_READ;

    out.count = n;
    out.pad = 0;
    dev_memcpy(out.id, g->proved, n * 4u);
    g->nproved -= n;
    for (u32 i = 0; i < g->nproved; i++)
        g->proved[i] = g->proved[i + n];
    job_reply(g, j, VGPU_RESP_LKL_PROOFS, &out, 8u + n * 4u);
}

/* LKL_BACKING_NONE: no CPU backing will come for this resource (the guest could not allocate it, or its ATTACH was refused): the transfers held for it are left out (their submits are answered OUT_OF_MEMORY), the streams go on. */
static void
do_lkl_backing_none(struct gpu_dev *g, struct gpu_job *j)
{
    struct { struct vgpu_hdr h; u32 id, pad; } cmd;
    struct gpu_res *r;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd)) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    r = res_find(g, cmd.id);
    if (!virgl_backing_coming(g, cmd.id)) {         /* a newer ATTACH_BACKING decides by its own answer */
        if (r != NULL && r->kind == GRK_3D && r->nents == 0)
            r->backing_refused = 1;                 /* later transfers of it are left out too, until an ATTACH_BACKING succeeds */
        virgl_backing_arrived(g, cmd.id, 0);
    }
    job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
}

/* LKL_CTX_CLOSING: the guest's DRM file is closing (its buffers are about to be released): a Venus context's server drops its devices now, so their pages are unmapped and proved at once. */
static void
do_lkl_ctx_closing(struct gpu_dev *g, struct gpu_job *j)
{
    struct gpu_ctx *c = ctx_find(g, j->hdr.ctx_id);

    if (c == NULL) {
        job_err(g, j, VGPU_RESP_ERR_INVALID_CONTEXT_ID);
        return;
    }
    if (c->state == GC_LIVE && c->capset_id == GPU_CAPSET_ID) {
        if (ctx_post(g, c, 0) != 0)
            ctx_lose(g, c, GL_BLOB);
    }
    job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
}

/* Teardown (the guest is stopped, every context and the anchor are closed): the server gives back every chunk and destroys every guest-page resource, scanout window and device it still has
 * (GUEST_PAGES_RELEASE, sent even when the record is empty); the record lets go only of what it proved (0 bytes still mapped).  While the record is not empty this asks again until the server proves
 * it: the device finalizer does not end, and every HALT meanwhile answers EBUSY (core/entry/boot.c) instead of giving RAM back that the GPU may still reach.  A server that cannot be reached any more
 * and whose every process has exited, or whose process is exiting and waits for this teardown (vt_server_gone), proves it too: a process's mappings go with it. */
static void
gpu_guest_release_all(struct gpu_dev *g)
{
    u32 i, st = 0, w = 0, nap = 10;
    u64 left = ~0ull;

    vt_close(g, &g->mem_conn);                     /* a fresh connection that the stop does not end */
    for (;;) {
        int busy = 0, e;

        if (vt_server_gone(g)) {
            for (i = 0; i < GPU_POOL_MAX; i++) {
                struct gpu_pool_chunk *pc = &g->pool[i];

                if (pc->ents == NULL)
                    continue;
                gpu_guest_record(pc->ents, pc->n, pc->bytes, 0);
                dev_free(pc->ents);
                pc->ents = NULL;
                pc->n = 0;
                pc->bytes = 0;
            }
            break;
        }
        for (i = GPU_POOL_MAX; i-- > 0;) {
            u32 chunk = i;

            if (g->pool[i].ents != NULL && pool_take(g, &chunk, 0) != 0)
                busy = 1;
        }
        e = mem_conn_get(g);
        if (e == 0)
            e = vt_guest_pages_release(g, &g->mem_conn, &st, &left);
        if (e != 0)
            vt_close(g, &g->mem_conn);
        if (e == 0 && st == 0 && left == 0 && !busy)
            break;
        if (!busy && __atomic_load_n(&lkl_host_gpu_guest_bytes, __ATOMIC_ACQUIRE) == 0)
            return;                                 /* nothing the server was given is recorded: the one request was enough */
        (void)lkl_host_wait_ms_teardown(&w, 0, nap);
        if (nap < 250)
            nap *= 2;
    }
    for (i = 0; g->res != NULL && i < GPU_RES_MAX; i++)
        if (g->res[i].state != GR_FREE)
            gpu_guest_drop(&g->res[i], 1);         /* proved: nothing of the guest is mapped by the server */
    __atomic_store_n(&lkl_host_gpu_guest_bytes, 0, __ATOMIC_RELEASE);  /* including pages whose create the wire left uncertain */
}

/* Function timers: the time one command takes on the gpu worker (taken until answered or handed to the pending-fence / flush pipeline; the wait for the renderer's reply inside it is gpu.reply_wait). */
static void
gpu_ft_cmd(u32 type, lkl_u64 t0)
{
    switch (type) {
    case VGPU_CMD_GET_DISPLAY_INFO:
    case VGPU_CMD_GET_CAPSET_INFO:
    case VGPU_CMD_GET_CAPSET:           LKL_FT_END("gpu.info", t0); break;
    case VGPU_CMD_CTX_CREATE:           LKL_FT_END("gpu.ctx_create", t0); break;
    case VGPU_CMD_CTX_DESTROY:
    case VGPU_CMD_CTX_ATTACH_RESOURCE:
    case VGPU_CMD_CTX_DETACH_RESOURCE:
    case VGPU_CMD_RESOURCE_MAP_BLOB:
    case VGPU_CMD_RESOURCE_UNMAP_BLOB:
    case VGPU_CMD_RESOURCE_UNREF:
    case VGPU_CMD_RESOURCE_CREATE_2D:
    case VGPU_CMD_ATTACH_BACKING:
    case VGPU_CMD_DETACH_BACKING:       LKL_FT_END("gpu.res", t0); break;       /* context / resource bookkeeping */
    case VGPU_CMD_SUBMIT_3D:            LKL_FT_END("gpu.submit3d", t0); break;
    case VGPU_CMD_RESOURCE_CREATE_BLOB: LKL_FT_END("gpu.blob_create", t0); break;
    case VGPU_CMD_SET_SCANOUT:
    case VGPU_CMD_SET_SCANOUT_BLOB:     LKL_FT_END("gpu.set_scanout", t0); break;
    case VGPU_CMD_RESOURCE_FLUSH:       LKL_FT_END("gpu.flush", t0); break;
    case VGPU_CMD_TRANSFER_TO_HOST_2D:  LKL_FT_END("gpu.transfer", t0); break;
    default:                            LKL_FT_END("gpu.other", t0); break;
    }
}

/* The fence snapshot sees work already handed to the renderer, not the
 * deferred FIFO. A peer that shares only a different resource is not a writer
 * unless its FIFO actually contains earlier work writing this scanout. */
static struct gpu_ctx *
flush_hold_ctx(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_res_flush cmd;
    struct gpu_res *r;
    u32 slot;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd))
        return NULL;
    r = res_find(g, cmd.resource_id);
    if (r == NULL || (r->kind != GRK_3D && r->kind != GRK_2D))
        return NULL;
    for (slot = 0; slot < GPU_CTX_TABLE; slot++) {
        struct gpu_ctx *q = &g->ctx[slot];
        struct gpu_job *dj;
        u64 attaching[GPU_CTX_TABLE / 64u] = {0};

        if (q->state != GC_LIVE || !ctx_queued(q))
            continue;
        if (q->vs.job != NULL && res_has_import(r, slot))
            return q;
        if (q->attach_job != NULL && q->attach_job->order < j->order && q->attach_id == r->id)
            attaching[slot / 64u] |= 1ull << (slot % 64u);
        for (dj = q->dq_head; dj != NULL && dj->order < j->order; dj = dj->next) {
            struct gpu_ctx *c;
            u32 rid, s;

            if (dj->hdr.type == VGPU_CMD_TRANSFER_TO_HOST_3D) {
                if (jr(dj, __builtin_offsetof(struct vgpu_xfer_3d, resource_id), &rid, sizeof(rid)) == sizeof(rid) &&
                    rid == r->id)
                    return q;
                continue;
            }
            if (dj->hdr.type != VGPU_CMD_SUBMIT_3D && dj->hdr.type != VGPU_CMD_CTX_ATTACH_RESOURCE)
                continue;
            c = ctx_find(g, dj->hdr.ctx_id);
            if (c == NULL || c->state != GC_LIVE || c->capset_id == GPU_CAPSET_ID)
                continue;
            s = ctx_slot(g, c);
            if (dj->hdr.type == VGPU_CMD_SUBMIT_3D) {
                if (res_has_import(r, s) || (attaching[s / 64u] & (1ull << (s % 64u))) != 0)
                    return q;
            } else if (jr(dj, sizeof(dj->hdr), &rid, sizeof(rid)) == sizeof(rid) && rid == r->id) {
                attaching[s / 64u] |= 1ull << (s % 64u);   /* an earlier parked attach can make this stream an importer */
            }
        }
    }
    return NULL;
}

/* ---- the device and its threads ------------------------------------------------------------------------------------------------------------------- */

/* The device is served by one thread at a time (run_word).  That thread never sleeps in a server call of a job: the call runs in a gpu_hold region, and when its socket would block, the thread gives the worker
 * role to a spare one and only keeps its own job (gpu_yield / gpu_resume).  The jobs that would touch what such a region holds wait in hq_head until it ends. */

static void gpu_worker(void *arg);

static void
gpu_seq(struct gpu_dev *g)
{
    __atomic_add_fetch(&g->run_seq, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&g->run_seq);
}

/* Sleep until something changed since `seen` (bounded: a lost wake only delays). */
static void
gpu_run_sleep(struct gpu_dev *g, u32 seen)
{
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("gpu.run"));

    (void)lkl_mw_wait_ms_teardown(&mw, &g->run_seq, seen, 10);
}

static void
gpu_run_drop(struct gpu_dev *g)
{
    lkl_host_hlock_lock(g->lock);
    g->run_word = 0;
    lkl_host_hlock_unlock(g->lock);
    gpu_seq(g);
}

static void
gpu_run_take(struct gpu_dev *g)
{
    for (;;) {
        const u32 seen = __atomic_load_n(&g->run_seq, __ATOMIC_SEQ_CST);
        int got;

        lkl_host_hlock_lock(g->lock);
        got = g->run_word == 0;
        g->run_word = 1;
        lkl_host_hlock_unlock(g->lock);
        if (got)
            return;
        gpu_run_sleep(g, seen);
    }
}

/* A thread that can take the worker role: an idle spare, or a new one. */
static int
gpu_spare_ready(struct gpu_dev *g)
{
    lkl_thread_t t;

    if (__atomic_load_n(&g->nidle, __ATOMIC_ACQUIRE) != 0)
        return 1;
    if (g->nspare == GPU_SPARES)
        return 0;
    __atomic_add_fetch(&g->nidle, 1, __ATOMIC_SEQ_CST);     /* counted from here: it has not run yet */
    t = dev_thread_create(gpu_worker, g);
    if (t == 0) {
        __atomic_sub_fetch(&g->nidle, 1, __ATOMIC_SEQ_CST);
        return 0;
    }
    g->spare[g->nspare++] = t;
    GST_ADD(g, nthreads, 1);
    DEV_ATOMIC_ADD(&dev_stats.nworkers, 1);
    return 1;
}

#ifdef LKL_DEV_TEST
u32 gpu_hold_off;                               /* host tests: 1 = every call waits in place, as with no spare thread left */
#endif

int
gpu_yield(struct gpu_dev *g, struct gpu_hold *h)
{
#ifdef LKL_DEV_TEST
    if (__atomic_load_n(&gpu_hold_off, __ATOMIC_RELAXED))
        return 0;
#endif
    if (dev_curthread() == g->lead_td) {
        if (g->in_service || !gpu_spare_ready(g))
            return 0;                               /* nobody to hand the device to: this call waits with it */
        g->lead_td = NULL;
        g->lead_gen++;
        lkl_host_hlock_lock(g->lock);
        g->lead = 0;
        lkl_host_hlock_unlock(g->lock);
    }
    if (!h->yielded) {
        h->yielded = 1;
        h->vc->held = 1;
        h->next = g->holds;
        g->holds = h;
    }
    gpu_run_drop(g);
    return 1;
}

void
gpu_resume(struct gpu_dev *g)
{
    __atomic_add_fetch(&g->resume_wait, 1, __ATOMIC_SEQ_CST);
    gpu_kick(g);
    gpu_run_take(g);
    __atomic_sub_fetch(&g->resume_wait, 1, __ATOMIC_SEQ_CST);
    gpu_seq(g);
}

void
gpu_xfer_lock(struct gpu_dev *g, struct gpu_hold *h)
{
    if (h == NULL)
        return;
    while (g->xfer_owner != NULL && g->xfer_owner != h) {
        const int yielded = gpu_yield(g, h);
        u32 seen;

        if (!yielded)
            gpu_run_drop(g);
        seen = __atomic_load_n(&g->run_seq, __ATOMIC_SEQ_CST);
        gpu_run_sleep(g, seen);
        if (yielded)
            gpu_resume(g);
        else
            gpu_run_take(g);
    }
    g->xfer_owner = h;
}

void
gpu_xfer_unlock(struct gpu_dev *g, const struct gpu_hold *h)
{
    if (h != NULL && g->xfer_owner == h) {
        g->xfer_owner = NULL;
        gpu_seq(g);
    }
}

void
gpu_hold_begin(struct gpu_dev *g, struct gpu_hold *h, struct vt_conn *vc, struct gpu_ctx *c, const struct gpu_job *j)
{
    dev_memset(h, 0, sizeof(*h));
    if (vc->hold != NULL)
        return;                                     /* inside a region of this connection already */
    h->vc = vc;
    h->c = c;
    h->anchor = vc == &g->virgl_anchor;
    h->mem = vc == &g->mem_conn;
    if (j != NULL) {
        h->ctx_id = j->hdr.ctx_id;
        h->rid = job_resource(j);
    }
    if (c != NULL)
        h->ctx_id = c->id;
    vc->hold = h;
}

void
gpu_hold_end(struct gpu_dev *g, struct gpu_hold *h)
{
    struct gpu_hold **at;
    struct gpu_job *head, *tail;

    if (h->vc == NULL)
        return;
    h->vc->hold = NULL;
    gpu_xfer_unlock(g, h);
    if (!h->yielded)
        return;
    h->vc->held = 0;
    for (at = &g->holds; *at != h; at = &(*at)->next)
        ;
    *at = h->next;
    head = g->hq_head;
    tail = g->hq_tail;
    g->hq_head = g->hq_tail = NULL;
    if (head != NULL && !__atomic_load_n(&g->stopping, __ATOMIC_ACQUIRE))
        replay_jobs(g, head, tail);                 /* each is checked again against the regions that are left */
    else
        while (head != NULL) {
            struct gpu_job *n = head->next;

            job_put(g, head);
            head = n;
        }
    retire_resume(g);                               /* proofs that found the wire taken */
}

/* Losses that arrived while a thread was in a call on the connection. */
static void
gpu_apply_lost(struct gpu_dev *g)
{
    u32 i;

    g->lose_pending = 0;
    for (i = 0; i < GPU_CTX_TABLE; i++) {
        struct gpu_ctx *c = &g->ctx[i];

        if (c->lose_later == 0)
            continue;
        if (c->c.held) {
            g->lose_pending = 1;
        } else {
            const unsigned why = c->lose_later - 1u;

            c->lose_later = 0;
            ctx_lose(g, c, why);
        }
    }
    if (g->anchor_lose) {
        if (g->virgl_anchor.held) {
            g->lose_pending = 1;
        } else {
            g->anchor_lose = 0;
            virgl_anchor_drop(g);
        }
    }
}

static int
scanout_job(u32 type)
{
    switch (type) {
    case VGPU_CMD_SET_SCANOUT:
    case VGPU_CMD_SET_SCANOUT_BLOB:
    case VGPU_CMD_RESOURCE_FLUSH:
    case VGPU_CMD_TRANSFER_TO_HOST_2D:
    case VGPU_CMD_RESOURCE_UNREF:
    case VGPU_CMD_DETACH_BACKING:
        return 1;
    default:
        return 0;
    }
}

/* Must `j` wait for a region to end: it is a job of the region's context or resource, it would use what the region holds, or an earlier job that waits comes before it. */
static int
gpu_hold_blocks(struct gpu_dev *g, const struct gpu_job *j)
{
    const u32 type = j->hdr.type, cid = j->hdr.ctx_id, rid = job_resource(j);
    const struct gpu_res *r = rid != 0 ? gpu_res_find(g, rid) : NULL;
    const struct gpu_ctx *pc = cid != 0 ? ctx_find(g, cid) : NULL;
    const int writes = lifetime_job(j) || type == VGPU_CMD_RESOURCE_FLUSH || type == VGPU_CMD_SET_SCANOUT || type == VGPU_CMD_SET_SCANOUT_BLOB;
    const int anchor = anchor_needed(g, j, r, rid) || (type == VGPU_CMD_RESOURCE_FLUSH && r != NULL && r->kind == GRK_2D && r->ctx_gen != g->virgl_anchor_gen);
    const struct gpu_hold *h;
    const struct gpu_job *q;

    for (h = g->holds; h != NULL; h = h->next) {
        const struct gpu_ctx *hc = h->c != NULL ? h->c : h->ctx_id != 0 ? ctx_find(g, h->ctx_id) : NULL;    /* the context whose job is inside, whatever connection it uses */
        u32 hs;

        if ((cid != 0 && cid == h->ctx_id) || (rid != 0 && rid == h->rid) || (h->anchor && anchor) || (h->sc && scanout_job(type)) || (h->mem && mem_job(type)) ||
            (h->limits && (type == VGPU_CMD_CTX_CREATE || type == VGPU_CMD_GET_CAPSET || type == VGPU_CMD_GET_CAPSET_INFO)))
            return 1;
        if (hc == NULL)
            continue;
        hs = ctx_slot(g, hc);
        if (h->c != NULL && r != NULL && r->kind == GRK_BLOB && r->ctx_slot == hs && r->ctx_gen == hc->gen)
            return 1;                               /* the request goes out on the held connection */
        if (r != NULL && writes && res_has_import(r, hs))
            return 1;
        /* as in handle_job: a job of a context that shares a resource with a stream that is not out yet */
        if (pc != NULL && pc != hc && pc->capset_id != GPU_CAPSET_ID && hc->capset_id != GPU_CAPSET_ID && (pc->share[hs / 64u] >> (hs % 64u) & 1u))
            return 1;
    }
    for (q = g->hq_head; q != NULL && q->order < j->order; q = q->next) {
        const struct gpu_ctx *writer;

        if ((cid != 0 && cid == q->hdr.ctx_id) || (rid != 0 && rid == job_resource(q)) || (scanout_job(type) && scanout_job(q->hdr.type)) || (anchor && q->hdr.ctx_id == 0) || (mem_job(type) && mem_job(q->hdr.type)))
            return 1;
        if (r != NULL && writes && q->hdr.type == VGPU_CMD_SUBMIT_3D && (writer = ctx_find(g, q->hdr.ctx_id)) != NULL && res_has_import(r, ctx_slot(g, writer)))
            return 1;
    }
    return 0;
}

static void
gpu_hold_park(struct gpu_dev *g, struct gpu_job *j)
{
    struct gpu_job **at = &g->hq_head;

    j->deferred = 1;
    if (g->hq_tail != NULL && g->hq_tail->order < j->order)
        at = &g->hq_tail->next;
    else
        while (*at != NULL && (*at)->order < j->order)
            at = &(*at)->next;
    j->next = *at;
    *at = j;
    if (j->next == NULL)
        g->hq_tail = j;
}

/* A Vulkan program's image goes on the display with an export on that program's own connection, and the connection may owe the reply of an earlier command (a game that loads makes one
 * allocation after the other): the bind waits in the program's queue, and what changes or flushes the scanout after it waits behind it. */
static struct gpu_ctx *
scanout_blob_dependency(struct gpu_dev *g, struct gpu_job *j)
{
    const u32 type = j->hdr.type;
    struct gpu_ctx *c;
    u32 i;

    if (type != VGPU_CMD_SET_SCANOUT_BLOB && type != VGPU_CMD_SET_SCANOUT && type != VGPU_CMD_RESOURCE_FLUSH)
        return NULL;
    for (i = 0; g->parked_binds != 0 && i < GPU_CTX_TABLE; i++) {
        const struct gpu_job *dj;

        for (dj = g->ctx[i].dq_head; dj != NULL && dj->order < j->order; dj = dj->next)
            if (dj->hdr.type == VGPU_CMD_SET_SCANOUT_BLOB)
                return &g->ctx[i];
    }
    return type == VGPU_CMD_SET_SCANOUT_BLOB && (c = sc_blob_exporter(g, j)) != NULL && ctx_wire_taken(c) ? c : NULL;
}

/* Must `j` wait for something in front of it?  1 = it is parked there and comes back through the inbox.  Every job passes here right before it runs, the streams do_submit merges into one submit included. */
static int
job_waits(struct gpu_dev *g, struct gpu_job *j)
{
    if (g->holds != NULL && (gpu_hold_blocks(g, j) || !gpu_spare_ready(g))) {   /* no thread could take over (no memory for one): it waits its turn, never the device */
        if (j->hdr.type == VGPU_CMD_RESOURCE_FLUSH)
            sc_flush_enter_tl0(g, j);
        GPU_PF_WAIT(j, GPF_WAIT_CTX_ORDER, 0);
        gpu_hold_park(g, j);
        return 1;
    }
    if (g->retire_head != NULL && retire_depends(g, j))
        return 1;
    retire_unpark(j);
    if ((vt_fixed_active(&g->virgl_anchor) || g->anchor_head != NULL) && retire_anchor_busy(g, j))     /* jobs still wait for the anchor between two chunks of a storage create, too */
        return 1;
    if (g->mq.job != NULL && mem_busy_park(g, j))
        return 1;
    if (j->hdr.type == VGPU_CMD_LKL_BACKING_NONE)
        return 0;                                   /* the answer to a held stream's request never waits behind it */
    if (g->vs_held != 0 && backing_job(j) && virgl_held_on(g, job_resource(j))) {
        struct gpu_res *r = res_find(g, job_resource(j));

        if (j->hdr.type != VGPU_CMD_RESOURCE_UNREF)
            return 0;                               /* the backing a held stream waits for never waits behind that stream (a detach before it has nothing to detach) */
        if (r != NULL)
            r->backing_refused = 1;                 /* the guest dropped a resource a stream is held for: that backing never comes, every transfer of it is left out */
        virgl_backing_arrived(g, job_resource(j), 0);
    }
    if (g->pending_blobs != 0 || g->pending_sync_waits != 0) {
        struct gpu_ctx *q = fixed_resource_dependency(g, j);

        if (q != NULL) {
            if (j->hdr.type == VGPU_CMD_RESOURCE_FLUSH)
                sc_flush_enter_tl0(g, j);
            GPU_PF_WAIT(j, q->blob.job != NULL ? GPF_WAIT_BLOB : GPF_WAIT_SYNC, q->id);
            ctx_park_job(g, q, j);
            return 1;
        }
    }
    if (g->parked_creates != 0) {
        struct gpu_ctx *q = parked_create_dependency(g, j);

        if (q != NULL) {
            if (j->hdr.type == VGPU_CMD_RESOURCE_FLUSH)
                sc_flush_enter_tl0(g, j);
            GPU_PF_WAIT(j, GPF_WAIT_BLOB, q->id);
            ctx_park_job(g, q, j);
            return 1;
        }
    }
    if (g->parked_lifetimes != 0) {
        struct gpu_ctx *q = parked_lifetime_dependency(g, j);

        if (q != NULL) {
            if (j->hdr.type == VGPU_CMD_RESOURCE_FLUSH)
                sc_flush_enter_tl0(g, j);
            GPU_PF_WAIT(j, GPF_WAIT_LIFETIME_ORDER, q->id);
            ctx_park_job(g, q, j);
            return 1;
        }
    }
    {
        struct gpu_ctx *q = scanout_blob_dependency(g, j);

        if (q != NULL) {
            if (j->hdr.type == VGPU_CMD_RESOURCE_FLUSH)
                sc_flush_enter_tl0(g, j);
            GPU_PF_WAIT(j, gpu_pf_fixed_reason(q, GPF_WAIT_CTX_STATUS), q->id);
            ctx_park_job(g, q, j);
            return 1;
        }
    }
    if (lifetime_job(j) && gpu_vs_busy(g) != 0) {
        struct gpu_ctx *q = lifetime_dependency(g, j);

        if (q != NULL) {
            GPU_PF_WAIT(j, GPF_WAIT_LIFETIME_WRITER, q->id);
            ctx_park_job(g, q, j);
            GPU_AS_NOTE(g, drained);
            return 1;
        }
    }
    if (gpu_vs_busy(g) != 0 && j->hdr.type == VGPU_CMD_RESOURCE_FLUSH && j->hdr.ctx_id == 0) {
        struct gpu_ctx *hc = flush_hold_ctx(g, j);

        if (hc != NULL) {
            sc_flush_enter_tl0(g, j);
            GPU_PF_WAIT(j, GPF_WAIT_FLUSH_WRITER, hc->id);
            ctx_park_job(g, hc, j);
            GPU_AS_NOTE(g, flush_deferred);
            return 1;
        }
    }
    if (gpu_vs_busy(g) != 0 && j->hdr.ctx_id != 0) {
        struct gpu_ctx *pc = ctx_find(g, j->hdr.ctx_id);

        if (pc != NULL && pc->state == GC_LIVE) {
            /* A context's jobs run in the guest's order (R26: `Illegal resource 424`).  An earlier job of this context that is still parked (in its own queue or in a PEER's) must run first, and jobs of one context can
             * be parked in DIFFERENT queues (the peer search takes the first pending peer; a replayed job parks again behind whichever peer is pending then), which replay in the order the statuses complete, not the
             * order the jobs arrived (the attach of a resource ran after the stream that names it).  So: a job of a context that has parked jobs goes behind them, in the queue that holds them. */
            struct gpu_ctx *fq = ctx_parked_queue(g, j);

            if (fq != NULL) {
                GPU_PF_WAIT(j, GPF_WAIT_CTX_ORDER, fq->id);
                ctx_park_job(g, fq, j);
                GPU_AS_NOTE(g, fifo_followed);
                GPU_RT('F', j->hdr.ctx_id, j->hdr.type & 0xffu, fq->id);     /* behind the same context's parked jobs */
                return 1;
            }
            if (g->pending_attaches != 0 && (fq = pending_import_writer(g, j, pc)) != NULL) {
                GPU_PF_WAIT(j, GPF_WAIT_PEER_IMPORT, fq->id);
                ctx_park_job(g, fq, j);
                GPU_AS_NOTE(g, peer_deferred);
                return 1;
            }
        }
        if (pc != NULL && pc->state == GC_LIVE && ctx_busy(pc)) {
            /* This context's connection still owes the reply of its last submit: whatever this job sends would be answered behind it.  It waits in the context's queue (arrival order) and the worker goes on with the
             * other contexts' jobs, the scanout and the events; vs_status_step replays it when the status is done. */
            GPU_PF_WAIT(j, gpu_pf_fixed_reason(pc, GPF_WAIT_CTX_STATUS), pc->id);
            ctx_park_job(g, pc, j);
            GPU_AS_NOTE(g, deferred);
            GPU_RT('p', j->hdr.ctx_id, j->hdr.type & 0xffu, pc->id);        /* parked in its own context's queue */
            return 1;
        }
        if (pc != NULL && pc->state == GC_LIVE && pc->capset_id != GPU_CAPSET_ID) {
            /* (Venus contexts never wait here, nor does anyone wait for a Venus peer: Venus orders its work with explicit fences and rings, the guest does not lean on the control
             * queue's order between a Venus context and any other.  A Venus stream may even be what the peer's status waits for: the host renderer blocks on a ring until a
             * notify of ANOTHER context arrives, and that notify would sit here behind the very status that waits for it.)
             * The context has no status pending itself, but another context that shares a resource with it does: that stream (an earlier job of the guest's control queue) must have executed before anything of this
             * context is sent (pre-p39 the worker blocked in every status, which gave this order for free).  The job waits in the PEER's queue, behind everything that arrived before it, and the worker goes on with the
             * unrelated contexts; ctx_replay_deferred puts it back at the front of the inbox when the peer's status is done. */
            u32 s, w;

            for (w = 0; w < GPU_CTX_TABLE / 64u; w++) {
                u64 m = pc->share[w];

                while (m != 0) {
                    struct gpu_ctx *peer;

                    s = w * 64u + (u32)__builtin_ctzll(m);
                    m &= m - 1;
                    peer = &g->ctx[s];
                    if (peer->state != GC_LIVE || !ctx_busy(peer) || peer->capset_id == GPU_CAPSET_ID)
                        continue;
                    GPU_PF_WAIT(j, gpu_pf_fixed_reason(peer, GPF_WAIT_PEER_STATUS), peer->id);
                    ctx_park_job(g, peer, j);
                    GPU_AS_NOTE(g, peer_deferred);
                    GPU_RT('q', j->hdr.ctx_id, j->hdr.type & 0xffu, peer->id);     /* parked in a PEER's queue */
                    return 1;
                }
            }
        }
    }
    return 0;
}

static void
handle_job(struct gpu_dev *g, struct gpu_job *j)
{
    lkl_u64 ft0 = lkl_ft_tsc();
    u32 ft_type;
#if LKL_TARGET_GPU_PIPE
    u64 pp_t0 = gpu_now_ns();
    u32 pp_type = 0, pp_ctx = 0;
#endif

    GPU_PF_VAR(pf_take, j->pf_take_at ? j->pf_take_at : gpu_pf_stamp());
    if (j->deferred) {                              /* handled again after the pending status of its context: counted, chained and parsed the first time */
        GPU_PF_DO(gpu_pf_header(j, pf_take));
        j->deferred = 0;
        goto recheck;
    }
    LKL_FT_SPAN("gpu.queue_wait", j->ft_enq, ft0);     /* queued by the lease holder -> taken by the gpu worker */
    GPIPE_TAKE_STAMP(j);
    GST_ADD(g, requests, 1);
    if (j->cursor)
        GST_ADD(g, cursor_requests, 1);
    if (job_chain(j) != 0) {
        GPU_PF_DO(gpu_pf_header(j, pf_take));
        job_finish(g, j, 0);                        /* no memory for the chain: nothing to answer into */
        return;
    }
    if (jr(j, 0, &j->hdr, sizeof(j->hdr)) < sizeof(j->hdr)) {
        dev_memset(&j->hdr, 0, sizeof(j->hdr));
        GPU_PF_DO(gpu_pf_header(j, pf_take));
        GST_ADD(g, malformed, 1);
        if (j->cursor)
            job_finish(g, j, 0);
        else
            job_resp(g, j, VGPU_RESP_ERR_UNSPEC, NULL, 0);
        return;
    }
    GPU_PF_DO(gpu_pf_header(j, pf_take));
    GPIPE_TAKE(g, j);
#if LKL_TARGET_GPU_PIPE
    pp_type = j->hdr.type;
    pp_ctx = j->hdr.ctx_id;
#endif
    if (j->cursor) {                                /* cursorq: nothing is answered */
        GPIPE_START(j);
        GPU_PF_POINT(GPU_JOB_DISPATCH, j->pf_id, 0, 0);
        if (!sc_handle(g, j))
            job_finish(g, j, 0);
        LKL_FT_END("gpu.cursor", ft0);
        GPIPE_OCC(g, pp_type, pp_ctx, pp_t0);
        return;
    }
    SJ_NOTE(j);
#if LKL_GPU_RES_TRACE
    if (j->hdr.type == VGPU_CMD_CTX_ATTACH_RESOURCE || j->hdr.type == VGPU_CMD_CTX_DETACH_RESOURCE || j->hdr.type == VGPU_CMD_SUBMIT_3D) {
        /* arrival order at the worker (before any deferral): h = attach, k = detach, S = the FIRST stream of a context after such a command (one per batch: the ring must not drown in streams); R21: a stream named a
         * resource its context had never attached, and the dump could not tell the guest's order from the core's */
        static u8 s_after[GPU_CTX_TABLE];
        struct gpu_ctx *rc = ctx_find(g, j->hdr.ctx_id);
        u32 rid = 0, rs = rc != NULL ? ctx_slot(g, rc) : GPU_CTX_TABLE;

        if (j->hdr.type != VGPU_CMD_SUBMIT_3D) {
            (void)jr(j, sizeof(j->hdr), &rid, 4);
            if (rs < GPU_CTX_TABLE)
                s_after[rs] = 1;
            GPU_RT(j->hdr.type == VGPU_CMD_CTX_ATTACH_RESOURCE ? 'h' : 'k', j->hdr.ctx_id, rid, 0);
        } else if (rs < GPU_CTX_TABLE && s_after[rs]) {
            s_after[rs] = 0;
            GPU_RT('S', j->hdr.ctx_id, 0, 0);
        }
    }
#endif
recheck:
#if LKL_TARGET_GPU_PIPE
    pp_type = j->hdr.type;
    pp_ctx = j->hdr.ctx_id;
#endif
    GPU_TEST_HOOK(GTH_DISPATCH);
    if (job_waits(g, j))
        return;
    if (g->posts && j->hdr.ctx_id != 0) {
        struct gpu_ctx *pc = ctx_find(g, j->hdr.ctx_id);

        if (pc != NULL && pc->nunref != 0 && pc->state == GC_LIVE && !ctx_wire_taken(pc) && !vt_busy(&pc->c)) {
            ctx_unref_flush(g, pc);                 /* what it was told comes before what this job tells it */
            goto recheck;
        }
    }
    GPIPE_START(j);
    GPU_PF_DO({
        u64 t = gpu_pf_stamp();

        if (t) {
            u32 res;

            GPU_PF_REC(GPU_JOB_DISPATCH, t, j->pf_id, 0, 0);
            res = job_resource(j);

            if (res)
                GPU_PF_REC(GPU_JOB_RESOURCE, t, j->pf_id, res, j->hdr.type);
        }
    });
    ft_type = j->hdr.type;                          /* the job may be recycled once answered */
    switch (j->hdr.type) {
    case VGPU_CMD_GET_DISPLAY_INFO:   do_display_info(g, j); break;
    case VGPU_CMD_GET_EDID:           do_edid(g, j); break;
    case VGPU_CMD_GET_CAPSET_INFO:    do_capset_info(g, j); break;
    case VGPU_CMD_GET_CAPSET:         do_capset(g, j); break;
    case VGPU_CMD_CTX_CREATE:         do_ctx_create(g, j); break;
    case VGPU_CMD_CTX_DESTROY:        do_ctx_destroy(g, j); break;
    case VGPU_CMD_CTX_ATTACH_RESOURCE: do_attach(g, j, 1); break;
    case VGPU_CMD_CTX_DETACH_RESOURCE: do_attach(g, j, 0); break;
    case VGPU_CMD_RESOURCE_CREATE_3D:
        if (g->config[12] != 3) job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        else virgl_create(g, j);
        break;
    case VGPU_CMD_TRANSFER_TO_HOST_3D:
        if (g->config[12] != 3) job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        else virgl_transfer(g, j, 0);
        break;
    case VGPU_CMD_TRANSFER_FROM_HOST_3D:
        if (g->config[12] != 3) job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        else virgl_transfer(g, j, 1);
        break;
    case VGPU_CMD_SUBMIT_3D:          do_submit(g, j); break;
    case VGPU_CMD_RESOURCE_CREATE_BLOB: {
        const u32 id = j->hdr.ctx_id;
        struct gpu_ctx *c;

        do_blob_create(g, j);
        c = ctx_find(g, id);
        if (c != NULL && c->dq_rest && c->state == GC_LIVE && !vt_busy(&c->c) && !ctx_busy(c))
            ctx_replay_deferred(g, c);              /* it took no answer to wait for: the jobs that stayed behind it go on */
        break;
    }
    case VGPU_CMD_RESOURCE_MAP_BLOB:  do_blob_map(g, j); break;
    case VGPU_CMD_RESOURCE_UNMAP_BLOB: do_blob_unmap(g, j); break;
    case VGPU_CMD_RESOURCE_UNREF:     do_res_unref(g, j); break;
    case VGPU_CMD_LKL_SET_LIMITS:     mem_region(g, j, do_lkl_set_limits); break;
    case VGPU_CMD_LKL_SIZE_3D:        mem_region(g, j, do_lkl_size_3d); break;
    case VGPU_CMD_LKL_CREATE_3D_STORAGE:
        if (g->config[12] != 3) job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);   /* no virgl: nothing was sent, the pages are the guest's */
        else {
            struct gpu_hold h;

            gpu_hold_begin(g, &h, &g->virgl_anchor, NULL, j);    /* the anchor's handshake, the first chunk */
            virgl_create_storage(g, j);
            gpu_hold_end(g, &h);
        }
        break;
    case VGPU_CMD_LKL_POOL_GIVE:      mem_region(g, j, do_lkl_pool_give); break;
    case VGPU_CMD_LKL_POOL_TAKE:      mem_region(g, j, do_lkl_pool_take); break;
    case VGPU_CMD_LKL_MOVE:           mem_region(g, j, do_lkl_move); break;
    case VGPU_CMD_LKL_BACKING_NONE:   do_lkl_backing_none(g, j); break;
    case VGPU_CMD_LKL_PROOFS:         do_lkl_proofs(g, j); break;
    case VGPU_CMD_LKL_CTX_CLOSING:    do_lkl_ctx_closing(g, j); break;
    default:
        if (j->hdr.type == VGPU_CMD_DETACH_BACKING) {
            struct gpu_res *r = res_find(g, job_resource(j));

            if (r != NULL && r->kind == GRK_2D && r->alias_gen != 0) {
                retire_start_job(g, j, r, NULL, VT_RET_DUMB);
                break;
            }
        }
        if (j->hdr.type == VGPU_CMD_ATTACH_BACKING || j->hdr.type == VGPU_CMD_DETACH_BACKING) {
            const u32 rid = job_resource(j), attach = j->hdr.type == VGPU_CMD_ATTACH_BACKING;
            struct gpu_res *br = attach ? res_find(g, rid) : NULL;

            if (br != NULL)
                br->backing_busy = 1;
            if (virgl_backing(g, j, (int)attach)) {           /* j may be answered (recycled) now */
                if (attach) {
                    const int ok = br->nents != 0 && br->retiring == NULL;

                    br->backing_busy = 0;
                    if (!ok)
                        br->backing_refused = 1;    /* its transfers fail until an attach succeeds */
                    if (g->vs_held != 0)
                        virgl_backing_arrived(g, rid, ok);
                }
                break;
            }
            if (br != NULL)
                br->backing_busy = 0;
        }
        if (!sc_handle(g, j))
            job_err(g, j, VGPU_RESP_ERR_UNSPEC);    /* EDID, UUID ... */
        break;
    }
    gpu_ft_cmd(ft_type, ft0);
    GPIPE_OCC(g, pp_type, pp_ctx, pp_t0);
}

/* ---- events (doorbells and socket watches) ---------------------------------------------------------------------------------------------------------- */

static void
handle_event(struct gpu_dev *g, const struct gpu_evt *ev)
{
    u32 kind = GPU_CK_KIND(ev->cookie), slot = GPU_CK_CTX(ev->cookie), ring = GPU_CK_RING(ev->cookie), gen = GPU_CK_GEN(ev->cookie);
    struct gpu_ctx *c;
    int broken = (ev->flags & LKL_KQ_EV_ERROR) != 0, eof = (ev->flags & LKL_KQ_EV_EOF) != 0;
    if (kind == GPU_CK_ANCHOR) {
        int op = g->virgl_anchor_armed;

        if (op == 0 || g->virgl_anchor_watch_gen != gen) {
            GST_ADD(g, stale_events, 1);
            return;
        }
        g->virgl_anchor_armed = 0;                 /* one-shot consumed */
        if (g->stg.job != NULL) {
            storage_step(g, broken || (eof && (op == LKL_KQ_ADD_WRITE_ONESHOT || ev->data <= 0)));
            return;
        }
        if (vt_fixed_active(&g->virgl_anchor)) {
            retire_io(g, NULL, broken || (eof && (op == LKL_KQ_ADD_WRITE_ONESHOT || ev->data <= 0))
                      ? GB_ECONNRESET : 0);
            return;
        }
        VT_TRACE_FAIL(&g->virgl_anchor, broken || eof ? "event/anchor-EOF" : "event/anchor-unexpected-bytes",
                      broken || eof ? GB_ECONNRESET : GB_EPROTO);
        virgl_anchor_drop(g);
        return;
    }

    if (kind == GPU_CK_MEM) {
        int op = g->mem_armed;

        if (op == 0 || g->mem_watch_gen != gen) {
            GST_ADD(g, stale_events, 1);
            return;
        }
        g->mem_armed = 0;                           /* one-shot consumed */
        if (g->mq.job != NULL)
            mem_step(g, broken || (eof && (op == LKL_KQ_ADD_WRITE_ONESHOT || ev->data <= 0)));
        return;
    }

    if (kind == GPU_CK_POOL) {
        u32 wanted = __atomic_load_n((u32 *)&g->config[GPU_CFG_POOL_WANTED], __ATOMIC_ACQUIRE);
        int e;

        if (g->pool_sub_armed == 0 || g->pool_sub_gen != gen) {
            GST_ADD(g, stale_events, 1);
            return;
        }
        g->pool_sub_armed = 0;
        e = broken ? GB_ECONNRESET : vt_pool_read(g, &g->pool_sub, &wanted);
        if (e == 0)
            e = socket_watch_arm(g, &g->pool_sub, GPU_CK_POOL, 0, &g->pool_sub_armed, &g->pool_sub_gen);
        if (e != 0)
            vt_close(g, &g->pool_sub);              /* the server is gone: the guest's next SET_LIMITS subscribes again */
        pool_wanted_set(g, wanted, 1);
        return;
    }
    if (kind == GPU_CK_WL) {
        wl_on_event(g, ev);
        return;
    }
    if (kind == GPU_CK_DISPLAY) {
        gpu_sc_connection(g, (ev->flags & 1u) != 0, (u32)(ev->data & 0xffffffff), (u32)((u64)ev->data >> 32));
        return;
    }
    if (kind == GPU_CK_PUMP) {                      /* the kqueue wait failed for good: no doorbell can be delivered any more */
        u32 i;

        __atomic_store_n(&g->kq_broken, 1, __ATOMIC_RELEASE);
        for (i = 0; i < GPU_CTX_TABLE; i++)
            ctx_lose(g, &g->ctx[i], GL_POLLER_BROKEN);
        return;
    }
    if (slot >= GPU_CTX_TABLE || g->ctx[slot].state != GC_LIVE) {
        GST_ADD(g, stale_events, 1);
        return;
    }
    c = &g->ctx[slot];
    if (kind == GPU_CK_BELL) {
        struct gpu_ring *r;

        if (ring >= c->max_rings || c->rings[ring].bell_fd < 0 || c->rings[ring].bell_gen != gen) {
            GST_ADD(g, stale_events, 1);
            return;
        }
        r = &c->rings[ring];
        if (broken || (eof && ev->data <= 0)) {     /* EOF with nothing to read: the server dropped its end without signalling */
            GST_ADD(g, doorbell_eof, 1);
            VT_TRACE_FAIL(&c->c, "event/doorbell-EOF", GB_ECONNRESET);
            ctx_lose(g, c, GL_DOORBELL_EOF);
            return;
        }
        GST_ADD(g, doorbells_fired, 1);
        vt_fd_close(g, r->bell_fd);
        r->bell_fd = -1;
        r->bell_gen = 0;
        GPU_PF_DO(r->pf_observed = ev->pf_observed);
        ring_complete_upto(g, c, r, r->bell_seq,
#if LKL_TARGET_GPU_PIPE
                           ev->bell_tsc
#else
                           0
#endif
        );
        if (r->head != NULL && vt_busy(&c->c)) {
            GPU_PF_DO(gpu_pf_rewait_start(c, ring));
            c->rewait_rings |= 1ull << ring;        /* the next SYNC_WAIT shares the owned socket */
            return;
        }
        if (r->head != NULL) {
            int e;

            watch_pause(g, c);
            e = ring_catch_up(g, c, ring);
            if (e == 0)
                e = watch_arm(g, c);
            if (e != 0) {
                if (e != GB_ECANCELED)
                    GPU_IO_ERR(g);
                ctx_lose(g, c, gpu_lost_from_errno(e, GL_WIRE_IO));
            }
        }
        return;
    }
    if (kind == GPU_CK_STAGE) {
        if (c->vs.stage != VS_STAGE_BELL || c->vs.stage_gen != gen) {
            GST_ADD(g, stale_events, 1);
            return;
        }
        if (broken || (eof && ev->data <= 0)) {     /* the server dropped the doorbell without running the transfer */
            GST_ADD(g, doorbell_eof, 1);
            VT_TRACE_FAIL(&c->c, "staging/doorbell-EOF", GB_ECONNRESET);
            ctx_lose(g, c, GL_DOORBELL_EOF);
            return;
        }
        vt_fd_close(g, c->vs.stage_fd);
        c->vs.stage_fd = -1;
        c->vs.stage = VS_STAGE_FIRED;
        if (!vt_busy(&c->c))                        /* else the exchange that holds the wire resumes it when it ends (ctx_reply_resumed) */
            virgl_stage_resume(g, c);
        return;
    }
    if (kind == GPU_CK_SOCK) {
        int op = c->watch_armed;

        if (op == 0 || c->watch_gen != gen) {
            GST_ADD(g, stale_events, 1);
            return;
        }
        c->watch_armed = 0;                         /* one-shot: consumed */
        if (vt_fixed_active(&c->c)) {
            if (vt_fixed_retire(&c->c)) {
                retire_io(g, c, broken || (eof && (op == LKL_KQ_ADD_WRITE_ONESHOT || ev->data <= 0))
                          ? GB_ECONNRESET : 0);
                return;
            }
            if (broken || (eof && (op == LKL_KQ_ADD_WRITE_ONESHOT || ev->data <= 0))) {
                GST_ADD(g, socket_eof, 1);
                vs_status_fail(g, c, "event/fixed-EOF", GB_ECONNRESET);
                return;
            }
            if (c->blob.job != NULL && c->blob.runs != NULL)
                blob_pages_step(g, c);
            else if (c->blob.job != NULL)
                blob_status_step(g, c);
            else if (c->pending_wait_ring != 0) {
                int e = ring_wait_progress(g, c);

                if (e == GB_EAGAIN) {
                    e = watch_arm(g, c);
                    if (e != 0)
                        vs_status_fail(g, c, "fence/watch", e);
                } else if (e != 0) {
                    vs_status_fail(g, c, "fence/reply", e);
                } else if (watch_arm(g, c) != 0) {
                    ctx_lose(g, c, GL_WATCH_ARM);
                } else {
                    ctx_reply_resumed(g, c);
                }
            } else {
                (void)vs_status_step(g, c, 0);
            }
            return;
        }
        if (broken || eof)
            GST_ADD(g, socket_eof, 1);
        else
            GPU_IO_ERR(g);               /* data nobody asked for: a protocol violation */
        VT_TRACE_FAIL(&c->c, broken || eof ? "event/socket-EOF" : "event/unexpected-bytes",
                      broken || eof ? GB_ECONNRESET : GB_EPROTO);
        ctx_lose(g, c, broken || eof ? GL_SOCKET_EOF : GL_PROTOCOL);
        return;
    }
    GST_ADD(g, stale_events, 1);
}

/* The event queue: the pump pushes, the worker pops (both under g->lock). */
static void
evq_push(struct gpu_dev *g, u64 cookie, lkl_s64 data, u32 flags, u64 bell_tsc)
{
    GPU_PF_VAR(pf_active, lkl_pf_active());
    GPU_PF_VAR(pf_now, pf_active && bell_tsc && GPU_CK_KIND(cookie) == GPU_CK_BELL ? lkl_pf_tsc_ns(bell_tsc) : 0);
    GPU_PF_VAR(pf_observed, pf_active ? gpu_pf_sample(pf_now ? pf_now : lkl_pf_now_ns()) : 0);
    (void)bell_tsc;
    lkl_host_hlock_lock(g->lock);
    if (g->evq_tail - g->evq_head < g->evq_cap) {
        struct gpu_evt *e = &g->evq[g->evq_tail % g->evq_cap];

        e->cookie = cookie;
        e->data = data;
        e->flags = flags;
        GPU_PF_DO(e->pf_observed = pf_observed);
#if LKL_TARGET_GPU_PIPE
        e->bell_tsc = bell_tsc;
#endif
        g->evq_tail++;
        GPU_PF_DO(if (pf_observed) GPU_PF_REC(GPU_EVENT_OBSERVE, pf_observed,
                      cookie, flags, g->evq_tail - g->evq_head));
    } else {
        g->evq_dropped++;                           /* cannot happen: at most one armed registration per ring and per context */
    }
    lkl_host_hlock_unlock(g->lock);
}

static int
evq_pop(struct gpu_dev *g, struct gpu_evt *out)
{
    int have = 0;

    lkl_host_hlock_lock(g->lock);
    if (g->evq_tail != g->evq_head) {
        *out = g->evq[g->evq_head % g->evq_cap];
        g->evq_head++;
        GPU_PF_SPAN(GPU_EVENT_TAKE, out->pf_observed, out->cookie, out->flags, g->evq_tail - g->evq_head);
        have = 1;
    }
    lkl_host_hlock_unlock(g->lock);
    return have;
}

static struct gpu_job *
inbox_pop(struct gpu_dev *g)
{
    struct gpu_job *j;

    lkl_host_hlock_lock(g->lock);
    j = g->in_head;
    if (j != NULL && gpu_cursor_lane && !j->cursor && g->lane_skips < GPU_LANE_MAX_SKIP) {
        /* docs/PS5_GPU_LANES.md L1: a cursorq request depends on no queued control job (the guest waited for its image's transfer before posting it): the first one within the scan window goes first */
        struct gpu_job *prev = j, *p = j->next;
        u32 n;

        for (n = 0; p != NULL && n < GPU_LANE_SCAN; n++, prev = p, p = p->next)
            if (p->cursor) {
                prev->next = p->next;
                if (g->in_tail == p)
                    g->in_tail = prev;
                p->next = NULL;
                g->lane_skips++;
                GPU_PF_DO(gpu_pf_take(g, p));
                GPU_AS_NOTE(g, cursor_first);
                lkl_host_hlock_unlock(g->lock);
                return p;
            }
    }
    if (j != NULL) {
        g->lane_skips = 0;
        g->in_head = j->next;
        if (g->in_head == NULL)
            g->in_tail = NULL;
        j->next = NULL;
        GPU_PF_DO(gpu_pf_take(g, j));
    }
    lkl_host_hlock_unlock(g->lock);
    return j;
}

/* The first cursorq request of the inbox (within GPU_LANE_SCAN * 4 jobs), unlinked; NULL when none. */
static struct gpu_job *
inbox_pop_cursor(struct gpu_dev *g)
{
    struct gpu_job *prev = NULL, *p;
    u32 n;

    lkl_host_hlock_lock(g->lock);
    for (p = g->in_head, n = 0; p != NULL && n < GPU_LANE_SCAN * 4u; prev = p, p = p->next, n++)
        if (p->cursor && !p->deferred) {
            if (prev != NULL)
                prev->next = p->next;
            else
                g->in_head = p->next;
            if (g->in_tail == p)
                g->in_tail = prev;
            p->next = NULL;
            GPU_PF_DO(gpu_pf_take(g, p));
            lkl_host_hlock_unlock(g->lock);
            return p;
        }
    lkl_host_hlock_unlock(g->lock);
    return NULL;
}

#ifdef LKL_DEV_TEST
u32 gpu_wait_service_off;                       /* host tests: 1 = no cursor service while the worker waits (the behaviour before F2: the lane test keeps its old expectations) */
#endif
void
gpu_wait_service(struct gpu_dev *g)
{
    struct gpu_job *j;
    u32 served = 0;

#ifdef LKL_DEV_TEST
    if (__atomic_load_n(&gpu_wait_service_off, __ATOMIC_RELAXED))
        return;
#endif
    if (g->in_service || dev_curthread() != g->worker_td || gpu_should_abort(g) || g->sc.pres == NULL)
        return;
    __atomic_store_n(&g->in_service, 1, __ATOMIC_RELAXED);
    while (served < 64u && (j = inbox_pop_cursor(g)) != NULL) {
        GPU_PF_VAR(pf_outer_job, g->pf_worker_job);

        GPU_PF_DO(g->pf_worker_job = j->pf_id);
        GPU_PF_WORK(GPF_WORK_CURSOR_IN_WAIT, j->pf_id, handle_job(g, j));
        GPU_PF_DO(g->pf_worker_job = pf_outer_job);
        served++;
        GPU_AS_NOTE(g, cursor_in_wait);
    }
    __atomic_store_n(&g->in_service, 0, __ATOMIC_RELAXED);
}

/* ---- the doorbell pump -------------------------------------------------------------------------------------------------------------------------- */

static void
gpu_bell_main(void *arg)
{
    struct gpu_dev *g = arg;
    struct lkl_kq_event ev[16];
    void *td = dev_curthread();

    for (;;) {
        GPU_PF_DO(lkl_pf_thread_cpu_tick(LKL_PF_NATIVE_GPU_BELL));
        int n = DK(kq_op)(td, LKL_KQ_WAIT, g->kq, -1, NULL, ev, 16, -1), i;
        u64 bell_tsc = 0;

        if (__atomic_load_n(&g->bell_stop, __ATOMIC_ACQUIRE))
            break;
        if (n < 0) {
            if (n == -GB_EINTR)
                continue;
            evq_push(g, GPU_CK_MAKE(GPU_CK_PUMP, 0, 0, 1), 0, 0, 0);   /* the wait is broken: tell the worker, then stop */
            gpu_kick(g);
            break;
        }
        for (i = 0; i < n; i++) {
#if LKL_TARGET_GPU_PIPE
            if (bell_tsc == 0 && GPU_CK_KIND((u64)(unsigned long)ev[i].udata) == GPU_CK_BELL)
                bell_tsc = GPIPE_TSC();
#endif
            evq_push(g, (u64)(unsigned long)ev[i].udata, ev[i].data, ev[i].flags, bell_tsc);
        }
        if (n > 0)
            gpu_kick(g);
    }
}

/* ---- the worker ----------------------------------------------------------------------------------------------------------------------------------- */

static int
absent_server(int e)
{
    return e == GB_ENOENT || e == GB_ECONNREFUSED || e == GB_ECONNRESET || e == GB_EPIPE || e == GB_ETIMEDOUT || e == GB_EAGAIN;
}

static void
do_open(struct gpu_dev *g)
{
    void *td = dev_curthread();
    int e;

    e = DK(finstall)(td, g->dir_fp, &g->dir_fd, 0, NULL);     /* finstall requires td == curthread of the owning process: the kproc's table */
    if (e != 0) {
        g->dir_fd = -1;
        g->open_err = e;
        return;
    }
    GST_ADD(g, native_fds, 1);
    (void)DK(fdrop)(g->dir_fp, td);
    g->dir_fp = NULL;
    if (g->wl_dir_fp != NULL) {
        e = DK(finstall)(td, g->wl_dir_fp, &g->wl_dir_fd, 0, NULL);
        if (e != 0) {
            g->wl_dir_fd = -1;
            g->open_err = e;
            return;
        }
        GST_ADD(g, native_fds, 1);
        (void)DK(fdrop)(g->wl_dir_fp, td);
        g->wl_dir_fp = NULL;
    }
    e = DK(kq_op)(td, LKL_KQ_CREATE, -1, -1, NULL, NULL, 0, 0);          /* returns the kqueue descriptor */
    if (e < 0) {
        g->kq = -1;
        g->open_err = -e;
        return;
    }
    g->kq = e;
    GST_ADD(g, native_fds, 1);
    g->bell = dev_thread_create(gpu_bell_main, g);
    if (g->bell == 0) {
        g->open_err = GB_ENOMEM;
        return;
    }
    g->bell_up = 1;
    GST_ADD(g, nthreads, 1);
    DEV_ATOMIC_ADD(&dev_stats.nworkers, 1);
    e = capset_fetch(g, 0);                                   /* BOOT-time capset cache and pool subscription */
    if (e != 0 && (e == GB_EPROTO || !absent_server(e) || (g->cfg.flags & LKL_GPU_F_REQUIRE_SERVER) != 0)) {
        lkl_printf("ps5: gpu: BOOT refused: the GPU server failed the handshake, guest memory, capset or pool request (errno %d)\n", e);     /* 92 is also LKL_BOOT_ERR_SWAP: BOOT's result alone does not say which */
        g->open_err = e;
        return;
    }
    e = sc_start(g);
    if (e != 0) {
        g->open_err = e;
        return;
    }
    g->open_err = 0;
}

static void
do_teardown(struct gpu_dev *g)
{
    void *td = dev_curthread();
    u32 i;

    GPU_EXIT_TRACE(PS5_EX_GPU_TEARDOWN, 0);
    sc_stop(g);                                     /* held flushes complete (their fences signal), the presenter goes, before the resources they read */
    __atomic_store_n(&gx.up, 0, __ATOMIC_SEQ_CST);  /* no new export; the ones in flight finish before the blobs go */
    while (__atomic_load_n(&gx.users, __ATOMIC_SEQ_CST) != 0)
        gx_wait_ms();

    if (g->stg.job != NULL)
        storage_end(g, 1, VGPU_RESP_ERR_UNSPEC);   /* a storage create in flight: its pages stay recorded until the release below proves them */
    while (g->anchor_head != NULL) {
        struct gpu_job *j = g->anchor_head;

        g->anchor_head = j->next;
        job_put(g, j);
    }
    g->anchor_tail = NULL;
    GPU_EXIT_TRACE(PS5_EX_GPU_CONTEXTS, 0);
    for (i = 0; i < GPU_CTX_TABLE; i++)
        if (g->ctx[i].state != GC_FREE)
            ctx_free(g, &g->ctx[i]);
    vt_close(g, &g->virgl_anchor);
    if (g->mq.job != NULL)
        mem_fail(g);                                /* a SIZE_3D / POOL_GIVE in flight: a chunk's pages stay recorded until the release below proves them */
    while (g->mem_head != NULL) {
        struct gpu_job *j = g->mem_head;

        g->mem_head = j->next;
        job_put(g, j);
    }
    g->mem_tail = NULL;
    if (g->kq >= 0) {
        socket_watch_pause(g, &g->pool_sub, &g->pool_sub_armed, &g->pool_sub_gen);
        vt_close(g, &g->pool_sub);
        gpu_guest_release_all(g);                   /* no guest page stays mapped by the server, or the record keeps HALT from releasing the guest's RAM */
    }
    vt_close(g, &g->mem_conn);
    GPU_EXIT_TRACE(PS5_EX_GPU_RESOURCES, 0);
    for (i = 0; g->res != NULL && i < GPU_RES_MAX; i++)
        if (g->res[i].state != GR_FREE)
            res_free(g, &g->res[i]);
    for (i = 0; i < GPU_POOL_MAX; i++) {
        dev_free(g->pool[i].ents);                  /* proved and taken, or still in the record */
        g->pool[i].ents = NULL;
    }
    dev_free(g->anchor_rlist);                      /* the contexts' went with ctx_free */
    g->anchor_rlist = NULL;
    while (g->retire_head != NULL) {
        struct gpu_job *j = g->retire_head;

        g->retire_head = j->ret_next;
        while (j->ret_head != NULL) {
            struct gpu_job *d = j->ret_head;

            j->ret_head = d->next;
            job_put(g, d);
        }
        if (j->ret_orphan || j->ret_answered)
            dev_free(j);                          /* a pinned resource's or an answered detach's proof job: not from the job pool */
        else
            job_put(g, j);                        /* no used entry without terminal proof */
    }
    GPU_EXIT_TRACE(PS5_EX_GPU_BELL_JOIN, 0);
    if (g->bell_up) {
        __atomic_store_n(&g->bell_stop, 1, __ATOMIC_RELEASE);
        (void)DK(kq_op)(td, LKL_KQ_WAKE, g->kq, -1, NULL, NULL, 0, 0);
        dev_ops->thread_join(g->bell);
        g->bell_up = 0;
        GST_SUB(g, nthreads, 1);
        DEV_ATOMIC_SUB(&dev_stats.nworkers, 1);
    }
    if (g->kq >= 0) {
        (void)DK(kern_close)(td, g->kq);
        g->kq = -1;
        GST_SUB(g, native_fds, 1);
    }
    if (g->dir_fd >= 0) {
        (void)DK(kern_close)(td, g->dir_fd);
        g->dir_fd = -1;
        GST_SUB(g, native_fds, 1);
    }
    if (g->wl_dir_fd >= 0) {
        (void)DK(kern_close)(td, g->wl_dir_fd);
        g->wl_dir_fd = -1;
        GST_SUB(g, native_fds, 1);
    }
    GPU_EXIT_TRACE(PS5_EX_GPU_TEARDOWN_END, 0);
}

/* The worker stood still, and perhaps the server with it: what was under way gets the time it had left. */
static void
parked_shift(struct gpu_dev *g)
{
    const u64 ms = __atomic_exchange_n(&g->parked_ms, 0, __ATOMIC_ACQ_REL);
    u32 i;

    for (i = 0; ms != 0 && i < GPU_CTX_TABLE; i++) {
        struct gpu_ctx *c = &g->ctx[i];

        if (c->state != GC_LIVE)
            continue;
        if (vt_fixed_active(&c->c))
            c->c.fixed.deadline_ms += ms;
        if (c->vs.hold_end != 0) {
            c->vs.hold_until += ms;
            c->vs.hold_end += ms;
        }
    }
}

/* The worker's idle wait is DEAD-agnostic (HALT flags the core DEAD before the devices go): under DEAD, and while lkl_dev_gpu_hold has it STILL, it takes no more guest work (under DEAD completing
 * a request would run Linux) and only serves the stop, whose teardown closes the kproc descriptors that nobody else can. */
/* The worker role.  Returns 0 after the teardown (the device stops), 1 when a job of this thread gave the role away. */
static int
gpu_lead(struct gpu_dev *g)
{
    const u32 gen = g->lead_gen;
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("gpu.worker"));
    u32 event_burst = 0;

    for (;;) {
        GPU_PF_DO(lkl_pf_thread_cpu_tick(LKL_PF_NATIVE_GPU_WORKER));
        u32 seen = __atomic_load_n(&g->kick, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g->hb_ns, lkl_mw_now(), __ATOMIC_RELAXED);
        struct gpu_evt ev;
        struct gpu_job *j;
        int stop, open, idle;

        if (__atomic_load_n(&g->resume_wait, __ATOMIC_SEQ_CST) != 0) {       /* a thread whose call returned finishes its job first */
            gpu_run_drop(g);
            while (__atomic_load_n(&g->resume_wait, __ATOMIC_SEQ_CST) != 0)
                gpu_run_sleep(g, __atomic_load_n(&g->run_seq, __ATOMIC_SEQ_CST));
            gpu_run_take(g);
        }
        idle = __atomic_load_n(&g->hold, __ATOMIC_ACQUIRE) == LKL_GPU_STILL;
        if (!idle && __atomic_load_n(&g->parked_ms, __ATOMIC_RELAXED) != 0)
            parked_shift(g);
        if (g->lose_pending && !idle)
            gpu_apply_lost(g);
        if (g->ctx_ending != 0 && !idle)
            ctx_endings(g);
        lkl_host_hlock_lock(g->lock);
        open = g->open_req == 1;
        if (open)
            g->open_req = 2;
        stop = __atomic_load_n(&g->stopping, __ATOMIC_ACQUIRE);
        lkl_host_hlock_unlock(g->lock);
        if (open) {
            lkl_mw_found(&mw, &g->kick);                /* producer-driven work (the open request, an event, a job) found after a timed-out wait with the kick word unmoved: the wake never came */
            do_open(g);
            lkl_host_hlock_lock(g->lock);
            g->open_req = 3;
            lkl_host_hlock_unlock(g->lock);
            gpu_done(g);
            continue;
        }
        if (stop)
            break;
        gpu_live_tick(g);
        idle |= lkl_host_is_dead();
        if (!idle) {
            gpu_trace_window(g);
            retire_stat_window();
            vs_deadline_scan(g);
            GPU_PF_WORK(GPF_WORK_RELEASE, 0, scanout_releases_send(g, NULL));
            posts_send(g);                          /* before retire_tick: a proof follows the UNREF it depends on */
            if (g->lead_gen != gen)
                return 1;
#if LKL_PF
            if (__atomic_load_n(&g->sc.rb_state, __ATOMIC_ACQUIRE) == 2)
                GPU_PF_BUSY(GPW_RB, GPF_WORK_RB, g->sc.pf_rb_frame, sc_readback_done(g));
            else
#endif
                GPIPE_BUSY(GPW_RB, sc_readback_done(g));
            retire_tick(g);
            retire_proofs_ask(g);
            if (g->lead_gen != gen)
                return 1;
            GPU_PF_BUSY(GPW_TICK, GPF_WORK_TICK, 0, sc_tick(g));
            if (event_burst < 8 && evq_pop(g, &ev)) {
                event_burst++;
                lkl_mw_found(&mw, &g->kick);
                {
                    lkl_u64 ft0 = lkl_ft_tsc();

                    GPU_PF_BUSY(GPW_EVENT, GPF_WORK_EVENT, ev.cookie, handle_event(g, &ev));
                    LKL_FT_END("gpu.event", ft0);
                }
                if (g->lead_gen != gen)
                    return 1;
                continue;
            }
            j = inbox_pop(g);
            if (j != NULL) {
                event_burst = 0;
                lkl_mw_found(&mw, &g->kick);
                GPIPE_POP(g);
                GPU_PF_DO(g->pf_worker_job = j->pf_id);
                GPU_PF_BUSY(GPW_JOB, GPF_WORK_JOB, j->pf_id, handle_job(g, j));
                GPU_PF_DO(g->pf_worker_job = 0);
                if (g->lead_gen != gen)
                    return 1;
                continue;
            }
            if (event_burst == 8) {
                event_burst = 0;
                continue;                          /* give the remaining events another turn */
            }
            event_burst = 0;
        }
        {
            u64 dl = idle ? 0 : sc_deadline_ms(g);
            u32 ms = GPU_IDLE_MS;

            if (g->vs_deadline_ms != 0 && (dl == 0 || g->vs_deadline_ms < dl) && !idle)
                dl = g->vs_deadline_ms;
            if (g->retire_due != 0 && (dl == 0 || g->retire_due < dl) && !idle)
                dl = g->retire_due;

            if (dl != 0) {                          /* the presenter's frame timer */
                u64 now = gpu_now_ms();
                u64 d = dl > now ? dl - now : 1;

                if (d < ms)
                    ms = (u32)d;
            }
            __atomic_store_n(&g->worker_wait, 1, __ATOMIC_RELAXED);
            gpu_run_drop(g);
            GPU_PF_IDLE((void)lkl_mw_wait_ms_teardown(&mw, &g->kick, seen, ms));
            __atomic_store_n(&g->worker_wait, 0, __ATOMIC_RELAXED);
            gpu_run_take(g);
        }
    }
    while (g->holds != NULL) {                      /* their calls end with ECANCELED */
        gpu_run_drop(g);
        gpu_run_sleep(g, __atomic_load_n(&g->run_seq, __ATOMIC_SEQ_CST));
        gpu_run_take(g);
    }
    __atomic_store_n(&g->worker_td, NULL, __ATOMIC_RELEASE);
    do_teardown(g);
    return 0;
}

/* The device's threads (the one dev_add made and the spares): the one without a job in a wait takes the worker role. */
static void
gpu_worker(void *arg)
{
    struct gpu_dev *g = arg;

    for (;;) {
        const u32 seen = __atomic_load_n(&g->run_seq, __ATOMIC_SEQ_CST);
        int lead, done, more;

        lkl_host_hlock_lock(g->lock);
        done = g->threads_exit != 0;
        lead = !done && g->lead == 0 && __atomic_load_n(&g->resume_wait, __ATOMIC_SEQ_CST) == 0;
        if (lead)
            g->lead = 1;
        lkl_host_hlock_unlock(g->lock);
        if (done)
            break;
        if (!lead) {
            gpu_run_sleep(g, seen);
            continue;
        }
        __atomic_sub_fetch(&g->nidle, 1, __ATOMIC_SEQ_CST);
        gpu_run_take(g);
        g->lead_td = dev_curthread();
        __atomic_store_n(&g->worker_td, g->lead_td, __ATOMIC_RELEASE);
        more = gpu_lead(g);
        if (!more) {
            g->lead_td = NULL;
            lkl_host_hlock_lock(g->lock);
            g->threads_exit = 1;
            lkl_host_hlock_unlock(g->lock);
        }
        __atomic_add_fetch(&g->nidle, 1, __ATOMIC_SEQ_CST);
        gpu_run_drop(g);
    }
    __atomic_sub_fetch(&g->nidle, 1, __ATOMIC_SEQ_CST);
}

/* ---- the virtio side -------------------------------------------------------------------------------------------------------------------------------- */

static int
gpu_check_features(struct dev_vdev *dev)
{
    return (dev->driver_features & ~dev->device_features) == 0 ? 0 : -LKL_EINVAL;
}

/* Runs on the LKL CPU-lease holder: never sleeps, never touches the server. */
static int
gpu_enqueue(struct dev_vdev *dev, int q, struct dev_vreq *req)
{
    struct gpu_dev *g = (struct gpu_dev *)dev;
    struct gpu_job *j, **head = &g->in_head, **tail = &g->in_tail;

    if (q != 0 && g->sc.cfg_w == 0) {               /* cursorq without a scanout: no cursors exist; nothing to answer */
        GST_ADD(g, cursor_requests, 1);
        GPU_PF_VAR(pf_id, gpu_pf_bypass(req, 1));
        dev_virtio_req_complete(req, 0);
        GPU_PF_POINT(GPU_JOB_ANSWER, pf_id, 0, 0);
        return 0;
    }
    GPU_PF_VAR(pf_inbox_at, gpu_pf_stamp());
    j = job_get(g);
    if (j == NULL || __atomic_load_n(&g->stopping, __ATOMIC_ACQUIRE)) {
        if (j != NULL)
            job_put(g, j);
        GPU_PF_VAR(pf_id, gpu_pf_bypass(req, j == NULL ? 2 : 3));
        dev_virtio_req_complete(req, 0);
        GPU_PF_POINT(GPU_JOB_ANSWER, pf_id, 0, 0);
        return 0;
    }
    j->req = req;
    GPU_PF_DO(j->pf_id = dev_virtio_pf_job(req, &j->pf_vq, &j->pf_metadata_window));
    j->cursor = q != 0;
    j->ft_enq = lkl_ft_tsc();
    GPIPE_ENQ(j);
    GPU_PF_DO(j->pf_inbox_at = pf_inbox_at);
    j->enq_ms = gpu_now_ms();
#if LKL_GPU_FENCE_TRACE
    j->rx_ns = gpu_now_ns();
#endif
    lkl_host_hlock_lock(g->lock);
    j->order = ++g->next_order;
    if (g->hold != LKL_GPU_GO) {
        head = &g->held_head;
        tail = &g->held_tail;
        g->nheld++;
    }
    if (*tail != NULL)
        (*tail)->next = j;
    else
        *head = j;
    *tail = j;
    GPU_PF_DO(++g->pf_inbox_depth);
    GPU_PF_DO(if (pf_inbox_at) GPU_PF_REC(GPU_JOB_ENQUEUE, pf_inbox_at,
                  j->pf_id, j->pf_vq, g->pf_inbox_depth));
    lkl_host_hlock_unlock(g->lock);
    gpu_kick(g);
    return 0;
}

/* The driver wrote the config space: events_clear (offset 4) clears the bits of events_read (virtio-gpu spec).  Runs on the LKL CPU-lease holder. */
static void
gpu_config_write(struct dev_vdev *dev, int offset, int size)
{
    struct gpu_dev *g = (struct gpu_dev *)dev;

    if (offset < 8 && offset + size > 4) {
        u32 *ev_read = (u32 *)&g->config[0], *ev_clear = (u32 *)&g->config[4];
        u32 clear = __atomic_exchange_n(ev_clear, 0, __ATOMIC_ACQ_REL);

        __atomic_and_fetch(ev_read, ~clear, __ATOMIC_ACQ_REL);
    }
}

void
gpu_cfg_event(struct gpu_dev *g, u32 events)
{
    __atomic_or_fetch((u32 *)&g->config[0], events, __ATOMIC_ACQ_REL);
    dev_virtio_config_changed(&g->dev);
}

static int
gpu_shm_region(struct dev_vdev *dev, u32 id, u64 *base, u64 *len)
{
    struct gpu_dev *g = (struct gpu_dev *)dev;

    if (id != VGPU_SHM_ID_HOST_VISIBLE)
        return -1;
    *base = LKL_GPU_REGION_BASE;
    *len = g->cfg.region_bytes;
    return 0;
}

/* The requests that came during a hold are the newest: behind everything in the inbox.  Under g->lock. */
static void
held_to_inbox(struct gpu_dev *g)
{
    if (g->held_head == NULL)
        return;
    if (g->in_tail != NULL)
        g->in_tail->next = g->held_head;
    else
        g->in_head = g->held_head;
    g->in_tail = g->held_tail;
    g->held_head = g->held_tail = NULL;
    g->nheld = 0;
}

static void
gpu_shutdown(struct dev_vdev *dev)
{
    struct gpu_dev *g = (struct gpu_dev *)dev;
    struct gpu_job *j;
    GPU_EXIT_TRACE(PS5_EX_GPU_STOP, 0);

#if LKL_GPU_REGION_STATS
    hv_line(g, "end");
#endif
    lkl_host_hlock_lock(g->lock);
    __atomic_store_n(&g->stopping, 1, __ATOMIC_RELEASE);
    held_to_inbox(g);
    while ((j = g->in_head) != NULL) {              /* queued work is dropped: the guest is gone */
        g->in_head = j->next;
        GPU_PF_UNWAIT(j);
        GPU_PF_POINT(GPU_JOB_CANCEL, j->pf_id, 0, 0);
        j->next = g->free_jobs;
        g->free_jobs = j;
    }
    g->in_tail = NULL;
    GPU_PF_DO(g->pf_inbox_depth = 0);
    lkl_host_hlock_unlock(g->lock);
    gpu_kick(g);
    if (g->worker_up) {
        GPU_EXIT_TRACE(PS5_EX_GPU_WORKER_JOIN, 0);
        /* The worker's teardown asks the server again until it proved every guest page unmapped (gpu_guest_release_all), without a time limit: g is never freed under it.  The finalizer
         * runs on its own thread and HALT answers EBUSY until it ends (core/entry/boot.c). */
        while (dev_ops->thread_join(g->worker) != 0)
            ;
        g->worker_up = 0;
        GST_SUB(g, nthreads, 1);
        DEV_ATOMIC_SUB(&dev_stats.nworkers, 1);
        while (g->nspare != 0) {                    /* no new ones after the teardown */
            while (dev_ops->thread_join(g->spare[g->nspare - 1u]) != 0)
                ;
            g->nspare--;
            GST_SUB(g, nthreads, 1);
            DEV_ATOMIC_SUB(&dev_stats.nworkers, 1);
        }
    }
}

static void
gpu_release(struct dev_vdev *dev)
{
    struct gpu_dev *g = (struct gpu_dev *)dev;
    GPU_EXIT_TRACE(PS5_EX_GPU_RELEASE, 0);

    if (g->dir_fp != NULL)
        (void)DK(fdrop)(g->dir_fp, dev_curthread());
    if (g->wl_dir_fp != NULL)
        (void)DK(fdrop)(g->wl_dir_fp, dev_curthread());
    if (g->lock != NULL)
        lkl_host_hlock_free(g->lock);
    if (gx.lock != NULL) {
        lkl_host_hlock_free(gx.lock);
        gx.lock = NULL;
    }
    dev_free(gx.e);
    gx.e = NULL;
    dev_free(g->jobs);
    dev_free(g->evq);
    dev_free(g->res);
    dev_free(g->res_head);
    dev_free(g->res_free);
    dev_free(g->proved);
    dev_free(g);
}

static const struct dev_vdev_ops gpu_vdev_ops = {
    .check_features = gpu_check_features,
    .enqueue = gpu_enqueue,
    .shutdown = gpu_shutdown,
    .shm_region = gpu_shm_region,
    .config_write = gpu_config_write,
};

static int
gpu_wait_open(struct gpu_dev *g)
{
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("gpu.open_wait"));

    for (;;) {
        u32 seen = __atomic_load_n(&g->done, __ATOMIC_SEQ_CST);
        int reached;

        lkl_host_hlock_lock(g->lock);
        reached = g->open_req == 3;
        lkl_host_hlock_unlock(g->lock);
        if (reached) {
            lkl_mw_found(&mw, &g->done);
            return 0;
        }
        (void)lkl_mw_wait_ms_teardown(&mw, &g->done, seen, 100);
    }
}

static int
cfg_ok(const struct lkl_gpu_cfg *cfg)
{
    u32 i;

    if (cfg->size != sizeof(*cfg) || (cfg->flags & ~(LKL_GPU_F_REQUIRE_SERVER | LKL_GPU_F_SCANOUT_CRC | LKL_GPU_F_VIRGL)) != 0 || cfg->dirfd < 0 || cfg->max_contexts > LKL_GPU_MAX_CONTEXTS ||
        (cfg->region_bytes & (GPU_PAGE - 1)) != 0 || cfg->region_bytes > (1ull << 40) || cfg->reserved != 0)
        return 0;
    if ((cfg->scanout_w == 0) != (cfg->scanout_h == 0) || (u64)cfg->scanout_w * cfg->scanout_h > GPU_SC_MAX_PIXELS || cfg->scanout_w > 8192 || cfg->scanout_h > 8192 ||
        (cfg->scanout_w != 0 && (cfg->scanout_w < 32 || cfg->scanout_h < 32)) || (cfg->scanout_w == 0 && (cfg->scanout_hz != 0 || (cfg->flags & LKL_GPU_F_SCANOUT_CRC) != 0)) ||
        cfg->scanout_hz > 240)
        return 0;
    if (cfg->wl_name[0] != '\0') {
        for (i = 0; i < sizeof(cfg->wl_name) && cfg->wl_name[i] != '\0'; i++)
            ;
        if (i == sizeof(cfg->wl_name) || cfg->wl_name[0] == '/' || cfg->scanout_w == 0 || cfg->wl_dirfd < 0 || cfg->wl_pad != 0)
            return 0;
    } else if (cfg->wl_dirfd != 0 || cfg->wl_pad != 0) {
        return 0;
    }
    for (i = 0; i < sizeof(cfg->socket_name) && cfg->socket_name[i] != '\0'; i++)
        ;
    return i != 0 && i < sizeof(cfg->socket_name) && cfg->socket_name[0] != '/';
}

int
lkl_dev_gpu_add(const struct lkl_gpu_cfg *cfg, int *id_out)
{
    const struct lkl_kimports *ki = dev_ki;
    const struct lkl_kabi *k = dev_kabi;
    struct gpu_dev *g;
    int err;
    u32 i;

    if (ki == NULL || cfg == NULL || !cfg_ok(cfg))
        return LKL_EINVAL;
    if (gpu_dev0 != NULL)
        return LKL_EBUSY;
    if (ki->kq_op == NULL || ki->shm_map == NULL || ki->shm_unmap == NULL || ki->pmap_kextract == NULL || ki->shm_file_info == NULL ||
        ki->m_freem == NULL || ki->kern_socket == NULL || ki->kern_connectat == NULL || ki->kern_sendit == NULL || ki->soreceive == NULL ||
        ki->kern_setsockopt == NULL || ki->kern_close == NULL || ki->fget == NULL || ki->fdrop == NULL || ki->finstall == NULL)
        return LKL_ENOSYS;
    if (k->sizeof_msghdr != 48 || k->sizeof_iovec != 16 || k->sizeof_uio > 160 || k->thread_td_retval == LKL_KABI_ABSENT || k->file_f_data == LKL_KABI_ABSENT ||
        k->uio_uio_iov == LKL_KABI_ABSENT || k->uio_uio_iovcnt == LKL_KABI_ABSENT || k->uio_uio_offset == LKL_KABI_ABSENT || k->uio_uio_resid == LKL_KABI_ABSENT ||
        k->uio_uio_segflg == LKL_KABI_ABSENT || k->uio_uio_rw == LKL_KABI_ABSENT || k->uio_uio_td == LKL_KABI_ABSENT || k->mbuf_m_next == LKL_KABI_ABSENT ||
        k->mbuf_m_data == LKL_KABI_ABSENT || k->mbuf_m_len == LKL_KABI_ABSENT || k->k_UIO_SYSSPACE == 0)
        return LKL_ENOSYS;
    err = lkl_win_init();
    if (err != 0)
        return err;
    dev_memset(&gpu_st, 0, sizeof(gpu_st));
    dev_memset(&gpu_gx, 0, sizeof(gpu_gx));
    gpu_gx.started = 1;
    dev_memset(&gpu_ss, 0, sizeof(gpu_ss));
    dev_memset(&gpu_as, 0, sizeof(gpu_as));
#if LKL_TARGET_GPU_PIPE
    gpu_pipe_reset();
#endif
    __atomic_store_n(&gpu_handshake_refused, 0, __ATOMIC_RELAXED);
#if LKL_GPU_BLOB_TRACE
    __atomic_store_n(&gpu_blob_trace_n, 0, __ATOMIC_RELAXED);       /* the 16-line budget is per device start (BOOT) */
#endif
#if LKL_GPU_REGION_STATS
    hv_live = hv_peak = hv_logged = 0;
    hv_n = 0;
#endif
#if LKL_GPU_SLOW_JOB
    sj_n = sj_cur_type = sj_cur_ctx = 0;
    sj_cur_start = 0;
#endif
    g = dev_alloc(sizeof(*g));
    if (g == NULL)
        return LKL_ENOMEM;
    GPU_RT_RESET();
    dev_memcpy(&g->cfg, cfg, sizeof(g->cfg));      /* not a struct assignment: the freestanding core has no memcpy */
    if (g->cfg.max_contexts == 0)
        g->cfg.max_contexts = LKL_GPU_DEFAULT_CONTEXTS;
    if (g->cfg.region_bytes == 0)
        g->cfg.region_bytes = LKL_GPU_DEFAULT_REGION;
    if (g->cfg.io_timeout_ms == 0)
        g->cfg.io_timeout_ms = LKL_GPU_DEFAULT_IO_MS;
    g->virgl_anchor.fd = -1;
    g->mem_conn.fd = -1;
    g->pool_sub.fd = -1;
    g->dir_fd = -1;
    g->wl_dir_fd = -1;
    g->kq = -1;
    for (i = 0; i < GPU_CTX_TABLE; i++)
        g->ctx[i].c.fd = -1;
    g->evq_cap = GPU_EVQ;
    g->jobs = dev_alloc(GPU_QUEUE_NUM * sizeof(struct gpu_job));
    g->evq = dev_alloc(g->evq_cap * sizeof(struct gpu_evt));
    g->res = dev_alloc(GPU_RES_MAX * sizeof(struct gpu_res));
    g->res_head = dev_alloc(GPU_RES_HASH * sizeof(u32));
    g->res_free = dev_alloc(GPU_RES_MAX * sizeof(u32));
    g->proved = dev_alloc(GPU_RES_MAX * sizeof(u32));
    g->lock = lkl_host_hlock_alloc();
    gx.lock = lkl_host_hlock_alloc();
    gx.e = dev_alloc(GPU_RES_MAX * sizeof(struct gpu_exp));
    __atomic_store_n(&gx.up, 0, __ATOMIC_SEQ_CST);
    for (i = 0; gx.e != NULL && i < GPU_RES_MAX; i++)
        gx.e[i].fd = -1;
    if (g->jobs == NULL || g->evq == NULL || g->res == NULL || g->res_head == NULL || g->res_free == NULL || g->proved == NULL || g->lock == NULL || gx.lock == NULL || gx.e == NULL) {
        err = LKL_ENOMEM;
        goto fail_unregistered;
    }
    for (i = 0; i < GPU_RES_MAX; i++) {
        g->res[i].fd = -1;
        g->res_free[GPU_RES_MAX - 1u - i] = i;      /* index 0 is handed out first */
    }
    g->res_nfree = GPU_RES_MAX;
    for (i = 0; i < GPU_QUEUE_NUM; i++) {
        g->jobs[i].next = g->free_jobs;
        g->free_jobs = &g->jobs[i];
    }
    {
        lkl_u64 rights[4];

        (void)ki->cap_rights_init_(0, rights, 0ull);
        err = ki->fget(dev_curthread(), cfg->dirfd, rights, &g->dir_fp);
        if (err != 0) {
            g->dir_fp = NULL;
            goto fail_unregistered;
        }
        if (cfg->wl_name[0] != '\0') {
            if (ki->shm_create == NULL || ki->kern_ftruncate == NULL || ki->shm_map == NULL || ki->shm_unmap == NULL || ki->m_get2 == NULL) {
                err = LKL_ENOSYS;
                goto fail_unregistered;
            }
            err = ki->fget(dev_curthread(), cfg->wl_dirfd, rights, &g->wl_dir_fp);
            if (err != 0) {
                g->wl_dir_fp = NULL;
                goto fail_unregistered;
            }
        }
    }
    sc_init(g);
    g->config[8] = g->sc.cfg_w != 0 ? 1 : 0;        /* num_scanouts (plan 3.20: one, opt-in) */
    g->config[12] = 1;                              /* num_capsets = 1 */
    g->config[16] = 1;                              /* LKL private vblank config ABI v1 */
    g->dev.device_id = DEV_VIRTIO_ID_GPU;
    g->dev.device_features = (1ull << VGPU_F_VIRGL) | (1ull << VGPU_F_RESOURCE_BLOB) | (1ull << VGPU_F_CONTEXT_INIT);
    if (gpu_edid_enable != 0 && g->sc.cfg_w != 0)
        g->dev.device_features |= 1ull << VGPU_F_EDID;   /* the scanout's EDID (docs/PS5_GPU_EDID.md) */
    g->dev.config_data = g->config;
    g->dev.config_len = sizeof(g->config);
    g->dev.ops = &gpu_vdev_ops;
    g->dev.async = 1;
    g->dev.bufs_lazy = 1;
    g->dev.release = gpu_release;
    err = dev_virtio_setup_pci(&g->dev, 2, GPU_QUEUE_NUM, "gpu");
    if (err != 0)
        goto fail_unregistered;
    g->nidle = 1;
    __atomic_store_n(&gpu_dev0, g, __ATOMIC_SEQ_CST);
    g->worker = dev_thread_create(gpu_worker, g);
    if (g->worker == 0) {
        gft_detach();
        dev_virtio_cleanup(&g->dev);                /* frees g */
        return LKL_ENOMEM;
    }
    g->worker_up = 1;
    GST_ADD(g, nthreads, 1);
    DEV_ATOMIC_ADD(&dev_stats.nworkers, 1);
    lkl_host_hlock_lock(g->lock);
    g->open_req = 1;
    lkl_host_hlock_unlock(g->lock);
    gpu_kick(g);
    (void)gpu_wait_open(g);
    err = g->open_err;
    if (err != 0) {
        gft_detach();
        dev_virtio_cleanup(&g->dev);                /* shutdown joins the worker, which closes what it opened; release frees g */
        return err;
    }
    if (id_out != NULL)
        *id_out = (int)g->dev.mmio_id;
    __atomic_store_n(&gx.up, 1, __ATOMIC_SEQ_CST);
    return 0;
fail_unregistered:
    gpu_release(&g->dev);
    return err;
}

int
lkl_dev_gpu_display(int connected, lkl_u32 w, lkl_u32 h)
{
    struct gpu_dev *g = gpu_dev0;

    if (g == NULL)
        return LKL_ENXIO;
    if (g->sc.cfg_w == 0 || !g->sc.headless || (connected && (w != 0 || h != 0) && (w < 32 || h < 32 || (u64)w * h > GPU_SC_MAX_PIXELS)))
        return LKL_EINVAL;
    evq_push(g, GPU_CK_MAKE(GPU_CK_DISPLAY, 0, 0, 0), (lkl_s64)((u64)w | ((u64)h << 32)), connected ? 1u : 0u, 0);
    gpu_kick(g);
    return 0;
}

int
lkl_dev_gpu_hold(lkl_u32 how)
{
    struct gpu_dev *g;
    int open = 0;

    __atomic_add_fetch(&gpu_ft_users, 1, __ATOMIC_SEQ_CST);
    g = __atomic_load_n(&gpu_dev0, __ATOMIC_SEQ_CST);
    if (g != NULL) {
        const u64 now = gpu_now_ms();

        lkl_host_hlock_lock(g->lock);
        if (how == LKL_GPU_GO) {
            if (g->hold == LKL_GPU_STILL)
                __atomic_add_fetch(&g->parked_ms, now - g->parked_at, __ATOMIC_ACQ_REL);
            held_to_inbox(g);
            __atomic_store_n(&g->hold, LKL_GPU_GO, __ATOMIC_RELEASE);
        } else if (g->hold == how - 1u) {           /* STILL only follows FINISH: a GO in between has ended the hold */
            g->parked_at = now;
            __atomic_store_n(&g->hold, how, __ATOMIC_RELEASE);
        }
        open = g->hold == LKL_GPU_FINISH && g->njobs != g->nheld;
        lkl_host_hlock_unlock(g->lock);
        gpu_kick(g);
    }
    __atomic_sub_fetch(&gpu_ft_users, 1, __ATOMIC_SEQ_CST);
    return open;
}

void
dev_gpu_fini(void)
{
    struct gpu_dev *g = gpu_dev0;

    if (g == NULL)
        return;
    gft_detach();
    dev_virtio_cleanup(&g->dev);                    /* shutdown (the worker closes every descriptor), then release frees g */
}

void
lkl_dev_gpu_stats(struct lkl_gpu_stats *out)
{
    const lkl_u64 *src = (const lkl_u64 *)&gpu_st;
    lkl_u64 *dst = (lkl_u64 *)out;
    u32 i, n = (u32)(sizeof(*out) / sizeof(lkl_u64));

    if (out == NULL)
        return;
    /* every field is a naturally aligned 8-byte word or an aligned pair of 4-byte words updated with relaxed atomics: copy word by word */
    for (i = 0; i < n; i++)
        dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
}

lkl_u64
lkl_dev_gpu_handshake_refused(void)
{
    return __atomic_load_n(&gpu_handshake_refused, __ATOMIC_RELAXED);
}
