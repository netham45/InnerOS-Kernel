/* Included by dev_gpu_pipe.inc. The worker owns an active window; the sampler
 * flips its index only between samples, then prints and clears the detached window.
 * Neither thread waits for the other, and in-flight jobs retain their own stamps. */
#define GPC_BINS 40u
#define GPC_TOP 8u
#define GPC_WRITING 2u

enum { GPC_QUEUE, GPC_EXEC, GPC_NOTIFY, GPC_FENCE, GPC_STAGES };

struct gpc_hist {
    u64 sum, max;
    u32 n, bin[GPC_BINS];
};

struct gpc_slow {
    u64 end, total, queue, exec, fence, fence_id;
    u32 type, ctx, bytes;
};

struct gpc_window {
    struct gpc_hist cmd[GPT_N][GPC_STAGES];
    struct gpc_slow top[GPC_TOP];
};

static struct gpc_window gpc_win[2];
static unsigned gpc_state;           /* active index | GPC_WRITING */

static void
gpc_reset(void)
{
    dev_memset(gpc_win, 0, sizeof(gpc_win));
    __atomic_store_n(&gpc_state, 0, __ATOMIC_RELAXED);
}

static void
gpc_add(struct gpc_hist *h, u64 ticks)
{
    u32 b = ticks != 0 ? 64u - (u32)__builtin_clzll(ticks) : 0;

    h->bin[b < GPC_BINS ? b : GPC_BINS - 1u]++;
    h->n++;
    h->sum += ticks;
    if (ticks > h->max)
        h->max = ticks;
}

static void
gpc_record(const struct gpu_job *j, u64 end)
{
    unsigned i, active = __atomic_fetch_or(&gpc_state, GPC_WRITING, __ATOMIC_ACQUIRE);
    struct gpc_window *w = &gpc_win[active];
    struct gpc_hist *h = w->cmd[pp_tidx(j->hdr.type)];
    u64 queue = pp_sub(j->pp_start, j->pp_enq_tsc);
    u64 exec = pp_sub(j->pp_done, j->pp_start);
    u64 notify = pp_sub(end, j->pp_done);
    u64 fence = j->pp_fence != 0 ? pp_sub(j->pp_done, j->pp_fence) : 0;
    u64 total = queue + exec + notify;

    gpc_add(&h[GPC_QUEUE], queue);
    gpc_add(&h[GPC_EXEC], exec);
    gpc_add(&h[GPC_NOTIFY], notify);
    if (j->pp_fence != 0)
        gpc_add(&h[GPC_FENCE], fence);
    if (total > w->top[GPC_TOP - 1u].total) {
        for (i = GPC_TOP - 1u; i != 0 && total > w->top[i - 1u].total; i--)
            w->top[i] = w->top[i - 1u];
        w->top[i] = (struct gpc_slow){end, total, queue, exec, fence, j->hdr.fence_id,
                                    j->hdr.type, j->hdr.ctx_id, j->out_bytes};
    }
    __atomic_store_n(&gpc_state, active, __ATOMIC_RELEASE);
}

static u64
gpc_pct(const struct gpc_hist *h, u32 pct)
{
    u64 seen = 0, rank = ((u64)h->n * pct + 99u) / 100u;
    u32 b;

    for (b = 0; b < GPC_BINS - 1u; b++) {
        seen += h->bin[b];
        if (seen >= rank)
            return (1ull << b) - 1u;
    }
    return h->max;                          /* overflow bin: max is a valid upper bound */
}

static unsigned long long
gpc_us(u64 ticks, u64 khz)
{
    return ticks * 1000u / khz;
}

static void
gpc_dump(u64 khz)
{
    static const char *const name[] = {"queue", "exec", "notify", "fence"};
    unsigned i, s, b, active = __atomic_load_n(&gpc_state, __ATOMIC_RELAXED);
    struct gpc_window *w;

    if (khz == 0 || (active & GPC_WRITING) ||
        !__atomic_compare_exchange_n(&gpc_state, &active, active ^ 1u, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;                             /* a sample in progress: carry this window to the next dump */
    w = &gpc_win[active];
    if (w->top[0].total != 0)
        lkl_printf("ps5: gpipe cmd-clock tsc_khz=%llu\n", (unsigned long long)khz);
    for (i = 0; i < GPT_N; i++) {
        u32 type = i < 16u ? 0x100u + i : i < 32u ? 0x200u + i - 16u : i < 34u ? 0x300u + i - 32u : 0;

        for (s = 0; s < GPC_STAGES; s++) {
            const struct gpc_hist *h = &w->cmd[i][s];

            if (h->n == 0)
                continue;
            lkl_printf("ps5: gpipe cmd-phase type=0x%x stage=%s n=%u avg_us=%llu p50_us<=%llu p99_us<=%llu max_us=%llu\n",
                       type, name[s], h->n, gpc_us(h->sum / h->n, khz), gpc_us(gpc_pct(h, 50), khz),
                       gpc_us(gpc_pct(h, 99), khz), gpc_us(h->max, khz));
            for (b = 0; b < GPC_BINS; b += 8)
                if (h->bin[b] | h->bin[b+1] | h->bin[b+2] | h->bin[b+3] | h->bin[b+4] | h->bin[b+5] | h->bin[b+6] | h->bin[b+7])
                    lkl_printf("ps5: gpipe cmd-hist type=0x%x stage=%s b=%u counts=%u,%u,%u,%u,%u,%u,%u,%u\n",
                               type, name[s], b, h->bin[b], h->bin[b+1], h->bin[b+2], h->bin[b+3],
                               h->bin[b+4], h->bin[b+5], h->bin[b+6], h->bin[b+7]);
        }
    }
    for (i = 0; i < GPC_TOP && w->top[i].total != 0; i++) {
        const struct gpc_slow *r = &w->top[i];

        lkl_printf("ps5: gpipe cmd-slow rank=%u type=0x%x ctx=%u bytes=%u fence=%llu tsc=%llu us=%llu/%llu/%llu/%llu/%llu\n",
                   i+1u, r->type, r->ctx, r->bytes, (unsigned long long)r->fence_id, (unsigned long long)r->end,
                   gpc_us(r->total, khz), gpc_us(r->queue, khz), gpc_us(r->exec, khz),
                   gpc_us(r->total - r->queue - r->exec, khz), gpc_us(r->fence, khz));
    }
    dev_memset(w, 0, sizeof(*w));
}
