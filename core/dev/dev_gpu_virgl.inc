/* Virgl contexts share renderer-wide resource ids, but each owns its vtest
 * connection.  A device-owned anchor keeps 3D resources alive beyond the DRM
 * file/context which first attached them.  This piece is included by dev_gpu.c
 * after its resource/context helpers, and runs only on the GPU worker. */

extern int lkl_printf(const char *fmt, ...);
static u32 virgl_backing_log_left = 32;

static void
virgl_backing_stats(struct gpu_dev *g)
{
    __atomic_store_n(&gpu_st.virgl_backing_bytes, g->virgl_backing_bytes + g->virgl_inplace_bytes, __ATOMIC_RELAXED);
    __atomic_store_n(&gpu_st.virgl_backing_entries, g->virgl_backing_entries, __ATOMIC_RELAXED);
}

static void
virgl_backing_refused(struct gpu_dev *g, u32 id, const char *reason, u64 bytes, u32 nents)
{
    if (virgl_backing_log_left != 0) {
        virgl_backing_log_left--;
        lkl_printf("ps5: gpu virgl backing refuse id=%u reason=%s bytes=%llu entries=%u core_live=%llu core_entries=%u\n",
                   id, reason, (unsigned long long)bytes, nents,
                   (unsigned long long)(g->virgl_backing_bytes + g->virgl_inplace_bytes), g->virgl_backing_entries);
    }
}

static void
virgl_anchor_pause(struct gpu_dev *g)
{
    socket_watch_pause(g, &g->virgl_anchor, &g->virgl_anchor_armed, &g->virgl_anchor_watch_gen);
}

static int
virgl_anchor_arm(struct gpu_dev *g)
{
    int e = socket_watch_arm(g, &g->virgl_anchor, GPU_CK_ANCHOR, 0, &g->virgl_anchor_armed, &g->virgl_anchor_watch_gen);
    if (e != 0)
        VT_TRACE_FAIL(&g->virgl_anchor, "anchor/kqueue-arm", e);
    return e;
}

static void storage_end(struct gpu_dev *g, int uncertain, u32 err);
static void
virgl_anchor_drop(struct gpu_dev *g)
{
    u32 i;

    if (g->virgl_anchor.fd < 0)
        return;
    if (g->virgl_anchor.held) {                     /* as ctx_lose_at */
        g->anchor_lose = 1;
        g->lose_pending = 1;
        return;
    }
    GPU_CTX_LOGX(g, "ps5: gpu virgl anchor LOST wire=0x%x phase=%s err=%d live=%llu\n",
                g->virgl_anchor.trace_cmd,
                g->virgl_anchor.trace_phase != NULL ? g->virgl_anchor.trace_phase : "no-wire-error",
                g->virgl_anchor.trace_error, (unsigned long long)GST_GET(g, ctx_live));
    retire_connection_lost(g, NULL);
    /* Anchor loss disowns only VirGL tickets; Venus context-owned releases
     * still need their own sockets after this connection disappears. */
    u32 pending = 0;
    for (u32 j = 0; j < g->nscanout_releases; j++)
        if (g->scanout_releases[j].slot < GPU_CTX_TABLE)
            g->scanout_releases[pending++] = g->scanout_releases[j];
    g->nscanout_releases = pending;
    virgl_anchor_pause(g);
    sc_rb_retire(g);                                    /* the readback connection belongs to this server's generation */
    vt_close(g, &g->virgl_anchor);
    gpu_sc_zc_anchor_lost(g);                           /* the server's scanout images are gone with its connection */
    g->virgl_backing_bytes = 0;  /* the old server dropped all staging iovs */
    g->virgl_inplace_bytes = 0;
    virgl_backing_stats(g);
    for (i = 0; i < GPU_CTX_TABLE; i++)
        if (g->ctx[i].state == GC_LIVE && g->ctx[i].capset_id != GPU_CAPSET_ID)
            ctx_lose(g, &g->ctx[i], GL_RENDERER_RESET);
    for (i = 0; i < GPU_RES_MAX; i++)
        if (g->res[i].state != GR_FREE && g->res[i].kind == GRK_3D &&
            g->res[i].id == g->sc.bound) {
            struct gpu_job *j;

            for (j = g->sc.infl_head; j != NULL; j = j->snext)
                j->resp_type = VGPU_RESP_ERR_UNSPEC;
            for (j = g->sc.wait_head; j != NULL; j = j->snext)
                j->resp_type = VGPU_RESP_ERR_UNSPEC;
            for (j = g->sc.rb_head; j != NULL; j = j->snext)
                j->resp_type = VGPU_RESP_ERR_UNSPEC; /* detached GET belongs to the lost renderer, too */
            sc_res_gone(g, &g->res[i]);
        }
    if (g->stg.job != NULL)
        storage_end(g, 1, VGPU_RESP_ERR_UNSPEC);     /* a storage create in flight: whether the server mapped its pages is unknown */
}

static int
virgl_anchor_open(struct gpu_dev *g)
{
    u8 buf[GPU_VIRGL_CAPSET_MAX];
    u32 len = 0, k;
    int e;

    if (g->virgl_anchor.fd >= 0)
        return 0;
    if (g->config[12] != 3)
        return GB_EINVAL;
    if (++g->virgl_anchor_gen == 0)                 /* before the connection exists: nothing of an earlier server passes for current while this one is opened */
        g->virgl_anchor_gen++;
    {
        struct gpu_hold *hold = g->virgl_anchor.hold;       /* the caller's region starts before the connection exists */

        e = vt_connect(g, &g->virgl_anchor);
        g->virgl_anchor.hold = hold;
    }
    if (e != 0) {
        GST_ADD(g, connect_failures, 1);
        return e;
    }
    GST_ADD(g, connects, 1);
    g->virgl_anchor.up_ms = gpu_now_ms();
    e = vt_handshake(g, &g->virgl_anchor);
    if (e == 0)
        e = vt_probe_submit_status(g, &g->virgl_anchor);
    if (e == 0)
        e = vt_probe_transfer_status(g, &g->virgl_anchor);
    if (e == 0)
        e = vt_probe_retirement(g, &g->virgl_anchor);
    if (e == 0)
        e = vt_get_capset_id(g, &g->virgl_anchor, 1, buf, sizeof(buf), &len);
    if (e == 0) {
        for (k = 0; k < len && len == g->virgl_capset_len[0] && buf[k] == g->virgl_capset[0][k]; k++)
            ;
        if (k != len || len != g->virgl_capset_len[0]) {
            GST_ADD(g, capset_mismatch, 1);
            e = GB_EPROTO;
        }
    }
    if (e == 0) {
        g->virgl_runs = 0;
        e = vt_probe_runs(g, &g->virgl_anchor, &g->virgl_runs);
        if (e == 0 && !g->virgl_runs && !__atomic_load_n(&gpu_staging, __ATOMIC_RELAXED)) {
            lkl_printf("ps5: gpu virgl: the server cannot take guest RAM in place (no ATTACH_RUNS) and this target has no staging copy: virgl not available\n");
            e = GB_EPROTO;                                      /* zero-copy only: fail closed, never copy */
        }
    }
    if (e == 0) {
        g->virgl_scanout = 0;
        if (__atomic_load_n(&gpu_zc_present, __ATOMIC_RELAXED)) {
            e = vt_probe_scanout(g, &g->virgl_anchor, &g->virgl_scanout);
            if (e == 0 && !g->virgl_scanout) {
                lkl_printf("ps5: gpu virgl: the server cannot export its scanout image (no SCANOUT_EXPORT) and this target presents without readback: virgl not available\n");
                e = GB_EPROTO;
            }
        }
    }
    if (e == 0)
        e = vt_context_init_id(g, &g->virgl_anchor, 1);
    if (e == 0)
        e = virgl_anchor_arm(g);
    if (e != 0) {
        vt_close(g, &g->virgl_anchor);
        return e;
    }
    lkl_printf("ps5: gpu virgl backing: %s\n", g->virgl_runs ? "in place (server maps guest RAM, ATTACH_RUNS)" : "staged (server copies, ATTACH_BACKING + PUSH/PULL)");
    return 0;
}

int
gpu_virgl_scanout_fmt(u32 fmt)
{
    switch (fmt) {
    case VGPU_FMT_B8G8R8A8_UNORM:
    case VGPU_FMT_B8G8R8X8_UNORM:
    case VGPU_FMT_A8R8G8B8_UNORM:
    case VGPU_FMT_X8R8G8B8_UNORM:
    case VGPU_FMT_R8G8B8A8_UNORM:
    case VGPU_FMT_X8B8G8R8_UNORM:
    case VGPU_FMT_A8B8G8R8_UNORM:
    case VGPU_FMT_R8G8B8X8_UNORM:
        return 1;
    default:
        return 0;
    }
}


/* The vtest TRANSFER_PUT has no reply: the bytes are on this context's connection and the guest is answered while that connection's server thread may not have run them yet.  A resource that another context
 * also imports can be read next through THAT context's connection, served by a different server thread: it would overtake the PUT and return the old pixels (cross-connection order is not the guest's arrival order
 * any more: test_virgl_dual, load 15).  Before the guest is answered the connection is asked a question that has a reply (vt_ping): its server thread answers it only after it ran the PUT.  A resource of one context
 * (the common case) costs nothing.  The connection is paused by the caller (as for the layout query). */
static int
virgl_put_barrier(struct gpu_dev *g, struct gpu_ctx *c, const struct gpu_res *r)
{
    u32 slot, me = ctx_slot(g, c);

    for (slot = 0; slot < GPU_CTX_TABLE; slot++)
        if (slot != me && g->ctx[slot].state == GC_LIVE && res_has_import(r, slot))
            return vt_ping(g, &c->c);
    return 0;
}

/* Dumb 2D GEM objects are CPU-backed, but with virgl enabled QEMU also
 * creates a renderer texture for every such id.  Make that texture lazily
 * on the device anchor: a resource created before a server answers is still
 * usable, and a new server may mirror it after the old one disappears. */
int
gpu_virgl_mirror_create(struct gpu_dev *g, struct gpu_res *r)
{
    struct vgpu_res_create_3d cmd;
    struct vgpu_rect full;
    u32 status = 0;
    int e;

    if (g->config[12] != 3 || r->kind != GRK_2D ||
        !gpu_virgl_scanout_fmt(r->fmt) ||
        (u64)r->w * r->h * 4 > GPU_VIRGL_RESOURCE_MAX)
        return GB_EINVAL;
    if (g->virgl_anchor.fd >= 0 && r->ctx_gen == g->virgl_anchor_gen) {
        if (!r->mirror_stale)
            return 0;
        r->mirror_stale = 0;                        /* transfers went by while nothing had the texture attached */
        full.x = full.y = 0;
        full.w = r->w;
        full.h = r->h;
        return r->nents != 0 ? gpu_virgl_mirror_upload(g, r, &full) : 0;
    }
    e = virgl_anchor_open(g);
    if (e != 0)
        return e;
    dev_memset(&cmd, 0, sizeof(cmd));
    cmd.resource_id = r->id;
    cmd.target = 2;                              /* PIPE_TEXTURE_2D */
    cmd.format = r->fmt;
    cmd.bind = 0x14000au;                        /* RENDER_TARGET | SAMPLER_VIEW | SCANOUT | SHARED */
    cmd.width = r->w;
    cmd.height = r->h;
    cmd.depth = cmd.array_size = 1;
    cmd.flags = 0;                               /* VRend GET preserves uploaded top-down rows; GL draws agree only without Y_0_TOP */
    virgl_anchor_pause(g);
    e = vt_virgl_create(g, &g->virgl_anchor, &cmd, &status);
    if (e == 0)
        e = virgl_anchor_arm(g);
    if (e != 0) {
        virgl_anchor_drop(g);
        return e;
    }
    GPU_RT('M', 0, r->id, status);
    if (status != 0)
        return (int)status;
    r->ctx_gen = g->virgl_anchor_gen;
    r->vseq = ++g->virgl_vseq;
    r->flags = cmd.flags;
    r->mirror_stale = 0;
    if (r->nents != 0 && r->backing_bytes >= (u64)r->w * r->h * 4) {
        full.x = full.y = 0;
        full.w = r->w;
        full.h = r->h;
        return gpu_virgl_mirror_upload(g, r, &full);
    }
    return 0;
}

/* Neither guest pointers nor descriptors leave LKL: copy at most 1 MiB of
 * checked backing into a reusable core buffer, then PUT the exact bytes to
 * the renderer.  A large 2D resource is split on whole rows. */
int
gpu_virgl_mirror_upload(struct gpu_dev *g, struct gpu_res *r,
                        const struct vgpu_rect *rect)
{
    struct vgpu_xfer_3d cmd;
    u32 stride, rows, y, row;
    int e = 0;

    if (r->kind != GRK_2D || g->virgl_anchor.fd < 0 ||
        r->ctx_gen != g->virgl_anchor_gen || r->nents == 0 ||
        rect->w == 0 || rect->h == 0 || rect->x > r->w ||
        rect->w > r->w - rect->x || rect->y > r->h ||
        rect->h > r->h - rect->y)
        return GB_EINVAL;
    stride = rect->w * 4u;                       /* r->w <= 8192 */
    rows = (1u << 20) / stride;
    if (rows > rect->h)
        rows = rect->h;
    for (y = 0; y < rect->h; y += rows) {
        u32 nrows = rect->h - y < rows ? rect->h - y : rows;

        gpu_xfer_lock(g, g->virgl_anchor.hold);     /* released once the rows are in the socket */
        if (g->sc.upload_tmp_bytes < nrows * stride) {
            u8 *tmp = dev_alloc(rows * stride);

            if (tmp == NULL) {
                e = GB_ENOMEM;
                break;
            }
            dev_free(g->sc.upload_tmp);
            g->sc.upload_tmp = tmp;
            g->sc.upload_tmp_bytes = rows * stride;
        }
        for (row = 0; row < nrows && e == 0; row++) {
            u64 off = ((u64)(rect->y + y + row) * r->w + rect->x) * 4;

            e = sc_backing_copy(r, off, g->sc.upload_tmp + row * stride,
                                stride, 0);
        }
        if (e != 0)
            break;
        dev_memset(&cmd, 0, sizeof(cmd));
        cmd.box.x = rect->x;
        cmd.box.y = rect->y + y;
        cmd.box.w = rect->w;
        cmd.box.h = nrows;
        cmd.box.d = 1;
        cmd.stride = stride;
        virgl_anchor_pause(g);
        e = vt_virgl_xfer(g, &g->virgl_anchor, &cmd, r->id,
                          g->sc.upload_tmp, nrows * stride, 0);
        if (e == 0)
            e = virgl_anchor_arm(g);
        if (e != 0) {
            virgl_anchor_drop(g);
            break;
        }
    }
    gpu_xfer_unlock(g, g->virgl_anchor.hold);
    return e;
}

static void
virgl_free_res(struct gpu_dev *g, struct gpu_res *r)
{
    if (g->virgl_anchor.fd >= 0 && r->ctx_gen == g->virgl_anchor_gen) {
        if (r->inplace)
            g->virgl_inplace_bytes -= r->backing_bytes;
        else
            g->virgl_backing_bytes -= r->backing_bytes;
    }
    g->virgl_backing_entries -= r->nents;
    virgl_backing_stats(g);
    sc_res_gone(g, r);
    dev_free(r->ents);
    gpu_guest_drop(r, 0);                       /* not proved (retire_finish proves first): its storage pages stay in the record */
    gpu_res_put(g, r);
    dev_memset(r, 0, sizeof(*r));
    r->fd = -1;
}

static void
virgl_forget_backing(struct gpu_dev *g, struct gpu_res *r)
{
    if (r->kind == GRK_3D) {
        if (g->virgl_anchor.fd >= 0 && r->ctx_gen == g->virgl_anchor_gen) {
            if (r->inplace)
                g->virgl_inplace_bytes -= r->backing_bytes;
            else
                g->virgl_backing_bytes -= r->backing_bytes;
        }
        g->virgl_backing_entries -= r->nents;
        virgl_backing_stats(g);
    }
    dev_free(r->ents);
    r->ents = NULL;
    r->nents = 0;
    r->backing_bytes = 0;
    r->inplace = 0;
}

static void
retire_replay_anchor(struct gpu_dev *g)
{
    struct gpu_job *h = g->anchor_head, *t = g->anchor_tail;

    g->anchor_head = g->anchor_tail = NULL;
    if (h != NULL)
        replay_jobs(g, h, t);
}

static void
retire_resume(struct gpu_dev *g)
{
    if (g->retire_head != NULL)
        g->retire_due = 1;
}

static void
retire_wake_before(struct gpu_dev *g, u64 when)
{
    if (g->retire_due == 0 || when < g->retire_due)
        g->retire_due = when;
}

/* Retire stage timers (gpu worker thread only).  One window (GPU_RETIRE_STAT_WINDOW_MS) of completed retirements per kind: total = queued -> answered, lane = queued -> first proof
 * frame sent (waiting for the connection's one proof lane), proof = first frame -> proof complete (round trips, PENDING polls), plus how many frames / PENDING replies it took; and the
 * time the jobs that had to park behind a retirement waited, by victim command and by the kind of retirement they parked behind (anchor-wire: the anchor's busy wire).
 * Printed as `ps5: gpu retire-phase` / `retire-park`. */
#define GPU_RETIRE_STAT_WINDOW_MS 15000u
struct retire_kstat { u64 n, total, total_max, lane, lane_max, proof, proof_max, sends, pends; };
struct retire_pstat { u64 n, sum, max; };
static struct retire_kstat retire_kwin[VT_RET_DUMB + 1];
static struct retire_pstat retire_pwin[3][VT_RET_DUMB + 1];
static u64 retire_stat_ms;

static const char *const retire_kind_name[VT_RET_DUMB + 1] = {"anchor-wire", "ref", "backing", "owner", "close", "dumb"};

static void
retire_stat_done(const struct gpu_job *j, u64 now)
{
    struct retire_kstat *k;
    u64 total, lane, proof;

    if (j->ret_orphan || j->ret_kind == 0 || j->ret_kind > VT_RET_DUMB)
        return;
    k = &retire_kwin[j->ret_kind];
    total = now - j->ret_since;
    lane = (j->ret_lane_ms != 0 ? j->ret_lane_ms : now) - j->ret_since;
    proof = j->ret_lane_ms != 0 ? now - j->ret_lane_ms : 0;
    k->n++;
    k->total += total;
    k->lane += lane;
    k->proof += proof;
    k->sends += j->ret_sends;
    k->pends += j->ret_pends;
    if (total > k->total_max)
        k->total_max = total;
    if (lane > k->lane_max)
        k->lane_max = lane;
    if (proof > k->proof_max)
        k->proof_max = proof;
}

/* A job that was parked behind a retirement has just been let through. */
static void
retire_unpark(struct gpu_job *j)
{
    struct retire_pstat *p;
    u64 w;

    if (j->park_ms == 0)
        return;
    w = gpu_now_ms() - j->park_ms;
    p = &retire_pwin[j->hdr.type == VGPU_CMD_SUBMIT_3D ? 0 : (j->hdr.type == VGPU_CMD_CTX_ATTACH_RESOURCE || j->hdr.type == VGPU_CMD_CTX_DETACH_RESOURCE) ? 1 : 2]
                    [j->park_kind <= VT_RET_DUMB ? j->park_kind : 0];
    p->n++;
    p->sum += w;
    if (w > p->max)
        p->max = w;
    j->park_ms = 0;
}

static void
retire_stat_window(void)
{
    static const char *const victim[3] = {"submit3d", "attach/detach", "other"};
    u64 now = gpu_now_ms(), since = __atomic_load_n(&retire_stat_ms, __ATOMIC_RELAXED);
    u32 i, v;

    if (since == 0) {
        __atomic_store_n(&retire_stat_ms, now, __ATOMIC_RELAXED);
        return;
    }
    if (now - since < GPU_RETIRE_STAT_WINDOW_MS)
        return;
    for (i = 0; i <= VT_RET_DUMB; i++) {
        const struct retire_kstat *k = &retire_kwin[i];

        if (k->n != 0)                                  /* lkl_printf keeps 199 characters: avg/max in ms */
            lkl_printf("ps5: gpu retire kind=%s n=%llu total=%llu/%llu lane=%llu/%llu proof=%llu/%llu sends=%llu pending=%llu\n",
                       retire_kind_name[i], (unsigned long long)k->n,
                       (unsigned long long)(k->total / k->n), (unsigned long long)k->total_max,
                       (unsigned long long)(k->lane / k->n), (unsigned long long)k->lane_max,
                       (unsigned long long)(k->proof / k->n), (unsigned long long)k->proof_max,
                       (unsigned long long)k->sends, (unsigned long long)k->pends);
        for (v = 0; v < 3; v++) {
            const struct retire_pstat *p = &retire_pwin[v][i];

            if (p->n != 0)
                lkl_printf("ps5: gpu retire-park victim=%s behind=%s n=%llu wait=%llu/%llu\n", victim[v], retire_kind_name[i],
                           (unsigned long long)p->n, (unsigned long long)(p->sum / p->n), (unsigned long long)p->max);
        }
    }
    dev_memset(retire_kwin, 0, sizeof(retire_kwin));
    dev_memset(retire_pwin, 0, sizeof(retire_pwin));
    __atomic_store_n(&retire_stat_ms, now, __ATOMIC_RELAXED);
}

#if LKL_CORE_TEST
/* Host tests read the current window: field 0 n, 1 total max, 2 lane max, 3 proof max, 4 sends, 5 PENDING replies, 6 lane sum, 7 proof sum. */
u64
gpu_retire_stat(u32 kind, u32 field)
{
    const struct retire_kstat *k = &retire_kwin[kind <= VT_RET_DUMB ? kind : 0];
    const u64 v[8] = {k->n, k->total_max, k->lane_max, k->proof_max, k->sends, k->pends, k->lane, k->proof};

    return field < 8 ? v[field] : 0;
}

/* Parked-job counters: victim 0 SUBMIT_3D, 1 attach/detach, 2 other; field 0 n, 1 max wait ms. */
u64
gpu_retire_park_stat(u32 victim, u32 kind, u32 field)
{
    const struct retire_pstat *p = &retire_pwin[victim < 3 ? victim : 2][kind <= VT_RET_DUMB ? kind : 0];

    return field == 0 ? p->n : p->max;
}

void
gpu_retire_stat_reset(void)
{
    dev_memset(retire_kwin, 0, sizeof(retire_kwin));
    dev_memset(retire_pwin, 0, sizeof(retire_pwin));
    __atomic_store_n(&retire_stat_ms, gpu_now_ms(), __ATOMIC_RELAXED);
}
#endif

static void
retire_hold(struct gpu_job *j, const char *why)
{
    if (!j->ret_failed && !j->ret_orphan) {
        GSS_ADD(retire_held_total, 1);
        lkl_printf("ps5: gpu retirement held kind=%u ctx=%u resource=%u: %s; no guest used entry (held_total=%llu, at most %u stay unanswered)\n",
                   j->ret_kind, j->hdr.ctx_id, j->ret_res != NULL ? j->ret_res->id : 0, why,
                   (unsigned long long)GSS_GET(retire_held_total), GPU_RETIRE_HELD_MAX);
    }
    j->ret_failed = 1;
}

#define RETIRE_HOLD(j, code, why) do { \
    GPU_PF_DO(if (!(j)->ret_failed) GPU_PF_POINT(GPU_RETIRE_HELD, (j)->pf_id, \
        gpu_pf_pair((j)->ret_kind, (code)), (j)->ret_res != NULL ? (j)->ret_res->id : 0)); \
    retire_hold((j), (why)); \
} while (0)

/* A context whose vrend context is dead (SUBMIT_CMD2 EINVAL four times in a row: vrend latches in_error for good) and that has no stream still in flight.  The core refuses every later submit of it
 * (do_submit), vrend refuses all of its commands, and its gpud connection refuses every retirement proof (a fence cannot be issued on an errored context), so nothing it imported can be
 * proved released by asking it, and nothing it holds can be reached through a guest command again. */
static int
retire_ctx_quiet(struct gpu_ctx *c)
{
    return c->vs.job == NULL && c->attach_job == NULL && !vt_busy(&c->c);
}

static void retire_release_parked(struct gpu_dev *g, struct gpu_job *j);

/* What j waits for on the anchor can be proved without it: LOST, by id, on the server-global connection.  Not a scanout alias: nothing says the display is done with it. */
static int
retire_lost_ok(const struct gpu_dev *g, const struct gpu_job *j)
{
    const struct gpu_res *r = j->ret_res;

    return g->retire_lost && r != NULL && r->kind != GRK_BLOB && !r->virgl_blob && r->alias_gen == 0;
}

static int retire_snapshot_job(const struct gpu_job *q);
static void rlist_io(struct gpu_dev *g, struct gpu_ctx *c, int e);

/* The context's connection is gone, and with it every proof its list waited for (as with its lane below). */
static void
rlist_lost(struct gpu_dev *g, struct gpu_ctx *c)
{
    struct gpu_retire_list **at = c != NULL ? &c->rlist : &g->anchor_rlist, *d = *at;

    if (d == NULL)
        return;
    *at = NULL;
    if (c != NULL)
        g->retire_list_ctx[ctx_slot(g, c) / 64u] &= ~(1ull << (ctx_slot(g, c) % 64u));
    for (u32 i = 0; i < d->n; i++) {
        struct gpu_job *j = d->e[i].job;

        --j->ret_ops;
        if (c != NULL ? j->ret_kind == VT_RET_REF : !retire_lost_ok(g, j))
            RETIRE_HOLD(j, 1, "renderer stream lost");
        if (j->ret_guest && c != NULL)
            retire_release_parked(g, j);
    }
    if (d->n != 0)
        retire_resume(g);
    dev_free(d);
}

static void
retire_connection_lost(struct gpu_dev *g, struct gpu_ctx *c)
{
    struct gpu_retire_lane *lane = c != NULL ? &c->retire : &g->anchor_retire;
    struct gpu_job *j = lane->job;

    rlist_lost(g, c);
    if (j != NULL) {
        lane->job = NULL;
        --j->ret_ops;
        /* A lost importer is NOT an unmap or a ref-drop proof. Only the
         * last-owner result can now certify all the refs really went. */
        if ((lane->kind != VT_RET_REF || j->ret_kind == VT_RET_REF) && (c != NULL || !retire_lost_ok(g, j)))
            RETIRE_HOLD(j, 1, "renderer stream lost");
        if (j->ret_guest && c != NULL)
            retire_release_parked(g, j);
        retire_resume(g);
    }
    if (c == NULL)
        retire_replay_anchor(g);
}

static void
retire_start_job(struct gpu_dev *g, struct gpu_job *j, struct gpu_res *r,
                 struct gpu_ctx *c, u32 kind)
{
    if (g->retire_tail == NULL)
        g->retire_tail = &g->retire_head;

    j->ret_kind = kind;
    GPU_PF_WAIT(j, GPF_WAIT_RETIRE_PROOF, r != NULL ? r->id : 0);
    j->ret_res = r;
    j->ret_slot = c != NULL ? ctx_slot(g, c) : GPU_CTX_TABLE;
    j->ret_gen = c != NULL ? c->gen : g->virgl_anchor_gen;
    j->ret_deadline = ~(u64)0;
    j->ret_since = j->ret_logged = gpu_now_ms();
    *g->retire_tail = j;
    g->retire_tail = &j->ret_next;
    if (r != NULL) {
        r->retiring = j;                         /* before releasing any presenter tickets */
        if (kind != VT_RET_REF)
            sc_res_gone(g, r);
        if (r->virgl_blob && kind == VT_RET_OWNER)
            res_unmap(g, r);                     /* revoke the Linux projection before the server's object goes */
    }
    retire_resume(g);
}

static int
retire_unref(struct gpu_dev *g, struct gpu_job *j, struct gpu_res *r)
{
    if (r->kind == GRK_3D && r->gents != NULL) {
        guest_proof_start(g, j, r);                  /* storage in guest pages: answered now, proved by OWNER on the anchor, reported through LKL_PROOFS */
        return 1;
    }
    if (r->kind == GRK_3D || r->virgl_blob ||
        (r->kind == GRK_2D && (r->ctx_gen != 0 || r->alias_gen != 0))) {
        retire_start_job(g, j, r, NULL, VT_RET_OWNER);
        return 1;
    }
    return 0;
}

/* A context's detach of a 3D resource.  The guest is answered at once: nothing it does next depends on the detach, and a wait for that context's GPU work would hold a control-queue slot (a
 * program that closes many textures while the GPU is busy filled the queue, and KWin waited for a slot).  The import bit stays until the proof, so a later UNREF still waits for it. */
static void
retire_detach(struct gpu_dev *g, struct gpu_job *j, struct gpu_res *r, struct gpu_ctx *c)
{
    struct gpu_job *o;

    for (o = r->retiring != NULL ? g->retire_head : NULL; o != NULL; o = o->ret_next)
        if (o->ret_answered && o->ret_res == r && o->ret_slot == ctx_slot(g, c) && o->ret_gen == c->gen)
            break;                               /* already on its way */
    if (o == NULL) {
        o = dev_alloc(sizeof(*o));
        if (o == NULL) {
            retire_start_job(g, j, r, c, VT_RET_REF);
            return;
        }
        dev_memset(o, 0, sizeof(*o));
        dev_memcpy(&o->hdr, &j->hdr, sizeof(o->hdr));
        o->order = j->order;
        o->ret_answered = 1;
        retire_start_job(g, o, r, c, VT_RET_REF);
    }
    job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
}

/* A detach's proof ends: r follows the newest other retirement that still names it (several contexts may be detaching it, and it may be on its way out). */
static void
retire_ref_ended(struct gpu_dev *g, struct gpu_job *j)
{
    struct gpu_res *r = j->ret_res;

    if (r == NULL || r->retiring != j)
        return;
    r->retiring = NULL;
    for (struct gpu_job *q = g->retire_head; q != NULL; q = q->ret_next)
        if (q != j && q->ret_res == r)
            r->retiring = q;
}

/* The server proved a 2D resource's scanout window gone: its pages leave the record. */
static void
virgl_alias_proved(struct gpu_res *r)
{
    if (r->alias_bytes != 0)
        gpu_guest_record(r->ents, r->nents, r->alias_bytes, 0);
    r->alias_bytes = 0;
}

/* The final owner's release is proved on the anchor. */
static void
retire_owner_gone(struct gpu_job *j)
{
    if (j->ret_res != NULL) {
        j->ret_res->alias_gen = 0;
        virgl_alias_proved(j->ret_res);
    }
    if (j->ret_guest)
        j->ret_dropped = 1;                          /* a texture on guest pages: PAGES comes next, on the server-global connection */
    else
        j->ret_done = 1;
}

/* An importer's reference is gone. */
static void
retire_import_gone(struct gpu_dev *g, struct gpu_ctx *c, struct gpu_job *j)
{
    struct gpu_res *r = j->ret_res;

    GPU_RT('D', c->id, r->id, 0);
    res_clear_import(r, ctx_slot(g, c));
    if (r->kind == GRK_BLOB)
        GST_SUB(g, imports_live, 1);
    j->ret_done = j->ret_kind == VT_RET_REF;
}

static void
retire_io(struct gpu_dev *g, struct gpu_ctx *c, int e)
{
    struct vt_conn *vc = c != NULL ? &c->c : &g->virgl_anchor;
    struct gpu_retire_lane *lane = c != NULL ? &c->retire : &g->anchor_retire;
    struct gpu_job *j = lane->job;
    u32 status;

    GPU_TEST_HOOK(GTH_RETIRE_IO);

    if (vt_fixed_retire_list(vc)) {
        rlist_io(g, c, e);
        return;
    }
    if (e == 0)
        e = vt_fixed_step(g, vc, 0, &status);
    if (e == 0) {
        struct gpu_res *r = j->ret_res;

        if (c != NULL)
            vs_pending_clear(g, c);                      /* the frame is answered: jobs of the context are no longer deferred behind it */
        else
            vc->fixed.len = 0;
        if (status == VT_PROOF_PENDING) {
            u32 shift = lane->pending_replies < 3 ? lane->pending_replies++ : 3;

            ++j->ret_pends;
            lane->retry = gpu_now_ms() + (1u << shift); /* fast normal completions, bounded poll under contention */
        } else {
            if (status == VT_PROOF_REFUSED && c != NULL && c->renderer_error && lane->kind == VT_RET_REF && j->ret_kind == VT_RET_OWNER) {
                /* A dead vrend context (it went into error after this proof was sent) refuses by design: its ref is not dropped, and the next advance pins the resource on it instead of holding the guest's UNREF. */
            } else if (status == VT_PROOF_REFUSED) {
                if (j->ret_guest && c == NULL)
                    j->ret_refused = 1;          /* guest-page storage the server cannot prove unmapped: never reused */
                RETIRE_HOLD(j, 2, "renderer refused proof");
            } else if (lane->kind == VT_RET_REF || (lane->kind == VT_RET_OWNER && r != NULL && r->kind == GRK_BLOB && r->gents != NULL)) {
                retire_import_gone(g, c, j);         /* (a virgl importer of guest pages proves it with OWNER: its GL work finished, the alias dropped) */
            } else if (lane->kind == VT_RET_DUMB) {
                r->alias_gen = 0;
                virgl_alias_proved(r);
                j->ret_done = j->ret_kind == VT_RET_DUMB;
            } else {
                retire_owner_gone(j);                /* (also BACKING and CLOSE, which have no guest pages to wait for) */
            }
            lane->job = NULL;
            --j->ret_ops;
            if (j->ret_guest && c != NULL)
                retire_release_parked(g, j);         /* the importer's jobs waited for its own proof, not for the pages': those can stay mapped as long as another program holds the memory */
        }
    }
    if (e == 0 || e == GB_EAGAIN)
        e = c != NULL ? watch_arm(g, c) : virgl_anchor_arm(g);
    if (e != 0) {
        VT_TRACE_FAIL(vc, "event/retirement-proof", e);
        GPU_IO_ERR(g);
        if (c != NULL)
            vs_pending_clear(g, c);
        if (c != NULL)
            ctx_lose(g, c, GL_RETIRE_PROOF);
        else
            virgl_anchor_drop(g);
    } else if (!vt_busy(vc)) {
        if (c != NULL && lane->kind != VT_RET_CLOSE)         /* the wire is free again, also between two polls of a pending proof: the deferred jobs of the context run */
            ctx_reply_resumed(g, c);
        else if (c != NULL)
            ctx_replay_all(g, c);                            /* nothing but the proof may go out on a closing context's wire, but jobs of others wait in its queue for this poll: left there, their contexts' later jobs pass them */
        if (c == NULL)
            retire_replay_anchor(g);
        retire_resume(g);
    }
}

/* The proofs of plain 3D resources go out as lists (the server permitting), the REFs on each context's stream and the OWNERs on the anchor (c NULL): a program that closes many textures at once waits for its
 * GPU work once, not once for each.  A proof that stays pending keeps one entry; the others are answered, leave the list and make room.  The frame takes the wire like a RESOURCE_RETIRE frame does, for one
 * round trip that waits for nothing. */

/* j's proof on c joins the list, unless it is on it.  0: no memory, ask for it by itself. */
static int
rlist_add(struct gpu_dev *g, struct gpu_job *j, struct gpu_ctx *c, u32 id, u64 now)
{
    struct gpu_retire_list **at = c != NULL ? &c->rlist : &g->anchor_rlist, *d = *at;
    const int own = c == NULL || j->ret_kind == VT_RET_REF;      /* the job's own proof, on the one connection that can give it */

    if (d == NULL) {
        d = dev_alloc(sizeof(*d));
        if (d == NULL)
            return 0;
        dev_memset(d, 0, sizeof(*d));
        *at = d;
    }
    if (own && j->ret_after == 0) {
        j->ret_after = d->frame + 1u;
        d->polled = 0;                              /* that frame goes out now, also when it has no room for j: it marks the stream's position */
    }
    if (d->n == VT_RETIRE_LIST_MAX)
        return 1;                                   /* on it already, or the next tick finds room */
    for (u32 i = 0; j->ret_ops != 0 && i < d->n; i++)
        if (d->e[i].job == j)
            return 1;
    d->e[d->n].job = j;
    d->e[d->n].id = id;
    d->e[d->n].number = ++d->number;
    d->e[d->n].after = own ? j->ret_after : d->frame + 1u;
    ++d->n;
    ++j->ret_ops;
    if (j->ret_lane_ms == 0)
        j->ret_lane_ms = now;
    if (c != NULL)
        g->retire_list_ctx[ctx_slot(g, c) / 64u] |= 1ull << (ctx_slot(g, c) % 64u);
    return 1;
}

static void
rlist_send(struct gpu_dev *g, struct gpu_ctx *c, u64 now, u32 *budget)
{
    struct gpu_retire_list *d = c != NULL ? c->rlist : g->anchor_rlist;
    struct vt_conn *vc = c != NULL ? &c->c : &g->virgl_anchor;
    int e;

    if (d == NULL || d->n == 0 || vt_busy(vc) || (c != NULL && (c->nunref != 0 || (c->retire.job != NULL && c->retire.kind == VT_RET_CLOSE))))
        return;                                     /* the wire's next idle moment asks again (retire_poke, retire_resume) */
    if (d->n == d->polled && now < d->retry) {
        retire_wake_before(g, d->retry);
        return;
    }
    if (*budget == 0) {
        retire_wake_before(g, now + 1u);
        return;
    }
    --*budget;
    ++d->frame;
    d->sent = d->n;
    for (u32 i = 0; i < d->n; i++)
        ++d->e[i].job->ret_sends;
    if (c != NULL)
        watch_pause(g, c);
    else
        virgl_anchor_pause(g);
    GPU_TEST_HOOK(GTH_RETIRE_SEND);
    e = vt_retire_list_start(g, vc, c != NULL ? VT_RET_REF : VT_RET_OWNER, d);
    if (e == 0 && c != NULL && vt_fixed_active(vc))
        vs_pending_set(g, c);
    rlist_io(g, c, e);
}

/* The lists of all connections, after the walk that filled them. */
static void
rlist_send_all(struct gpu_dev *g, u64 now)
{
    u32 budget = 8;

    for (u32 word = 0; word < GPU_CTX_TABLE / 64u; word++)
        for (u64 bits = g->retire_list_ctx[word]; bits != 0; bits &= bits - 1)
            rlist_send(g, &g->ctx[word * 64u + (u32)__builtin_ctzll(bits)], now, &budget);
    budget = 1;
    rlist_send(g, NULL, now, &budget);
}

static void
rlist_io(struct gpu_dev *g, struct gpu_ctx *c, int e)
{
    struct vt_conn *vc = c != NULL ? &c->c : &g->virgl_anchor;
    u32 status;

    if (e == 0)
        e = vt_fixed_step(g, vc, 0, &status);
    if (e == 0) {
        struct gpu_retire_list *d = c != NULL ? c->rlist : g->anchor_rlist;
        const u32 *r = vc->fixed.rx;
        const u64 done = r[4] | (u64)r[5] << 32, refused = r[6] | (u64)r[7] << 32;
        struct gpu_job *answered[VT_RETIRE_LIST_MAX];
        u64 bad = 0;
        u32 nanswered = 0, keep = 0, polled = 0;

        if (c != NULL)
            vs_pending_clear(g, c);
        else
            vc->fixed.len = 0;
        for (u32 i = 0; i < d->n; i++) {
            struct gpu_job *j = d->e[i].job;

            if (i < d->sent && ((done | refused) >> i & 1u) != 0) {
                bad |= (refused >> i & 1u) << nanswered;
                answered[nanswered++] = j;
                continue;
            }
            if (i < d->sent) {
                ++j->ret_pends;
                ++polled;
            }
            d->e[keep++] = d->e[i];
        }
        d->n = keep;
        d->sent = 0;
        d->polled = polled;
        if (nanswered != 0)
            d->pending_replies = 0;
        d->retry = gpu_now_ms() + (1u << d->pending_replies);
        if (d->pending_replies < 3)
            ++d->pending_replies;
        if (keep == 0 && c != NULL)
            g->retire_list_ctx[ctx_slot(g, c) / 64u] &= ~(1ull << (ctx_slot(g, c) % 64u));
        /* A context's detach and the final release of the same texture can both be on the list: the reference goes once, and the other entry is refused.  So the proofs count first, and a refusal of a
         * reference that is gone is none. */
        for (u32 i = 0; i < nanswered; i++) {
            if ((bad >> i & 1u) != 0)
                continue;
            if (c != NULL)
                retire_import_gone(g, c, answered[i]);
            else
                retire_owner_gone(answered[i]);
        }
        for (u32 i = 0; i < nanswered; i++) {
            struct gpu_job *j = answered[i];

            --j->ret_ops;
            if ((bad >> i & 1u) != 0 && c != NULL && !res_has_import(j->ret_res, ctx_slot(g, c))) {
                j->ret_done = j->ret_kind == VT_RET_REF;
            } else if ((bad >> i & 1u) != 0) {
                if (c == NULL && j->ret_guest)
                    j->ret_refused = 1;              /* as in retire_io */
                if (c == NULL || !c->renderer_error || j->ret_kind != VT_RET_OWNER)      /* a dead vrend context refuses by design: the next advance pins the resource on it (retire_io) */
                    RETIRE_HOLD(j, 2, "renderer refused proof");
            }
            if (j->ret_guest && c != NULL)
                retire_release_parked(g, j);
        }
    }
    if (e == 0 || e == GB_EAGAIN)
        e = c != NULL ? watch_arm(g, c) : virgl_anchor_arm(g);
    if (e != 0) {
        VT_TRACE_FAIL(vc, "event/retirement-list", e);
        GPU_IO_ERR(g);
        if (c != NULL) {
            vs_pending_clear(g, c);
            ctx_lose(g, c, GL_RETIRE_PROOF);
        } else {
            virgl_anchor_drop(g);
        }
    } else if (!vt_busy(vc)) {                      /* the wire is free again: the jobs that wait for it run */
        if (c != NULL)
            ctx_reply_resumed(g, c);
        else
            retire_replay_anchor(g);
        retire_resume(g);
    }
}

static void
retire_send(struct gpu_dev *g, struct gpu_job *j, struct gpu_ctx *c,
            u32 kind, u32 id, u64 now, u32 *budget)
{
    struct vt_conn *vc = c != NULL ? &c->c : &g->virgl_anchor;
    struct gpu_retire_lane *lane = c != NULL ? &c->retire : &g->anchor_retire;
    int e;

    if (g->retire_lists && kind == (c != NULL ? VT_RET_REF : VT_RET_OWNER) && lane->job != j && retire_snapshot_job(j) && rlist_add(g, j, c, id, now))
        return;
    if (*budget == 0 || vt_busy(vc) || (c != NULL && c->nunref != 0) || (lane->job != NULL && lane->job != j))
        return;                                     /* a posted UNREF goes out before a proof that depends on it */
    if (lane->job != NULL && now < lane->retry) {
        retire_wake_before(g, lane->retry);
        return;
    }
    if (lane->job == NULL) {
        lane->job = j;
        ++j->ret_ops;
        lane->nonce = ++g->retire_nonce;
        lane->kind = kind;
        lane->id = id;
        lane->pending_replies = 0;
    }
    if (j->ret_lane_ms == 0)
        j->ret_lane_ms = now;
    ++j->ret_sends;
    --*budget;
    if (c != NULL)
        watch_pause(g, c);
    else
        virgl_anchor_pause(g);
    GPU_PF_DO(vc->pf_job = j->pf_id);
    GPU_TEST_HOOK(GTH_RETIRE_SEND);
    e = vt_retire_start(g, vc, lane->kind, lane->id, lane->nonce, j->ret_deadline);
    GPU_PF_DO(vc->pf_job = 0);
    if (e == 0 && c != NULL && vt_fixed_active(vc))
        vs_pending_set(g, c);                            /* a frame in flight on a context's wire: its other jobs wait in the context's queue, like behind a pending submit status */
    retire_io(g, c, e);
}

/* The wire of a context became idle with a proof still pending: send the next poll now when it is due, so a context that keeps submitting cannot keep the wire from its proof. */
static void
retire_poke(struct gpu_dev *g, struct gpu_ctx *c)
{
    struct gpu_retire_lane *lane = &c->retire;
    u32 budget = 1;

    if (c->state != GC_LIVE || vt_busy(&c->c))
        return;
    if (lane->job != NULL && lane->kind != VT_RET_CLOSE)
        retire_send(g, lane->job, c, lane->kind, lane->id, gpu_now_ms(), &budget);
    if (budget != 0)
        rlist_send(g, c, gpu_now_ms(), &budget);
}

static void
retire_finish(struct gpu_dev *g, struct gpu_job *j)
{
    struct gpu_res *r = j->ret_res;
    u32 rid = r != NULL ? r->id : 0;

    retire_stat_done(j, gpu_now_ms());
    if (j->ret_kind == VT_RET_OWNER) {
        int blob = r->virgl_blob;
        GPU_RT(r->kind == GRK_2D ? 'u' : 'U', 0, r->id, 0);

        gpu_guest_drop(r, 1);                    /* proved: the guest gets its storage pages back (with this answer, or through LKL_PROOFS) */
        if (blob) {
            u32 remaining = 0;

            /* No libgcc in the core; only untracked/closed imports remain. */
            for (u32 i = 0; i < GPU_CTX_TABLE / 64u; i++)
                for (u64 bits = r->imports[i]; bits != 0; bits &= bits - 1)
                    remaining++;
            GST_SUB(g, imports_live, remaining);
            GST_ADD(g, blobs_unref, 1);
        } else if (r->kind == GRK_BLOB) {
            GST_ADD(g, blobs_unref, 1);
        }
        res_free(g, r);
    } else if (j->ret_kind == VT_RET_BACKING || j->ret_kind == VT_RET_DUMB) {
        virgl_forget_backing(g, r);
        r->retiring = NULL;
    } else if (j->ret_kind == VT_RET_CLOSE) {
        for (u32 i = 0; i < GPU_RES_MAX; i++) {
            struct gpu_res *owned = &g->res[i];

            if (owned->state != GR_FREE && owned->virgl_blob &&
                owned->ctx_slot == j->ret_slot && owned->ctx_gen == j->ret_gen)
                owned->owner_closed = 1;
        }
        ctx_fences_done(g, &g->ctx[j->ret_slot]);
        ctx_free(g, &g->ctx[j->ret_slot]);
        GST_ADD(g, ctx_destroyed, 1);
    } else {
        retire_ref_ended(g, j);
    }
    if (j->ret_head != NULL)
        replay_jobs(g, j->ret_head, j->ret_tail);
    if (j->ret_answered) {
        dev_free(j);
        return;
    }
    if (j->ret_guest) {                           /* the guest's UNREF was answered at once: its pages come back through LKL_PROOFS */
        guest_proof_push(g, rid);
        dev_free(j);
        return;
    }
    if (j->ret_orphan) {                          /* the guest was answered long ago: only the host object was left, and it is gone now */
        __atomic_sub_fetch(&gpu_ss.retire_orphans, 1, __ATOMIC_RELAXED);
        lkl_printf("ps5: gpu orphan released resource=%u after %llu ms (orphans=%llu)\n", rid,
                   (unsigned long long)(gpu_now_ms() - j->ret_since), (unsigned long long)GSS_GET(retire_orphans));
        dev_free(j);
        return;
    }
    if (j->resp_type != 0)
        job_err(g, j, j->resp_type);              /* failed attach, now proved safe to return */
    else
        job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
}

/* The proof of j's pages that any connection can ask for. */
static u32
retire_pages_kind(const struct gpu_job *j)
{
    return j->ret_lost ? VT_RET_LOST : j->ret_dropped ? VT_RET_PAGES : VT_RET_GUEST_BLOB;
}

/* retire_advance wants j's GUEST_BLOB, PAGES or LOST asked. */
static void
retire_want_pages(struct gpu_dev *g, struct gpu_job *j, u32 *budget)
{
    if (!g->retire_lists) {                      /* each is a round trip of its own */
        if (*budget == 0)
            return;
        --*budget;
    }
    j->ret_ask = 1;
}

/* One GUEST_BLOB, PAGES or LOST poll of n jobs of one kind on the server-global connection (the server answers at once).  A wire error closes that connection; the next tick asks again on a new one. */
static void
retire_pages_poll(struct gpu_dev *g, struct gpu_job *const *js, u32 n, u32 kind)
{
    const u64 now = gpu_now_ms();
    u64 done = 0, refused = 0;
    int e = mem_conn_get(g);

    if (e == 0 && g->retire_lists) {
        u32 ids[VT_RETIRE_LIST_MAX];

        for (u32 i = 0; i < n; i++)
            ids[i] = kind == VT_RET_GUEST_BLOB ? js[i]->ret_res->srv_id : js[i]->ret_res->id;
        e = vt_pages_list(g, &g->mem_conn, kind, (u32)++g->retire_nonce, ids, n, &done, &refused);
    } else if (e == 0) {
        u32 st = VT_PROOF_PENDING;

        e = vt_pages_proof(g, &g->mem_conn, kind, kind == VT_RET_GUEST_BLOB ? js[0]->ret_res->srv_id : js[0]->ret_res->id, ++g->retire_nonce, &st);
        done = st == VT_PROOF_DONE;
        refused = st == VT_PROOF_REFUSED;
    }
    if (e != 0) {
        vt_close(g, &g->mem_conn);
        done = refused = 0;
    }
    for (u32 i = 0; i < n; i++) {
        struct gpu_job *j = js[i];

        ++j->ret_sends;
        j->ret_ask = 0;
        if ((done >> i & 1u) != 0) {
            j->ret_done = 1;
        } else if ((refused >> i & 1u) != 0) {
            j->ret_refused = 1;                  /* never reuse: the pages stay in the record */
            RETIRE_HOLD(j, 8, "guest-page proof refused");
        } else {
            const u32 most = g->retire_lists && now - j->ret_since < 2000u ? 2u : 6u;
            const u32 shift = j->ret_pends < most ? j->ret_pends : most;   /* 8 ms doubling to 512 ms: a long-pending proof costs one round trip now and then; to 32 ms at first when one asks for all */

            ++j->ret_pends;
            j->ret_retry_at = now + ((u64)GPU_RETIRE_RETRY_MS << shift);
            retire_wake_before(g, j->ret_retry_at);
        }
    }
    if ((done | refused) != 0)
        retire_wake_before(g, now);
}

/* The GUEST_BLOB, PAGES and LOST polls retire_advance asked for, outside its walk (each waits for the server, so it may give the device away: a job asked for stays on the list, only its answer ends it). */
static void
retire_proofs_ask(struct gpu_dev *g)
{
    const u64 gen = g->lead_gen;
    const u32 most = g->retire_lists ? VT_RETIRE_LIST_MAX : 1u;

    while (g->lead_gen == gen && g->mq.job == NULL && g->mem_conn.hold == NULL) {      /* (the wire carries a SIZE_3D / POOL_GIVE: mem_end resumes the retirements) */
        struct gpu_job *js[VT_RETIRE_LIST_MAX];
        struct gpu_hold h;
        u32 n = 0;

        for (struct gpu_job *j = g->retire_head; j != NULL && n < most; j = j->ret_next)
            if (j->ret_ask && !j->ret_done && (n == 0 || retire_pages_kind(j) == retire_pages_kind(js[0])))
                js[n++] = j;
        if (n == 0)
            return;
        gpu_hold_begin(g, &h, &g->mem_conn, NULL, NULL);
        retire_pages_poll(g, js, n, retire_pages_kind(js[0]));
        gpu_hold_end(g, &h);
    }
}

static void
retire_advance(struct gpu_dev *g, struct gpu_job *j, u64 now, u32 *budget)
{
    struct gpu_res *r = j->ret_res;
    struct gpu_ctx *owner = NULL;
    int have_import = 0;
    u32 kind = j->ret_kind;

    if (now - j->ret_logged >= 5000u) {                /* no deadline: a long wait stays visible */
        j->ret_logged = now;
        lkl_printf("ps5: gpu retire proof still waiting kind=%u res=%u waited_ms=%llu\n", j->ret_kind,
                    r != NULL ? r->id : 0, (unsigned long long)(now - j->ret_since));
    }
    if (j->ret_failed) {
        /* A refusal poisons this resource, not other transactions on its
         * importer sockets. Drain the already-issued proofs only. */
        for (u32 s = 0; s < GPU_CTX_TABLE && j->ret_ops != 0 && *budget != 0; s++) {
            struct gpu_ctx *c = &g->ctx[s];
            struct gpu_retire_lane *lane = &c->retire;

            if (lane->job == j)
                retire_send(g, j, c, lane->kind, lane->id, now, budget);
        }
        return;
    }
    if (kind == VT_RET_CLOSE || kind == VT_RET_REF) {
        struct gpu_ctx *c = &g->ctx[j->ret_slot];

        if (c->state != GC_LIVE || c->gen != j->ret_gen) {
            if (kind == VT_RET_CLOSE)
                j->ret_abandon = RET_ABANDON_GEN_LOST;   /* the connection is gone: there is nothing left to ask, and no host object that only this proof could release */
            else
                RETIRE_HOLD(j, 4, "context generation lost");
        } else
            retire_send(g, j, c, kind, r != NULL ? r->id : 0, now, budget);
        return;
    }
    if (r->kind == GRK_BLOB && r->gents != NULL) {
        /* A Venus guest-page blob: its owner's connection (while it lived) received the UNREF.  The virgl contexts that imported it are asked first: OWNER on each one's connection proves its
         * GL work done and its alias dropped (blob_drop_imports kept those imports).  Then GUEST_BLOB on the server-global connection, by the blob's id: DONE = every page of it unmapped,
         * whatever happened to the contexts. */
        owner = res_owner(g, r);                 /* may be gone: the proof does not need its connection */
        for (u32 s = 0; s < GPU_CTX_TABLE; s++) {
            struct gpu_ctx *c = &g->ctx[s];

            if (!res_has_import(r, s) || c == owner)
                continue;
            if (c->state != GC_LIVE) {
                res_clear_import(r, s);              /* the connection is gone: the server drops its import with it, GUEST_BLOB covers that */
                GST_SUB(g, imports_live, 1);
                continue;
            }
            have_import = 1;
            retire_send(g, j, c, VT_RET_OWNER, r->srv_id, now, budget);
        }
        if (!have_import && !j->ret_failed)
            retire_want_pages(g, j, budget);     /* asked by the worker loop: the answer is waited for, and this walk of the list must not be */
        return;
    }
    if (j->ret_dropped) {                        /* only the pages are left: each texture's are asked for by id, whatever happened to the anchor since */
        retire_want_pages(g, j, budget);
        return;
    }
    if (g->sc.rb_res == r->id && __atomic_load_n(&g->sc.rb_state, __ATOMIC_ACQUIRE) != 0) {
        GPU_PF_DO(if (j->pf_wait != GPF_WAIT_RETIRE_RB) GPU_PF_WAIT(j, GPF_WAIT_RETIRE_RB, r->id));
        return;
    }
    GPU_PF_DO(if (j->pf_wait == GPF_WAIT_RETIRE_RB) GPU_PF_WAIT(j, GPF_WAIT_RETIRE_PROOF, r->id));
    if (r->kind == GRK_2D && r->alias_gen != 0) {
        if (g->virgl_anchor.fd >= 0 && r->alias_gen == g->virgl_anchor_gen) {
            retire_send(g, j, NULL, VT_RET_DUMB, r->id, now, budget);
            return;
        }
        RETIRE_HOLD(j, 5, "dumb alias lost its owner stream");
        return;                                  /* SDK direct views are not counted by RAMMAP */
    }
    if (kind == VT_RET_DUMB) {
        j->ret_done = 1;
        return;
    }
    if (r->virgl_blob) {
        owner = res_owner(g, r);
        if (owner == NULL && !r->owner_closed) {
            RETIRE_HOLD(j, 6, "blob owner vanished without proof");
            if (kind == VT_RET_OWNER)
                j->ret_abandon = RET_ABANDON_OWNER_LOST;  /* its native slice stays pinned in the orphan; the guest's UNREF is answered */
            return;
        }
    } else if (g->virgl_anchor.fd < 0 || r->ctx_gen != g->virgl_anchor_gen) {
        if (r->alias_gen != 0) {
            RETIRE_HOLD(j, 7, "scanout alias lost its owner stream");
            return;                              /* export count does not prove presenter sample-done */
        }
        if (retire_lost_ok(g, j) && (r->gents != NULL || r->inplace)) {
            j->ret_lost = 1;                     /* its contexts were lost with it (virgl_anchor_drop): the server drops every reference by itself */
            retire_want_pages(g, j, budget);
            return;
        }
        if (r->gents != NULL) {
            RETIRE_HOLD(j, 9, "guest-page storage lost its owner stream");
            return;                              /* nothing can prove the storage mapping gone */
        }
        /* Reaping a lost renderer's RAM window can only be established by
         * the kernel. Staging and an unmirrored dumb resource own no alias. */
        if (r->inplace && (lkl_host_ram_exports_live == NULL || lkl_host_ram_exports_live() != 0)) {
            GPU_PF_DO(if (j->pf_wait != GPF_WAIT_RETIRE_RAMMAP) GPU_PF_WAIT(j, GPF_WAIT_RETIRE_RAMMAP, r->id));
            return;
        }
        j->ret_done = 1;
        return;
    }
    if (kind == VT_RET_OWNER) {
        int pinned = 0;

        for (u32 word = 0; word < GPU_CTX_TABLE / 64u; word++) {
            u64 bits = r->imports[word];

            while (bits != 0 && !j->ret_failed) {
                u32 s = word * 64u + (u32)__builtin_ctzll(bits);
                struct gpu_ctx *c = &g->ctx[s];

                bits &= bits - 1;
                if (!res_has_import(r, s) || c->state != GC_LIVE)
                    continue;
                if (r->virgl_blob && owner == NULL)
                    owner = c;                   /* the old owner's CLOSE proved its ref is gone */
                if (c == owner)
                    continue;
                if (c->renderer_error) {         /* a dead vrend context refuses every proof: its ref stays pinned (the orphan), the other importers are still asked */
                    if (retire_ctx_quiet(c))
                        pinned = 1;
                    else
                        have_import = 1;         /* its last stream's status is still pending: look again */
                    continue;
                }
                have_import = 1;
                retire_send(g, j, c, VT_RET_REF, r->srv_id != 0 ? r->srv_id : r->id, now, budget);
            }
        }
        if (have_import || j->ret_failed)
            return;
        if (owner != NULL && owner->renderer_error) {
            if (!retire_ctx_quiet(owner))
                return;
            pinned = 1;
        }
        if (pinned) {
            j->ret_abandon = RET_ABANDON_QUARANTINED;
            return;
        }
        if (r->virgl_blob && owner == NULL) {
            j->ret_done = 1;
            return;
        }
    }
    retire_send(g, j, owner, kind, r->srv_id != 0 ? r->srv_id : r->id, now, budget);
}

static const char *
retire_abandon_why(int why)
{
    switch (why) {
    case RET_ABANDON_QUARANTINED:
        return "the importing context is quarantined (its renderer refuses every proof)";
    case RET_ABANDON_OWNER_LOST:
        return "the owning context is lost";
    case RET_ABANDON_GEN_LOST:
        return "context generation lost";
    default:
        return "too many unanswered retirements";
    }
}

/* The jobs parked behind a retirement that is not going to finish now run again (the ones that name a pinned resource find it gone, the others proceed). */
static void
retire_release_parked(struct gpu_dev *g, struct gpu_job *j)
{
    struct gpu_job *h = j->ret_head, *t = j->ret_tail;

    if (h == NULL)
        return;
    j->ret_head = j->ret_tail = NULL;
    replay_jobs(g, h, t);
}

/* A retirement whose proof can never come (see RET_ABANDON_*) must not keep the guest's control-queue slot: the guest is answered and what the proof protected stays pinned.
 *
 * UNREF (VT_RET_OWNER): the gpu_res entry becomes an orphan.  The orphan keeps its id reserved (gpu_res_id_taken refuses a create of it: gpud's registry still has the renderer object under that
 * id, and the guest's driver does not reuse ids unless virtio_gpu.virglhack=0), its backing entry, its import bits (the importing contexts' refs are what the renderer still holds) and its host
 * slice / native storage; but gpu_res_find no longer returns it, so no later guest command (transfer, attach, submit validation, scanout, a create over the id) can reach it: the splitter rejects
 * a TRANSFER3D / COPY_TRANSFER3D naming the id (virgl_stream_layout / virgl_copy_layout find nothing), which is the only path through which the renderer touches in-place guest pages, and
 * every importer that could still run a stream has proved its ref dropped (the retire_advance loop asked each of them; the quarantined ones cannot run one).  The orphan retries its proof
 * every GPU_RETIRE_ORPHAN_RETRY_MS (retire_advance again, on its own heap job) and frees the entry the moment the renderer proves it released (for instance after the guest destroyed the context).
 * CTX_DESTROY (VT_RET_CLOSE): the slot is released the way a lost context's destroy releases it (ctx_free closes the connection); owner_closed is NOT set, so the blobs the context owned keep
 * waiting for their own proof and become orphans when the guest unrefs them.
 * Returns 1 when `*at` was removed from the list (the slot now holds the next entry); 0 when nothing was answered (no memory for the orphan, or the orphan table is full: the job is held). */
static int
retire_abandon(struct gpu_dev *g, struct gpu_job **at, u64 now)
{
    struct gpu_job *j = *at, *o = NULL;
    struct gpu_res *r = j->ret_res;
    u32 rid = r != NULL ? r->id : 0, kind = j->ret_kind, ctx = j->hdr.ctx_id;
    int why = j->ret_abandon;
    u64 n;

    if (kind == VT_RET_OWNER) {
        if (r == NULL || r->orphan || GSS_GET(retire_orphans) >= GPU_RETIRE_ORPHAN_MAX ||
            (o = dev_alloc(sizeof(*o))) == NULL) {
            GSS_ADD(retire_abandon_refused, 1);
            j->ret_abandon = RET_ABANDON_NONE;
            retire_hold(j, "no room for a pinned orphan");
            return 0;
        }
        dev_memset(o, 0, sizeof(*o));
        dev_memcpy(&o->hdr, &j->hdr, sizeof(o->hdr));
        o->ret_kind = VT_RET_OWNER;
        o->ret_res = r;
        o->ret_slot = j->ret_slot;
        o->ret_gen = j->ret_gen;
        o->ret_deadline = j->ret_deadline;
        o->ret_since = j->ret_since;
        o->ret_logged = now;
        o->ret_orphan = 1;
        o->ret_failed = 1;                       /* pinned; the tick asks again at ret_retry_at */
        o->ret_retry_at = now + GPU_RETIRE_ORPHAN_RETRY_MS;
        r->retiring = o;
        r->orphan = 1;
        GSS_ADD(retire_orphans, 1);
    } else {
        struct gpu_ctx *c = &g->ctx[j->ret_slot];

        if (c->state != GC_FREE && c->gen == j->ret_gen) {
            ctx_free(g, c);
            GST_ADD(g, ctx_destroyed, 1);
        }
    }
    *at = j->ret_next;                           /* j leaves the list (an orphan joins the tail) */
    if (j->ret_next == NULL)
        g->retire_tail = at;
    if (o != NULL) {
        o->ret_next = NULL;
        *g->retire_tail = o;
        g->retire_tail = &o->ret_next;
    }
    n = GSS_ADD(retire_abandoned, 1);
    if (why == RET_ABANDON_OVERFLOW)
        GSS_ADD(retire_overflow, 1);
    if (n <= 32u || (n & (n - 1u)) == 0)
        lkl_printf("ps5: gpu retirement abandoned kind=%u ctx=%u resource=%u: %s; the guest is answered, the host object stays pinned (abandoned=%llu orphans=%llu held=%llu overflow=%llu)\n",
                   kind, ctx, rid, retire_abandon_why(why), (unsigned long long)n, (unsigned long long)GSS_GET(retire_orphans),
                   (unsigned long long)GSS_GET(retire_held), (unsigned long long)GSS_GET(retire_overflow));
    j->ret_res = NULL;
    retire_release_parked(g, j);
    job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
    return 1;
}

/* The proof lanes a retirement holds between two polls are given up (a frame in flight keeps its lane until its reply). */
static void
retire_lanes_drop(struct gpu_dev *g, struct gpu_job *j)
{
    for (u32 s = 0; s <= GPU_CTX_TABLE && j->ret_ops != 0; s++) {
        struct gpu_retire_lane *lane = s < GPU_CTX_TABLE ? &g->ctx[s].retire : &g->anchor_retire;
        const struct vt_conn *vc = s < GPU_CTX_TABLE ? &g->ctx[s].c : &g->virgl_anchor;

        if (lane->job == j && !vt_fixed_retire(vc)) {
            lane->job = NULL;
            --j->ret_ops;
        }
    }
}

static void virgl_hold_tick(struct gpu_dev *g, u64 now);

static void
retire_tick(struct gpu_dev *g)
{
    u32 budget = 8;
    u64 now;
    struct gpu_job **at;
    GPU_PF_VAR(pf_t, 0);

    if (g->retire_due == 0 || g->retire_due > (now = gpu_now_ms()))
        return;
    GPU_PF_DO(pf_t = gpu_pf_stamp());
    g->retire_due = 0;
    for (at = &g->retire_head; *at != NULL;) {
        struct gpu_job *j = *at;

        if (j->ret_guest && j->ret_refused && j->ret_ops == 0) {
            struct gpu_res *r = j->ret_res;

            *at = j->ret_next;                   /* refused for good: the pages stay in the record, the id never comes back to the guest */
            if (j->ret_next == NULL)
                g->retire_tail = at;
            retire_release_parked(g, j);
            if (r != NULL) {
                r->retiring = NULL;
                res_free(g, r);
            }
            dev_free(j);
            continue;
        }
        if ((j->ret_guest || j->ret_lost) && !j->ret_failed && !j->ret_done && j->ret_ops == 0 && now < j->ret_retry_at) {
            retire_wake_before(g, j->ret_retry_at);   /* its next GUEST_BLOB, PAGES or LOST poll is not due */
            at = &j->ret_next;
            continue;
        }
        if (j->ret_orphan && j->ret_failed && j->ret_ops == 0) {
            if (now < j->ret_retry_at) {         /* pinned: asked again now and then (its context may have been destroyed meanwhile) */
                retire_wake_before(g, j->ret_retry_at);
                at = &j->ret_next;
                continue;
            }
            j->ret_failed = 0;
            j->ret_abandon = RET_ABANDON_NONE;
            j->ret_retry_at = now + GPU_RETIRE_ORPHAN_RETRY_MS;
        }
        if (!j->ret_failed)
            j->ret_abandon = RET_ABANDON_NONE;   /* re-derived by this very advance */
        if ((!j->ret_done && !j->ret_failed) || j->ret_ops != 0)
            retire_advance(g, j, now, &budget);
        if (j->ret_kind == VT_RET_CLOSE && j->ret_failed && j->ret_ops == 0 && j->ret_abandon == RET_ABANDON_NONE) {
            struct gpu_ctx *c = &g->ctx[j->ret_slot];

            if (c->state != GC_LIVE || c->gen != j->ret_gen)
                j->ret_abandon = RET_ABANDON_GEN_LOST;
            else if (c->renderer_error && retire_ctx_quiet(c))
                j->ret_abandon = RET_ABANDON_QUARANTINED;   /* its proof was refused and vrend will refuse it for ever */
        }
        if (j->ret_orphan) {
            if (j->ret_abandon != RET_ABANDON_NONE && j->ret_ops == 0 && !j->ret_done) {
                j->ret_failed = 1;               /* the same reason still holds: pinned until the next try */
                j->ret_abandon = RET_ABANDON_NONE;
            }
            if (j->ret_failed && j->ret_ops == 0) {
                retire_release_parked(g, j);
                retire_wake_before(g, j->ret_retry_at);
                at = &j->ret_next;
                continue;
            }
        } else if (j->ret_abandon != RET_ABANDON_NONE && j->ret_ops == 0 && !j->ret_done && retire_abandon(g, at, now)) {
            continue;
        }
        if (j->ret_done && !j->ret_failed && j->ret_ops == 0) {
            *at = j->ret_next;
            if (j->ret_next == NULL)
                g->retire_tail = at;
            retire_finish(g, j);
        } else if (j->ret_failed && j->ret_ops == 0 && j->ret_kind == VT_RET_REF) {
            /* A refused importer-ref drop (CTX_DETACH_RESOURCE) releases no guest page: the resource, its backing and its owner's own proof are untouched, so the guest
             * is answered (an error: no proof was obtained) instead of keeping a ctrlq slot for ever.  The import stays recorded, so the owner's UNREF still asks this context's
             * ref for its proof before the pages go back. */
            struct gpu_job *h = j->ret_head, *t = j->ret_tail;

            *at = j->ret_next;
            if (j->ret_next == NULL)
                g->retire_tail = at;
            retire_ref_ended(g, j);
            j->ret_head = j->ret_tail = NULL;
            if (h != NULL)
                replay_jobs(g, h, t);
            if (j->ret_answered)
                dev_free(j);
            else
                job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        } else {
            if (!j->ret_failed || j->ret_ops != 0)
                retire_wake_before(g, now + GPU_RETIRE_RETRY_MS);
            if (j->ret_failed && j->ret_ops == 0 && j->ret_head != NULL) {
                /* The proof can never come: this job stays unanswered and its resource pinned (the guest must not get its pages back), but the jobs
                 * parked behind it must not wait with it.  They run again; the ones that name the pinned resource park on it again (retire_depends). */
                retire_release_parked(g, j);
            }
            at = &j->ret_next;
        }
    }
    rlist_send_all(g, now);
    {
        /* At most GPU_RETIRE_HELD_MAX retirements stay unanswered (each is one of the 128 commands a 256-descriptor control queue holds): the oldest of the rest that can be pinned are answered. */
        u32 held = 0;
        struct gpu_job *q;

        for (q = g->retire_head; q != NULL; q = q->ret_next)
            if (q->ret_failed && !q->ret_orphan && q->ret_ops == 0 && q->ret_kind != VT_RET_REF)
                held++;
        __atomic_store_n(&gpu_ss.retire_held, held, __ATOMIC_RELAXED);
        for (at = &g->retire_head; held > GPU_RETIRE_HELD_MAX && *at != NULL;) {
            q = *at;
            if (q->ret_failed && !q->ret_orphan && q->ret_ops == 0 &&
                (q->ret_kind == VT_RET_OWNER || q->ret_kind == VT_RET_CLOSE)) {
                q->ret_abandon = RET_ABANDON_OVERFLOW;
                if (retire_abandon(g, at, now)) {
                    held--;
                    continue;
                }
            }
            at = &q->ret_next;
        }
        __atomic_store_n(&gpu_ss.retire_held, held, __ATOMIC_RELAXED);
    }
    if (g->retire_head == NULL)
        g->retire_due = 0;
    virgl_hold_tick(g, now);                     /* after the reset: it re-arms the wake for the holds still within their time limit */
    GPU_PF_SPAN(GPU_WORKER, pf_t, GPF_WORK_RETIRE, 0, 0);
}

static void
retire_park(struct gpu_job *j, struct gpu_job **head, struct gpu_job **tail)
{
    j->deferred = 1;
    if (j->park_ms == 0) {
        j->park_ms = gpu_now_ms();
        j->park_kind = 0;
    }
    if (*tail == NULL || (*tail)->order < j->order) {
        j->next = NULL;
        if (*tail != NULL)
            (*tail)->next = j;
        else
            *head = j;
        *tail = j;
    } else {
        struct gpu_job **at = head;

        while ((*at)->order < j->order)
            at = &(*at)->next;
        j->next = *at;
        *at = j;
    }
}

/* Opaque parked submits can write only resources their context has imported
 * or will import in an earlier parked attach. */
static int
retire_queue_uses(struct gpu_dev *g, const struct gpu_job *head, const struct gpu_job *j,
                  u32 rid, const struct gpu_res *r)
{
    u64 projected[GPU_CTX_TABLE / 64u] = {0};

    for (const struct gpu_job *q = head; q != NULL && q->order < j->order; q = q->next) {
        if (job_resource(q) == rid) {
            struct gpu_ctx *c;

            if (q->hdr.type != VGPU_CMD_CTX_ATTACH_RESOURCE ||
                j->hdr.type != VGPU_CMD_RESOURCE_FLUSH)
                return 1;
            c = ctx_find(g, q->hdr.ctx_id);
            if (c != NULL) {
                u32 s = ctx_slot(g, c);

                projected[s / 64u] |= 1ull << (s % 64u);
            }
        } else if (q->hdr.type == VGPU_CMD_SUBMIT_3D) {
            struct gpu_ctx *c = ctx_find(g, q->hdr.ctx_id);

            if (c != NULL) {
                u32 s = ctx_slot(g, c);

                if ((r != NULL && res_has_import(r, s)) || (projected[s / 64u] & (1ull << (s % 64u))) != 0)
                    return 1;
            }
        }
    }
    return 0;
}

/* A retirement whose proof asks only for the renderer work its stream started before the request (gpud capability 2): importer detach, final release and backing detach of a plain
 * VirGL 3D resource.  The context's later commands do not wait for it: a command that names the resource waits (r->retiring), and the context's own destroy follows its retirements.
 * Blob resources and context closes keep the old order (their commands park behind the retirement). */
static int
retire_snapshot_job(const struct gpu_job *q)
{
    const struct gpu_res *qr = q->ret_res;

    return (q->ret_kind == VT_RET_REF || q->ret_kind == VT_RET_OWNER || q->ret_kind == VT_RET_BACKING) &&
           qr != NULL && qr->kind == GRK_3D && !qr->virgl_blob;
}

/* While contexts are still detaching r: another context's detach, and the UNREF of a texture on guest pages (answered at once; its own proof waits for the detaches), do not wait for them. */
static int
retire_passes_detach(const struct gpu_job *j, const struct gpu_res *r)
{
    return r->kind == GRK_3D && r->retiring->ret_answered &&
           (j->hdr.type == VGPU_CMD_CTX_DETACH_RESOURCE || (j->hdr.type == VGPU_CMD_RESOURCE_UNREF && r->gents != NULL));
}

static int
retire_depends(struct gpu_dev *g, struct gpu_job *j)
{
    struct gpu_ctx *c = j->hdr.ctx_id != 0 ? ctx_find(g, j->hdr.ctx_id) : NULL;
    u32 rid = job_resource(j);
    struct gpu_res *r = rid != 0 ? res_find(g, rid) : NULL;
    struct gpu_job *q, *dep = NULL;

    /* (A program closes a guest-page buffer whose proof is asked for: it only says that it is done with it.) */
    if (r != NULL && r->retiring != NULL && !(j->hdr.type == VGPU_CMD_CTX_DETACH_RESOURCE && r->kind == GRK_BLOB && r->retiring->ret_guest) && !retire_passes_detach(j, r))
        dep = r->retiring;
    if (c != NULL && c->retire.job != NULL &&
        (!retire_snapshot_job(c->retire.job) || j->hdr.type == VGPU_CMD_CTX_DESTROY))
        dep = c->retire.job;
    for (q = g->retire_head; dep == NULL && q != NULL; q = q->ret_next) {
        const struct gpu_res *qr = q->ret_res;

        if (q->ret_failed && q->ret_ops == 0)
            continue;                                /* held for good: only a job that names its resource waits (r->retiring above), never the rest of the context */
        if (q->ret_guest) {
            /* A guest-page proof keeps nothing of a context waiting (a Venus program's ring notify must reach the server for its vkFreeMemory to run): only the destroy of a virgl
             * context still asked for its import's OWNER proof waits for it, and what an importer's jobs that wait for that proof (c->retire above) still use. */
            if ((j->hdr.type == VGPU_CMD_CTX_DESTROY && c != NULL && qr != NULL && res_has_import(qr, ctx_slot(g, c))) ||
                (rid != 0 && r != qr && retire_queue_uses(g, q->ret_head, j, rid, r)))
                dep = q;
            /* An attach waits there behind another program's attach of the same new image: what its context sends next names the image and must not overtake it. */
            for (const struct gpu_job *p = q->ret_head; c != NULL && dep == NULL && p != NULL && p->order < j->order; p = p->next)
                if (p->hdr.ctx_id == c->id)
                    dep = q;
            continue;
        }
        int hit;

        if (retire_snapshot_job(q))
            hit = j->hdr.type == VGPU_CMD_CTX_DESTROY && c != NULL &&
                  (q->hdr.ctx_id == c->id || res_has_import(qr, ctx_slot(g, c)));
        else
            hit = (c != NULL && q->hdr.ctx_id == c->id && q->order < j->order) ||
                  (c != NULL && qr != NULL && res_has_import(qr, ctx_slot(g, c)) &&
                   (j->hdr.type == VGPU_CMD_SUBMIT_3D || j->hdr.type == VGPU_CMD_CTX_DESTROY)) ||
                  (qr != NULL && qr->virgl_blob && c != NULL &&
                   (j->hdr.type == VGPU_CMD_SUBMIT_3D || j->hdr.type == VGPU_CMD_CTX_DESTROY) &&
                   qr->ctx_slot == ctx_slot(g, c) && qr->ctx_gen == c->gen);
        if (hit) {
            dep = q;
        } else if (rid != 0 && retire_queue_uses(g, q->ret_head, j, rid, r)) {
            dep = q;
        } else if (c != NULL) {
            for (struct gpu_job *p = q->ret_head; p != NULL && p->order < j->order; p = p->next)
                if (p->hdr.ctx_id == c->id) {
                    dep = q;
                    break;
                }
        }
    }
    if (dep == NULL && r != NULL && r->virgl_blob) {
        for (q = g->retire_head; q != NULL; q = q->ret_next)
            if (q->ret_kind == VT_RET_CLOSE && q->ret_slot == r->ctx_slot && q->ret_gen == r->ctx_gen) {
                dep = q;
                break;
            }
    }
    if (dep != NULL) {
        if (j->hdr.type == VGPU_CMD_RESOURCE_FLUSH)
            sc_flush_enter_tl0(g, j);
        GPU_PF_WAIT(j, GPF_WAIT_RETIRE_BARRIER, dep->pf_id);
        retire_park(j, &dep->ret_head, &dep->ret_tail);
        if (j->park_kind == 0)
            j->park_kind = dep->ret_kind;
        return 1;
    }
    return 0;
}

/* The job's own handling talks to the anchor synchronously or starts a request on it. */
static int
anchor_needed(struct gpu_dev *g, const struct gpu_job *j, const struct gpu_res *r, u32 id)
{
    int needs_anchor = 0;

    switch (j->hdr.type) {
    case VGPU_CMD_SUBMIT_3D: {
        const struct gpu_ctx *c = ctx_find(g, j->hdr.ctx_id);

        needs_anchor |= c != NULL && c->wants2d;    /* ctx_mirror_wanted creates on it */
        break;
    }
    case VGPU_CMD_RESOURCE_CREATE_3D:
    case VGPU_CMD_LKL_CREATE_3D_STORAGE:
        needs_anchor = 1;
        break;
    case VGPU_CMD_ATTACH_BACKING:
        needs_anchor |= r != NULL && r->kind == GRK_3D;
        break;
    case VGPU_CMD_CTX_ATTACH_RESOURCE:
        needs_anchor |= r != NULL && r->kind == GRK_2D && r->ctx_gen != g->virgl_anchor_gen;
        break;
    case VGPU_CMD_TRANSFER_TO_HOST_2D:
        needs_anchor |= r != NULL && r->kind == GRK_2D && r->ctx_gen == g->virgl_anchor_gen;
        break;
    case VGPU_CMD_SET_SCANOUT:
        if (r != NULL && r->kind != GRK_BLOB && gpu_zc_present) {
            struct vgpu_set_scanout cmd;
            int cached = 0;

            if (jr(j, 0, &cmd, sizeof(cmd)) == sizeof(cmd)) {
                for (u32 i = 0; i < GPU_ZC_CACHE; i++)
                    if (g->sc.zc_ent[i].used && g->sc.zc_ent[i].res == id &&
                        g->sc.zc_ent[i].w == cmd.r.w && g->sc.zc_ent[i].h == cmd.r.h)
                        cached = 1;
                needs_anchor |= !cached;
            }
        }
        break;
    default:
        break;
    }
    return needs_anchor;
}

/* The anchor is still one ordered stream. Only operations that need the live
 * wire slot wait while a proof frame is in flight; a PENDING reply frees the
 * wire for unrelated work and never holds a cached scanout or a cursor. */
static int
retire_anchor_busy(struct gpu_dev *g, struct gpu_job *j)
{
    struct gpu_res *r;
    u32 id = job_resource(j);
    int needs_anchor = 0;

    if (j->hdr.ctx_id != 0)
        for (const struct gpu_job *q = g->anchor_head; q != NULL && q->order < j->order; q = q->next)
            if (q->hdr.ctx_id == j->hdr.ctx_id)
                needs_anchor = 1;
    r = id != 0 ? res_find(g, id) : NULL;
    if (id != 0 && retire_queue_uses(g, g->anchor_head, j, id, r))
        needs_anchor = 1;
    needs_anchor |= anchor_needed(g, j, r, id);
    if (needs_anchor && j->hdr.type == VGPU_CMD_RESOURCE_FLUSH)
        sc_flush_enter_tl0(g, j);
    GPU_PF_DO(if (needs_anchor) GPU_PF_WAIT(j, GPF_WAIT_ANCHOR, id));
    if (needs_anchor)
        retire_park(j, &g->anchor_head, &g->anchor_tail);
    return needs_anchor;
}

/* The arguments of a 3D create (RESOURCE_CREATE_3D, LKL_CREATE_3D_STORAGE): 1 = valid and the id is free, 0 = answered with the error. */
static int
virgl_create_args(struct gpu_dev *g, struct gpu_job *j, struct vgpu_res_create_3d *out)
{
    struct vgpu_res_create_3d cmd;
    u64 bytes;
    u32 pixel_bytes;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd)) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return 0;
    }
    /* PIPE_BUFFER width is a BYTE count, not a texture dimension.  Stock Mesa
     * allocates multi-MiB staging buffers for COPY_TRANSFER3D (glamor does
     * this even for a 1280x720 screen).  The renderer has a separate buffer
     * size limit; bound that request by our per-resource quota instead. */
    if (cmd.resource_id == 0 || cmd.resource_id >= 0x80000000u ||
        cmd.width == 0 || cmd.height == 0 || cmd.depth == 0 ||
        cmd.array_size == 0 || cmd.last_level > 15 ||
        cmd.nr_samples > 64 || cmd.flags > 1 ||
        (cmd.target == 0 ?
            (cmd.width > GPU_VIRGL_RESOURCE_MAX || cmd.height != 1 ||
             cmd.depth != 1 || cmd.array_size != 1 || cmd.last_level != 0 ||
             cmd.nr_samples != 0) :
            (cmd.width > 16384 || cmd.height > 16384 ||
             cmd.depth > 2048 || cmd.array_size > 2048))) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return 0;
    }
    if (cmd.target != 0) {
        /* Known 32-bit scanout formats need four bytes per texel.  For other
         * formats conservatively charge the largest common uncompressed
         * virgl block (16 bytes); keep all products in u64 before bounding. */
        pixel_bytes = cmd.format == VGPU_FMT_B8G8R8X8_UNORM ||
                      cmd.format == VGPU_FMT_B8G8R8A8_UNORM ? 4u : 16u;
        bytes = (u64)cmd.width * cmd.height * cmd.depth * cmd.array_size *
                (cmd.nr_samples ? cmd.nr_samples : 1u) * pixel_bytes;
        if (bytes > GPU_VIRGL_RESOURCE_MAX) {
            GST_ADD(g, malformed, 1);
            job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
            return 0;
        }
    }
    if (gpu_res_id_taken(g, cmd.resource_id)) {
        job_err(g, j, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        return 0;
    }
    *out = cmd;
    return 1;
}

/* A created 3D resource enters the table. */
static void
virgl_res_init(struct gpu_dev *g, struct gpu_res *r, const struct vgpu_res_create_3d *cmd)
{
    r->state = GR_CREATED;
    r->kind = GRK_3D;
    r->id = cmd->resource_id;
    r->srv_id = cmd->resource_id;
    r->fmt = cmd->format;
    r->w = cmd->width;
    r->h = cmd->height;
    r->depth = cmd->depth;
    r->array_size = cmd->array_size;
    r->last_level = cmd->last_level;
    r->flags = cmd->flags;
    r->target = cmd->target;
    r->ctx_gen = g->virgl_anchor_gen;
    r->vseq = ++g->virgl_vseq;
    gpu_res_publish(g, r);
}

static void
virgl_create(struct gpu_dev *g, struct gpu_job *j)
{
    struct gpu_hold h;
    struct vgpu_res_create_3d cmd;
    struct gpu_res *r;
    u32 status = 0;
    int e;

    if (!virgl_create_args(g, j, &cmd))
        return;
    r = gpu_res_get(g);
    if (r == NULL) {
        job_err(g, j, VGPU_RESP_ERR_OUT_OF_MEMORY);
        return;
    }
    gpu_hold_begin(g, &h, &g->virgl_anchor, NULL, j);
    e = virgl_anchor_open(g);
    if (e == 0) {
        virgl_anchor_pause(g);
        e = vt_virgl_create(g, &g->virgl_anchor, &cmd, &status);
        if (e == 0)
            e = virgl_anchor_arm(g);
        if (e != 0)
            virgl_anchor_drop(g);
    }
    gpu_hold_end(g, &h);
    GPU_RT(e != 0 || status != 0 ? 'c' : 'C', 0, cmd.resource_id, e != 0 ? (u32)e : status);
    if (e != 0 || status != 0) {
        g->res_free[g->res_nfree++] = (u32)(r - g->res);
        GPU_IO_ERR(g);
        job_err(g, j, status == GB_ENOMEM ? VGPU_RESP_ERR_OUT_OF_MEMORY : VGPU_RESP_ERR_UNSPEC);
        return;
    }
    virgl_res_init(g, r, &cmd);
    job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
}

/* LKL_CREATE_3D_STORAGE (docs/PS5_GPU_GUEST_MEMORY.md): RESOURCE_CREATE_3D whose GPU memory is the guest's pages (CREATE_GLOBAL_STORAGE on the anchor, a virgl context).  The request goes out one
 * chunk at a time and each answer is awaited without holding the worker (the server maps the chunk's pages, and takes its renderer lock, before it answers); the jobs that need the anchor
 * meanwhile wait in anchor_head (retire_anchor_busy).  The pages stay in the record until the resource's UNREF is proved (retire_finish).  A refusal leaves them the guest's (OUT_OF_MEMORY); EIO or a
 * broken wire leaves it uncertain whether the server mapped them: they stay in the record (UNSPEC: never reuse). */
static void storage_step(struct gpu_dev *g, int broken);

/* The pending storage create ends without a resource: its pages are recorded when the server may hold them (uncertain), its job is answered, the anchor's waiting jobs run. */
static void
storage_end(struct gpu_dev *g, int uncertain, u32 err)
{
    struct gpu_job *j = g->stg.job;

    if (uncertain)
        gpu_guest_record(g->stg.ents, g->stg.nents, g->stg.bytes, 1);   /* the server may hold a partial mapping: never given back */
    dev_free(g->stg.ents);
    dev_free(g->stg.runs);
    g->res_free[g->res_nfree++] = (u32)(g->stg.res - g->res);
    GPU_RT('c', 0, g->stg.cmd.resource_id, err);
    dev_memset(&g->stg, 0, sizeof(g->stg));
    g->virgl_anchor.fixed.len = 0;
    if (__atomic_load_n(&g->stopping, __ATOMIC_ACQUIRE)) {
        job_put(g, j);                              /* the teardown drops the waiting jobs itself */
        return;
    }
    job_err(g, j, err);
    retire_replay_anchor(g);
    retire_resume(g);
}

static void
virgl_create_storage(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_res_create_3d cmd;
    struct vgpu_mem_entry *ents, *runs;
    struct gpu_res *r;
    u32 nr = 0, nruns = 0, err;
    u64 bytes = 0;
    int e;

    if (!virgl_create_args(g, j, &cmd))
        return;
    if (jr(j, sizeof(cmd), &nr, sizeof(nr)) != sizeof(nr)) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    err = gpu_guest_entries(g, j, sizeof(cmd) + 8u, nr, &ents, &runs, &nruns, &bytes);
    if (err != 0) {
        job_err(g, j, err);
        return;
    }
    r = gpu_res_get(g);
    if (r == NULL) {
        dev_free(ents);
        dev_free(runs);
        job_err(g, j, VGPU_RESP_ERR_OUT_OF_MEMORY);
        return;
    }
    e = virgl_anchor_open(g);
    if (e != 0) {                                   /* nothing was sent: the pages are the guest's */
        g->res_free[g->res_nfree++] = (u32)(r - g->res);
        dev_free(ents);
        dev_free(runs);
        GPU_IO_ERR(g);
        GPU_RT('c', 0, cmd.resource_id, (u32)e);
        job_err(g, j, VGPU_RESP_ERR_OUT_OF_MEMORY);
        return;
    }
    g->stg.job = j;
    g->stg.res = r;
    g->stg.cmd = cmd;
    g->stg.ents = ents;
    g->stg.runs = runs;
    g->stg.nents = nr;
    g->stg.nruns = nruns;
    g->stg.bytes = bytes;
    vt_global_words(g->stg.head, &cmd);
    virgl_anchor_pause(g);
    e = vt_runs_chunk_start(g, &g->virgl_anchor, VT_CMD_CREATE_GLOBAL_STORAGE, g->stg.head, 11, runs, nruns, 0, &g->stg.next, 1);
    if (e != 0) {
        GPU_IO_ERR(g);
        virgl_anchor_drop(g);                       /* ends the create: part of it may be out */
        return;
    }
    storage_step(g, 0);
}

static void
storage_step(struct gpu_dev *g, int broken)
{
    struct gpu_job *j = g->stg.job;
    struct gpu_res *r = g->stg.res;
    u32 st = 0;
    int e = broken ? GB_ECONNRESET : 0;

    for (;;) {
        if (e == 0)
            e = vt_fixed_step(g, &g->virgl_anchor, 0, &st);
        if (e == GB_EAGAIN) {
            e = virgl_anchor_arm(g);
            if (e == 0)
                return;
        }
        if (e != 0) {
            GPU_IO_ERR(g);
            virgl_anchor_drop(g);                   /* ends the create: the server may hold part of it */
            return;
        }
        if (st != 0 || g->stg.next == g->stg.nruns)
            break;
        g->virgl_anchor.fixed.len = 0;              /* this chunk is answered: the next one goes out */
        {
            struct gpu_hold h;

            gpu_hold_begin(g, &h, &g->virgl_anchor, NULL, j);
            e = vt_runs_chunk_start(g, &g->virgl_anchor, VT_CMD_CREATE_GLOBAL_STORAGE, g->stg.head, 11, g->stg.runs, g->stg.nruns, g->stg.next, &g->stg.next, 1);
            gpu_hold_end(g, &h);
        }
    }
    if (st != 0) {
        GPU_IO_ERR(g);
        g->virgl_anchor.fixed.len = 0;
        if (virgl_anchor_arm(g) != 0) {
            virgl_anchor_drop(g);                   /* ends the create (uncertain) */
            return;
        }
        storage_end(g, st == GB_EIO, st == GB_EIO ? VGPU_RESP_ERR_UNSPEC : VGPU_RESP_ERR_OUT_OF_MEMORY);   /* EIO: the server could not unmap what it placed */
        return;
    }
    g->virgl_anchor.fixed.len = 0;
    dev_free(g->stg.runs);
    r->gents = g->stg.ents;
    r->ngents = g->stg.nents;
    r->gbytes = g->stg.bytes;
    gpu_guest_record(r->gents, r->ngents, r->gbytes, 1);
    virgl_res_init(g, r, &g->stg.cmd);
    GPU_RT('C', 0, g->stg.cmd.resource_id, 0);
    dev_memset(&g->stg, 0, sizeof(g->stg));
    job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
    if (virgl_anchor_arm(g) != 0)
        virgl_anchor_drop(g);
    retire_replay_anchor(g);
    retire_resume(g);
}

/* Backing descriptors are Linux-owned RAM (not native file descriptors).
 * The vtest server never sees those pointers: ATTACH_RUNS sends their frame
 * offsets in bounded chunks. Staged servers use PUT/GET over the socket. */
static int
virgl_backing(struct gpu_dev *g, struct gpu_job *j, int attach)
{
    struct vgpu_attach_backing cmd;
    struct vgpu_mem_entry *ents;
    struct gpu_res *r;
    struct gpu_hold h;
    u64 ram_base = (u64)lkl_host_ram_base(), ram_size = (u64)lkl_host_ram_size();
    u64 total = 0, bytes;
    u32 i, status = 0;
    int e, inplace, runs_refused = 0, runs_uncertain = 0;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd))
        return 0;
    r = res_find(g, cmd.resource_id);
    if (r == NULL || r->kind != GRK_3D)
        return 0;
    if (!attach) {
        r->backing_refused = 0;
        r->backing_late = 0;
        if (r->nents != 0)
            retire_start_job(g, j, r, NULL, VT_RET_BACKING);
        else
            job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
        return 1;
    }
    bytes = (u64)cmd.nr_entries * sizeof(*ents);
    if (r->nents != 0 || cmd.nr_entries == 0 || cmd.nr_entries > GPU_BACKING_MAX ||
        cmd.nr_entries > GPU_VIRGL_BACKING_ENTRIES_MAX - g->virgl_backing_entries ||
        (u64)sizeof(cmd) + bytes > j->out_bytes) {
        GST_ADD(g, malformed, 1);
        GST_ADD(g, backing_invalid, 1);
        virgl_backing_refused(g, r->id, "entries-or-duplicate", bytes, cmd.nr_entries);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return 1;
    }
    ents = dev_alloc((unsigned long)bytes);
    if (ents == NULL) {
        GST_ADD(g, backing_oom_alloc, 1);
        virgl_backing_refused(g, r->id, "descriptor-alloc", bytes, cmd.nr_entries);
        job_err(g, j, VGPU_RESP_ERR_OUT_OF_MEMORY);
        return 1;
    }
    if (jr(j, sizeof(cmd), ents, (u32)bytes) != (u32)bytes) {
        dev_free(ents);
        GST_ADD(g, backing_invalid, 1);
        virgl_backing_refused(g, r->id, "descriptor-read", bytes, cmd.nr_entries);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return 1;
    }
    for (i = 0; i < cmd.nr_entries; i++) {
        if (ram_base == 0 || !ents[i].length || ents[i].addr < ram_base ||
            ents[i].addr - ram_base > ram_size ||
            ents[i].length > ram_size - (ents[i].addr - ram_base) ||
            ents[i].length > GPU_VIRGL_RESOURCE_MAX - total) {
            dev_free(ents);
            GST_ADD(g, malformed, 1);
            GST_ADD(g, backing_invalid, 1);
            virgl_backing_refused(g, r->id, "guest-range-or-resource", total, cmd.nr_entries);
            job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
            return 1;
        }
        total += ents[i].length;
    }
    if (g->virgl_anchor.fd < 0 || r->ctx_gen != g->virgl_anchor_gen) {
        dev_free(ents);
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return 1;
    }
    virgl_anchor_pause(g);
    inplace = 0;
    status = 0;
    e = 0;
    gpu_hold_begin(g, &h, &g->virgl_anchor, NULL, j);
    if (g->virgl_runs) {
        /* Only a refusal that certifies no residual RAMMAP alias can fall
         * back to staging on a target that already supports staging. */
        struct vgpu_mem_entry *runs = NULL;
        u32 nruns = 0;
        u64 rbytes = 0;
        const int x = gpu_guest_runs(ents, cmd.nr_entries, 1, &runs, &nruns, &rbytes);

        if (x == 0) {
            e = vt_virgl_backing_runs(g, &g->virgl_anchor, r->id, runs, nruns, &status);
            dev_free(runs);
        } else {
            status = (u32)x;                           /* not guest RAM, or no memory for the runs: nothing was sent */
        }
        runs_uncertain = e != 0 || status == VT_RUNS_RETAINED;
        if (e == 0 && status == 0)
            inplace = 1;
        else if (!runs_uncertain) {
            virgl_backing_refused(g, r->id, "runs-refused-staging", total, cmd.nr_entries);
            {
                static u32 nrefused;                   /* the server's errno of the refused ATTACH_RUNS (bounded): the refuse line above does not carry it */

                if (__atomic_add_fetch(&nrefused, 1, __ATOMIC_RELAXED) <= 32u)
                    lkl_printf("ps5: gpu virgl runs refused id=%u status=%u (errno of the failing ATTACH_RUNS chunk)\n", (unsigned)r->id, (unsigned)status);
            }
            if (!__atomic_load_n(&gpu_staging, __ATOMIC_RELAXED))
                runs_refused = 1;                              /* no staging: this resource alone fails, OUT_OF_MEMORY */
        }
    }
    if (e == 0 && !inplace && !runs_refused && !runs_uncertain) {
        /* Staging: the server's own memory, bounded by the smaller of guest RAM and 4 GiB (native tests alias a small RAM extent to simulate large guests). */
#ifdef LKL_DEV_TEST
        ram_size = GPU_VIRGL_BACKING_MAX;
#endif
        if (ram_size > GPU_VIRGL_BACKING_MAX)
            ram_size = GPU_VIRGL_BACKING_MAX;
        if (g->virgl_backing_bytes > ram_size || total > ram_size - g->virgl_backing_bytes) {
            GST_ADD(g, backing_oom_quota, 1);
            virgl_backing_refused(g, r->id, "total-quota", total, cmd.nr_entries);
            (void)virgl_anchor_arm(g);
            gpu_hold_end(g, &h);
            dev_free(ents);
            job_err(g, j, VGPU_RESP_ERR_OUT_OF_MEMORY);
            return 1;
        }
        status = 0;
        e = vt_virgl_backing(g, &g->virgl_anchor, r->id, total, &status);
    }
    if (e == 0)
        e = virgl_anchor_arm(g);
    if (e != 0)
        virgl_anchor_drop(g);
    gpu_hold_end(g, &h);
    if (runs_uncertain || (inplace && e != 0)) {
        r->ents = ents;
        r->nents = cmd.nr_entries;
        r->backing_bytes = total;
        r->inplace = 1;
        g->virgl_backing_entries += cmd.nr_entries;
        if (g->virgl_anchor.fd >= 0)
            g->virgl_inplace_bytes += total;
        virgl_backing_stats(g);
        j->resp_type = VGPU_RESP_ERR_UNSPEC;
        retire_start_job(g, j, r, NULL, VT_RET_BACKING);
        return 1;
    }
    if (e == 0 && runs_refused) {
        GST_ADD(g, backing_oom_server, 1);
        dev_free(ents);
        job_err(g, j, VGPU_RESP_ERR_OUT_OF_MEMORY);
        return 1;
    }
    if (e != 0 || status != 0) {
        if (status == GB_ENOMEM) {
            GST_ADD(g, backing_oom_server, 1);
            virgl_backing_refused(g, r->id, "server-enomem", total, cmd.nr_entries);
        }
        dev_free(ents);
        job_err(g, j, status == GB_ENOMEM ? VGPU_RESP_ERR_OUT_OF_MEMORY : VGPU_RESP_ERR_UNSPEC);
        return 1;
    }
    if (inplace)
        g->virgl_inplace_bytes += total;
    else
        g->virgl_backing_bytes += total;
    r->ents = ents;
    r->nents = cmd.nr_entries;
    r->backing_bytes = total;
    r->inplace = inplace;
    g->virgl_backing_entries += cmd.nr_entries;
    virgl_backing_stats(g);
    job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
    return 1;
}

static void
virgl_attach(struct gpu_dev *g, struct gpu_job *j, struct gpu_ctx *c,
             struct gpu_res *r, int attach)
{
    u32 slot = ctx_slot(g, c);
    u32 status = 0;
    int e;

    if (c->capset_id == GPU_CAPSET_ID || c->state != GC_LIVE ||
        r->ctx_gen != g->virgl_anchor_gen || g->virgl_anchor.fd < 0) {
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    if (attach == res_has_import(r, slot)) {
        GPU_RT(attach ? 'a' : 'd', c->id, r->id, 0);
        job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
        return;
    }
    if (!attach) {
        retire_detach(g, j, r, c);
        return;
    }
    watch_pause(g, c);
    if (gpu_async_status) {
        e = vt_fixed_start(g, &c->c, VT_CMD_RESOURCE_ATTACH_GLOBAL, &r->id);
        if (e == 0) {
            c->attach_job = j;
            GPU_PF_WAIT(j, GPF_WAIT_IMPORT_REPLY, r->id);
            g->pending_attaches++;
            c->attach_id = r->id;
            c->attach_vseq = r->vseq;
            vs_pending_set(g, c);
            e = watch_arm(g, c);
            if (e != 0)
                vs_status_fail(g, c, "event/attach-watch", e);
            return;
        }
    } else {
        struct gpu_hold h;

        GPU_PF_WAIT(j, GPF_WAIT_IMPORT_REPLY, r->id);
        gpu_hold_begin(g, &h, &c->c, c, j);
        e = vt_virgl_attach(g, &c->c, r->id, &status);
        gpu_hold_end(g, &h);
        GPU_PF_UNWAIT(j);
        virgl_attach_finish(g, j, c, r, e, status);
        if (h.yielded)
            gpu_ctx_resumed(g, c);
        return;
    }
    virgl_attach_finish(g, j, c, r, e, status);
}

static void
virgl_attach_finish(struct gpu_dev *g, struct gpu_job *j, struct gpu_ctx *c,
                    struct gpu_res *r, int e, u32 status)
{
    u32 slot = ctx_slot(g, c);

    if (r == NULL) {
        ctx_lose(g, c, GL_ATTACH);
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    GPU_RT(e != 0 || status != 0 ? 'f' : 'A', c->id, r->id, e != 0 ? (u32)e : status);
    if (e != 0 || watch_arm(g, c) != 0) {
        GPU_IO_ERR(g);
        ctx_lose(g, c, gpu_lost_from_errno(e, GL_WATCH_ARM));
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    if (status != 0) {
        job_err(g, j, status == GB_ENOMEM ? VGPU_RESP_ERR_OUT_OF_MEMORY :
                      VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        return;
    }
    res_set_import(r, slot);
    ctx_share_note(g, r, slot);
    job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
}

/* Renderer is authoritative for format block geometry and mip dimensions.
 * Independently bound its answer before touching a Linux-owned RAM entry. */
static int
virgl_layout_ok(const struct gpu_res *r, const struct vgpu_xfer_3d *cmd,
                const struct vt_virgl_layout *l, u64 backing_bytes)
{
    u64 last;

    if (l->status || cmd->level > r->last_level || !cmd->box.w ||
        !cmd->box.h || !cmd->box.d || cmd->box.w > r->w ||
        cmd->box.h > r->h || cmd->box.d > r->depth * r->array_size ||
        cmd->box.x > r->w - cmd->box.w || cmd->box.y > r->h - cmd->box.h ||
        cmd->box.z > r->depth * r->array_size - cmd->box.d ||
        l->bytes == 0 || l->bytes > GPU_VIRGL_RESOURCE_MAX || !l->row_bytes ||
        !l->rows || l->rows > cmd->box.h ||
        l->stride < l->row_bytes)
        return 0;
    last = (u64)(cmd->box.d - 1) * l->layer_stride +
           (u64)(l->rows - 1) * l->stride + l->row_bytes;
    if (l->layer_stride < (u64)(l->rows - 1) * l->stride + l->row_bytes ||
        last != l->bytes || cmd->offset > backing_bytes ||
        last > backing_bytes - cmd->offset)
        return 0;
    return 1;
}

/* Transfer v1 carries a separate, tightly bounded iov per request.  A large
 * buffer uses byte boxes; an uncompressed texture uses complete row bands,
 * never slicing through a layer or the renderer's row pitch. */
static int
virgl_transfer_large(struct gpu_dev *g, struct gpu_ctx *c, struct gpu_res *r,
                     const struct vgpu_xfer_3d *cmd, const struct vt_virgl_layout *l,
                     int readback)
{
    struct vgpu_xfer_3d part;
    struct bk_cur cur;
    u8 *data;
    u32 z, y, rows, x, n, row, width;
    u64 off;
    int e = 0;

    if (r->target != 0 && (l->rows != cmd->box.h || l->row_bytes > GPU_XFER_PIECE))
        return GB_EINVAL; /* compressed block height is not supplied by vtest layout; a texture row is one piece */
    /* One piece of at most GPU_XFER_PIECE at a time through the device's one transfer buffer (donated memory on the PS5, never the system's pool): a read-back commits each
     * piece's live rows as soon as it arrived, so a GET that fails part-way (the context is then lost) may have written part of its destination box. */
    data = lkl_host_gpu_xferbuf();
    if (data == NULL)
        return GB_ENOMEM;
    bk_init(&cur, r);
    for (z = 0; z < cmd->box.d && e == 0; z++)
        for (y = 0; y < l->rows && e == 0; y += rows) {
            part = *cmd;
            part.box.z += z;
            part.box.d = 1;
            part.box.y += y;
            part.stride = l->stride;
            part.layer_stride = l->layer_stride;
            off = (u64)z * l->layer_stride + (u64)y * l->stride;
            rows = l->row_bytes > GPU_XFER_PIECE ? 1 :
                   1u + (GPU_XFER_PIECE - l->row_bytes) / l->stride;
            if (rows > l->rows - y)
                rows = l->rows - y;
            part.box.h = rows;
            if (r->target == 0)
                rows = 1;
            for (x = 0; x < l->row_bytes && e == 0; x += n) {
                n = l->row_bytes - x;
                if (n > GPU_XFER_PIECE)
                    n = GPU_XFER_PIECE;
                width = part.box.w;
                part.offset = cmd->offset + off + x;
                if (r->target == 0) {
                    part.box.x = cmd->box.x + x;
                    part.box.w = n;
                } else {
                    n += (rows - 1u) * l->stride;
                }
                if (!readback)
                    gpu_xfer_lock(g, c->c.hold);
                if (!readback && sc_backing_copy(r, part.offset, data, n, 0) != 0) {
                    e = GB_EINVAL;
                    break;
                }
                e = vt_virgl_xfer(g, &c->c, &part, r->id, data, n, readback);
                part.box.w = width;
                if (e == 0 && readback) {
                    if (r->target == 0)
                        e = bk_write(&cur, part.offset, data, n);
                    else
                        for (row = 0; row < rows && e == 0; row++)    /* the live rows of the piece, not the stride's padding */
                            e = bk_write(&cur, part.offset + (u64)row * l->stride, data + (u64)row * l->stride, l->row_bytes);
                }
                gpu_xfer_unlock(g, c->c.hold);
                if (r->target != 0)
                    break;
            }
        }
    if (e == 0 && !readback)
        e = virgl_put_barrier(g, c, r);
    return e;
}

/* The server's TRANSFER_LAYOUT answer is a function of (resource, level, box, strides) only: asked once per shape and remembered (a render loop repeats the same transfers hundreds of times a second, each a blocking
 * round trip of the single worker).  An entry is valid for one creation of the resource (vseq) at one anchor generation; failures are never cached. */
static int
layout_key_eq(const u32 *a, const u32 *b)
{
    u32 i;

    for (i = 0; i < 9; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

static int
virgl_layout_get(struct gpu_dev *g, struct vt_conn *vc, const struct gpu_res *r, const struct vgpu_xfer_3d *x, struct vt_virgl_layout *l)
{
    u32 key[9] = { x->level, x->box.x, x->box.y, x->box.z, x->box.w, x->box.h, x->box.d, x->stride, x->layer_stride };
    u32 h = x->resource_id * 2654435761u, i;
    struct gpu_layout_ent *e;
    int rc;

    for (i = 0; i < 9; i++)
        h = (h ^ key[i]) * 16777619u;
    e = &g->layout_cache[h % GPU_LAYOUT_CACHE];
    if (e->vseq == r->vseq && r->vseq != 0 && e->id == x->resource_id && e->gen == g->virgl_anchor_gen && layout_key_eq(e->key, key)) {
        *l = e->l;
        return 0;
    }
    rc = vt_virgl_layout(g, vc, x, l);
    if (rc == 0 && l->status == 0 && r->vseq != 0) {
        e->id = x->resource_id;
        e->gen = g->virgl_anchor_gen;
        e->vseq = r->vseq;
        dev_memcpy(e->key, key, sizeof(key));
        e->l = *l;
    }
    return rc;
}

static void virgl_transfer_io(struct gpu_dev *g, struct gpu_job *j, struct gpu_ctx *c, struct gpu_res *r, const struct vgpu_xfer_3d *cmd, int readback);

static void
virgl_transfer(struct gpu_dev *g, struct gpu_job *j, int readback)
{
    struct vgpu_xfer_3d cmd;
    struct gpu_ctx *c;
    struct gpu_res *r;
    struct gpu_hold h;

    if (jr(j, 0, &cmd, sizeof(cmd)) < sizeof(cmd)) {
        GST_ADD(g, malformed, 1);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    r = res_find(g, cmd.resource_id);
    c = ctx_find(g, j->hdr.ctx_id);
    if (r == NULL || r->kind != GRK_3D || c == NULL || c->capset_id == GPU_CAPSET_ID) {
        job_err(g, j, r == NULL ? VGPU_RESP_ERR_INVALID_RESOURCE_ID : VGPU_RESP_ERR_INVALID_CONTEXT_ID);
        return;
    }
    if (c->state != GC_LIVE || r->ctx_gen != g->virgl_anchor_gen ||
        g->virgl_anchor.fd < 0 || !res_has_import(r, ctx_slot(g, c))) {
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    if (r->nents == 0) {
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    gpu_hold_begin(g, &h, &c->c, c, j);
    virgl_transfer_io(g, j, c, r, &cmd, readback);
    gpu_hold_end(g, &h);
    if (h.yielded)
        gpu_ctx_resumed(g, c);
}

/* The wire part of a transfer (answers the job). */
static void
virgl_transfer_io(struct gpu_dev *g, struct gpu_job *j, struct gpu_ctx *c, struct gpu_res *r, const struct vgpu_xfer_3d *cmd, int readback)
{
    u8 *data;
    u32 bytes, z, y;
    struct vt_virgl_layout layout;
    struct bk_cur cur;
    u64 off;
    int e;

    watch_pause(g, c);
    e = virgl_layout_get(g, &c->c, r, cmd, &layout);
    if (e != 0) {
        GPU_IO_ERR(g);
        ctx_lose(g, c, GL_TRANSFER);
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    if (!virgl_layout_ok(r, cmd, &layout, r->backing_bytes)) {
        if (watch_arm(g, c) != 0) {
            ctx_lose(g, c, GL_WATCH_ARM);
            job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        } else {
            GST_ADD(g, malformed, 1);
            job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        }
        return;
    }
    if (layout.bytes > GPU_XFER_PIECE) {
        e = virgl_transfer_large(g, c, r, cmd, &layout, readback);
        if (e == GB_EINVAL || e == GB_ENOMEM) {
            if (watch_arm(g, c) != 0)
                ctx_lose(g, c, GL_WATCH_ARM);
            job_err(g, j, e == GB_ENOMEM ? VGPU_RESP_ERR_OUT_OF_MEMORY :
                    VGPU_RESP_ERR_INVALID_PARAMETER);
            return;
        }
        if (e != 0 || watch_arm(g, c) != 0) {
            ctx_lose(g, c, gpu_lost_from_errno(e, GL_WATCH_ARM));
            job_err(g, j, VGPU_RESP_ERR_UNSPEC);
            return;
        }
        job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
        return;
    }
    bytes = layout.bytes;
    data = lkl_host_gpu_xferbuf();
    if (data == NULL) {
        if (watch_arm(g, c) != 0) {
            ctx_lose(g, c, GL_WATCH_ARM);
            job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        } else {
            job_err(g, j, VGPU_RESP_ERR_OUT_OF_MEMORY);
        }
        return;
    }
    if (!readback)
        gpu_xfer_lock(g, c->c.hold);
    if (!readback && sc_backing_copy(r, cmd->offset, data, bytes, 0) != 0) {
        if (watch_arm(g, c) != 0)
            ctx_lose(g, c, GL_WATCH_ARM);
        job_err(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    /* Transfer v1 takes its own iov, offset zero.  Neither guest addresses
     * nor native descriptors are sent to the FreeBSD renderer. */
    /* Already paused for the layout query. */
    e = vt_virgl_xfer(g, &c->c, cmd, r->id, data, bytes, readback);
    if (e == 0 && !readback)
        e = virgl_put_barrier(g, c, r);
    if (e == 0 && readback) {
        bk_init(&cur, r);
        for (z = 0; z < cmd->box.d && e == 0; z++)
            for (y = 0; y < layout.rows && e == 0; y++) {
                off = (u64)z * layout.layer_stride + (u64)y * layout.stride;
                e = bk_write(&cur, cmd->offset + off, data + off, layout.row_bytes);
            }
    }
    gpu_xfer_unlock(g, c->c.hold);
    if ((e == GB_EINVAL || e == GB_ENOMEM) && watch_arm(g, c) == 0) {
        job_err(g, j, e == GB_ENOMEM ? VGPU_RESP_ERR_OUT_OF_MEMORY :
                VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    if (e != 0 || watch_arm(g, c) != 0) {
        GPU_IO_ERR(g);
        ctx_lose(g, c, gpu_lost_from_errno(e, GL_WATCH_ARM));
        job_err(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    job_reply(g, j, VGPU_RESP_OK_NODATA, NULL, 0);
}

/* Prepare an independent renderer connection on the GPU worker BEFORE
 * handing it to the readback thread.  ATTACH_GLOBAL pins the server resource
 * even if UNREF destroys the guest resource/anchor reference during GET.
 * The executor only sees the copied id/box and its own socket. */
int
gpu_virgl_readback_check(struct gpu_dev *g, const struct gpu_res *r)
{
    if (g->virgl_anchor.fd < 0 || r->ctx_gen != g->virgl_anchor_gen ||
        !gpu_virgl_scanout_fmt(r->fmt))
        return GB_EINVAL;
    return 0;
}

/* Attach the resource's global reference to an open readback connection. */
int
gpu_virgl_readback_attach(struct gpu_dev *g, u32 res_id,
                          struct vt_conn *c)
{
    u32 status = 0;
    int e = vt_virgl_attach(g, c, res_id, &status);

    if (e == 0 && status != 0)
        e = (int)status;
    return e;
}

/* The expensive part: connect, handshake, capset check, CONTEXT_INIT (a new vrend/GL context in the server). */
int
gpu_virgl_readback_connect(struct gpu_dev *g, struct vt_conn *c)
{
    u8 cap[GPU_VIRGL_CAPSET_MAX];
    u32 len = 0, i;
    int e;

    e = vt_connect(g, c);
    if (e == 0)
        GST_ADD(g, connects, 1);                     /* counted like the anchor's and the writers' connections: the VM proof of one persistent reader reads it */
    if (e == 0)
        c->up_ms = gpu_now_ms();
    if (e == 0)
        e = vt_handshake(g, c);
    if (e == 0)
        e = vt_probe_transfer_status(g, c);
    if (e == 0)
        e = vt_get_capset_id(g, c, 1, cap, sizeof(cap), &len);
    if (e == 0) {
        if (len != g->virgl_capset_len[0])
            e = GB_EPROTO;
        for (i = 0; e == 0 && i < len; i++)
            if (cap[i] != g->virgl_capset[0][i])
                e = GB_EPROTO;
    }
    if (e == 0)
        e = vt_context_init_id(g, c, 1);
    if (e != 0)
        vt_close(g, c);
    return e;
}

/* Zero-copy presentation (docs/PS5_ZERO_COPY_PRESENT.md): the server exports the resource's rendered GPU image; the core forwards the opaque description to the presenter and never
 * reads a pixel.  A refusal / transport failure is the caller's error (no readback fallback on this route); a transport failure also drops the anchor. */
int
gpu_virgl_scanout_export(struct gpu_dev *g, struct gpu_res *r, u32 *desc, u32 *n)
{
    u32 st = 0;
    int e;

    if (!g->virgl_scanout || g->virgl_anchor.fd < 0 || r->ctx_gen != g->virgl_anchor_gen)
        return GB_EINVAL;
    virgl_anchor_pause(g);
    r->alias_gen = g->virgl_anchor_gen;             /* ambiguous reply is not proof no export was allocated */
    e = vt_scanout_export(g, &g->virgl_anchor, r->id, desc, n, &st);
    if (e == 0)
        e = virgl_anchor_arm(g);
    if (e != 0) {
        virgl_anchor_drop(g);
        return e;
    }
    if (st != 0) {
        GPU_IO_ERR(g);
        return st == GB_ENOMEM ? GB_ENOMEM : GB_EINVAL;
    }
    return 0;
}

/* A blob image belongs to the Venus context generation that created it.
 * The owning socket, not the VirGL anchor, authorizes export and release. */
int
gpu_virgl_scanout_export_blob(struct gpu_dev *g, struct gpu_res *r,
                             const struct gpu_sc_view *v, u32 *desc, u32 *n)
{
    struct gpu_ctx *c;
    u32 st = 0;
    int e, local;

    if (r->ctx_slot >= GPU_CTX_TABLE || r->virgl_blob)
        return GB_EINVAL;
    c = &g->ctx[r->ctx_slot];
    if (c->state != GC_LIVE || c->gen != r->ctx_gen || c->c.fd < 0 ||
        vt_busy(&c->c))
        return GB_EINVAL;
    u32 req[10] = { r->srv_id, v->src_w, v->src_h, v->stride,
                    v->off, v->fmt, v->r.x, v->r.y,
                    v->r.w, v->r.h };
    watch_pause(g, c);
    e = vt_scanout_blob_export(g, &c->c, req, desc, n, &st);
    local = e == GB_E2BIG;                          /* refused before anything was sent: fail this scanout only, never the context */
    if (e == 0 || local)
        e = watch_arm(g, c);
    if (e != 0) {
        ctx_lose(g, c, gpu_lost_from_errno(e, GL_SCANOUT));
        return e;
    }
    if (local) {
        GPU_IO_ERR(g);
        return GB_EINVAL;
    }
    if (st != 0) {
        GPU_IO_ERR(g);
        return st == GB_ENOMEM ? GB_ENOMEM : GB_EINVAL;
    }
    return 0;
}

int
gpu_virgl_scanout_export_dumb(struct gpu_dev *g, struct gpu_res *r, u32 *desc, u32 *n)
{
    u32 st = 0;
    int e;

    if (r->nents == 0 || r->ents == NULL)
        return GB_EINVAL;                               /* nothing to show */
    if (g->virgl_anchor.fd < 0 && virgl_anchor_open(g) != 0)
        return GB_EINVAL;                               /* a guest that has used no 3D yet: the server connection is opened for the scanout image */
    /* Never replace an unresolved SDK alias generation with a new one.
     * The new peer cannot certify mappings owned by the lost anchor. */
    if (r->alias_gen != 0 && r->alias_gen != g->virgl_anchor_gen)
        return GB_EINVAL;
    if (g->virgl_scanout < 2)
        return GB_EINVAL;                               /* the server cannot show guest pages: no output, never a copy */
    {
        /* The shown image is the compositor's window over these pages: ordinary SDK direct-memory views of the donated pages (compositor/src/session_ps5_dumb.c; RAMMAP windows are raw PTEs that Sony's GPU grant
         * refuses, g41), and the SDK maps direct memory in 16 KiB groups back to back: the window reproduces the byte order of the runs ONLY when every run but the last is 16 KiB aligned and a multiple of 16 KiB
         * (the last one only needs its start aligned).  Scattered 4 KiB guest pages cannot be shown in place: refuse, say so, never copy. */
        u64 base = (u64)lkl_host_ram_base();
        u32 i;

        for (i = 0; i < r->nents; i++) {
            u64 off = r->ents[i].addr - base;

            if ((off & 0x3fffu) != 0 || (i + 1 < r->nents && (r->ents[i].length & 0x3fffu) != 0)) {
                lkl_printf("ps5: gpu scanout: dumb resource %u cannot be shown without a copy (run %u of %u: offset %llx length %x is not 16 KiB aligned): NO OUTPUT\n", r->id, i, r->nents,
                           (unsigned long long)off, r->ents[i].length);
                GPU_IO_ERR(g);
                return GB_EINVAL;
            }
        }
    }
    {
        struct vgpu_mem_entry *runs = NULL;
        u32 nruns = 0;
        u64 bytes = 0;

        e = gpu_guest_runs(r->ents, r->nents, 1, &runs, &nruns, &bytes);
        if (e != 0)
            return e;
        virgl_anchor_pause(g);
        r->alias_gen = g->virgl_anchor_gen;         /* failed reply can have followed a partial native map */
        if (r->alias_bytes == 0) {
            r->alias_bytes = bytes;                 /* the server maps these guest pages for the window: in the record until the DUMB proof (HALT must not release them) */
            gpu_guest_record(r->ents, r->nents, bytes, 1);
        }
        e = vt_scanout_dumb(g, &g->virgl_anchor, r->id, r->w, r->h, 4u * r->w, r->fmt, runs, nruns, desc, n, &st);
        dev_free(runs);
    }
    if (e == 0)
        e = virgl_anchor_arm(g);
    if (e != 0) {
        virgl_anchor_drop(g);
        return e;
    }
    if (st != 0) {
        GPU_IO_ERR(g);
        return st == GB_ENOMEM ? GB_ENOMEM : GB_EINVAL;
    }
    return 0;
}

static int
scanout_release_queue(struct gpu_dev *g, u32 slot, u32 gen, u64 handle)
{
    u32 at;

    if (g->nscanout_releases == 2u * GPU_ZC_CACHE)
        return -1;
    at = g->nscanout_releases++;
    g->scanout_releases[at].handle = handle;
    g->scanout_releases[at].slot = slot;
    g->scanout_releases[at].gen = gen;
    return 0;
}

void
gpu_virgl_scanout_release_blob(struct gpu_dev *g, u32 slot, u32 gen, u64 handle)
{
    struct gpu_ctx *c;

    if (slot >= GPU_CTX_TABLE)
        return;
    c = &g->ctx[slot];
    if (c->state != GC_LIVE || c->gen != gen || c->c.fd < 0)
        return; /* gpud disowns the ticket when this connection closes */
    if (scanout_release_queue(g, slot, gen, handle) != 0) {
        /* Never discard a pinned image silently: closing this owner
         * connection disowns all its tickets on the gpud side. */
        GPU_CTX_LOGX(g, "ps5: gpu Venus scanout release queue full; losing ctx=%u\n", c->id);
        ctx_lose(g, c, GL_SCANOUT_QUEUE);
    }
}

/* A release waits for its reply and is asked for from the middle of scanout work: queued, the worker loop sends it (scanout_releases_send). */
void
gpu_virgl_scanout_release(struct gpu_dev *g, u64 handle)
{
    if (!g->virgl_scanout || g->virgl_anchor.fd < 0)
        return;
    if (scanout_release_queue(g, GPU_CTX_TABLE, 0, handle) != 0) {
        GPU_CTX_LOGX(g, "ps5: gpu VirGL scanout release queue full; losing anchor\n");
        virgl_anchor_drop(g); /* gpud disowns all this connection's tickets */
    }
}

/* The queued releases whose wire is idle go out; `only` != NULL: that connection's, from inside its region (before an export takes a ticket). */
void
scanout_releases_send(struct gpu_dev *g, const struct vt_conn *only)
{
    const u64 gen0 = g->lead_gen;
    u32 at = 0;

    while (at < g->nscanout_releases && (only != NULL || g->lead_gen == gen0)) {
        const u32 slot = g->scanout_releases[at].slot, gen = g->scanout_releases[at].gen;
        const u64 handle = g->scanout_releases[at].handle;
        struct gpu_ctx *c = slot < GPU_CTX_TABLE ? &g->ctx[slot] : NULL;
        struct vt_conn *vc = c != NULL ? &c->c : &g->virgl_anchor;
        struct gpu_hold h;
        u32 st = 0;
        int e;

        if (only != NULL ? vc != only || vc->fixed.len != 0 : vt_busy(vc) || vc->hold != NULL) {
            at++;
            continue;
        }
        g->scanout_releases[at] = g->scanout_releases[--g->nscanout_releases];
        if (vc->fd < 0 || (c != NULL && (c->state != GC_LIVE || c->gen != gen)))
            continue;                               /* gpud disowns the ticket when this connection closes */
        gpu_hold_begin(g, &h, vc, c, NULL);
        if (c != NULL)
            watch_pause(g, c);
        else
            virgl_anchor_pause(g);
        e = vt_scanout_release(g, vc, handle, &st);
        gpu_hold_end(g, &h);
        if (c == NULL) {
            if (e == 0)
                e = virgl_anchor_arm(g);
            if (e != 0)
                virgl_anchor_drop(g);
        } else {
            if (e == 0 || e == GB_E2BIG)            /* a local refusal sent nothing: the connection (and the ticket, until it closes) stays */
                e = watch_arm(g, c);
            if (e != 0)
                ctx_lose(g, c, gpu_lost_from_errno(e, GL_SCANOUT));
            else if (h.yielded)
                gpu_ctx_resumed(g, c);              /* a fence that was done meanwhile: the wait for the next one goes out */
        }
        at = 0;
    }
}

/* Virgl's own TRANSFER3D command (opcode 43) reads/writes the resource's
 * backing iov *inside* SUBMIT_CMD2.  Our renderer iov is independent of guest
 * RAM: bracket each such command with explicit socket byte copies.  Commands
 * between transfers remain opaque and are submitted in their original order.
 * A segment cursor avoids re-walking scattered guest command buffers. */
#define VIRGL_STREAM_TRANSFER3D 43u
#define VIRGL_STREAM_COPY_TRANSFER3D 45u
#define VIRGL_STREAM_TO_HOST 1u
#define VIRGL_STREAM_FROM_HOST 2u
static int
virgl_stream_take(const struct dev_iovec *seg, u32 nseg, struct vt_seg_cursor *cur,
                  void *dst, u32 bytes)
{
    u8 *p = dst;

    while (bytes != 0 && cur->seg < nseg) {
        const struct dev_iovec *s = &seg[cur->seg];
        u32 n;

        if (cur->off > s->iov_len)
            return GB_EINVAL;
        n = (u32)(s->iov_len - cur->off);
        if (n > bytes)
            n = bytes;
        if (p != NULL) {
            dev_memcpy(p, (const u8 *)s->iov_base + cur->off, n);
            p += n;
        }
        bytes -= n;
        cur->off += n;
        if (cur->off == s->iov_len) {
            cur->off = 0;
            cur->seg++;
        }
    }
    return bytes == 0 ? 0 : GB_EINVAL;
}

/* The (3D) resource whose CPU backing this TRANSFER3D / COPY_TRANSFER3D reads or writes, when it exists but has no backing; NULL otherwise.  (TRANSFER3D: v[0]; COPY_TRANSFER3D: the guest side is its
 * staging buffer v[11], v[0] is the host resource.) */
static struct gpu_res *
virgl_transfer_unbacked(struct gpu_dev *g, u32 opcode, const u32 v[14])
{
    struct gpu_res *r = res_find(g, opcode == VIRGL_STREAM_COPY_TRANSFER3D ? v[11] : v[0]);

    return r != NULL && r->kind == GRK_3D && r->nents == 0 ? r : NULL;
}

static int virgl_backing_coming(struct gpu_dev *g, u32 id);

/* 1 = the submit does not wait for this resource's backing: the guest was refused it (and has not asked again), or the time for it is used up. */
static int
virgl_backing_given_up(struct gpu_dev *g, const struct gpu_vsub *vs, const struct gpu_res *r)
{
    return vs->hold_over || r->backing_late == vs->job->order || (r->backing_refused && !virgl_backing_coming(g, r->id));
}

/* ---- CPU backing on first use (docs/PS5_GPU_GUEST_MEMORY.md, LKL_EVENT_BACKING) ----
 * A stream that reaches a transfer of a resource without CPU backing is HELD there (never dropped): the commands before it went out, the transfer and everything after it wait; the
 * context's later jobs park behind it like behind a pending status.  The guest learns the resource from config lkl_backing_wanted_res (one at a time), allocates its backing and sends
 * the ordinary ATTACH_BACKING, which is never parked behind the held stream; when it is attached, every stream held for it goes on. */
static void
backing_want_set(struct gpu_dev *g, u32 id)
{
    g->backing_want = id;
    __atomic_store_n((u32 *)&g->config[GPU_CFG_BACKING_WANTED], id, __ATOMIC_RELEASE);
    if (id != 0)
        gpu_cfg_event(g, VGPU_EVENT_LKL_BACKING);
}

static void
backing_want_next(struct gpu_dev *g)
{
    u32 i, next = 0;

    for (i = 0; i < GPU_CTX_TABLE; i++) {
        const u32 h = g->ctx[i].state == GC_LIVE ? g->ctx[i].vs.hold_res : 0;

        if (h != 0 && h == g->backing_want)
            return;                                     /* the guest is still asked for this one */
        if (h != 0 && next == 0)
            next = h;
    }
    if (next != g->backing_want)
        backing_want_set(g, next);
}

/* A job that gives, takes away or ends a resource's backing. */
static int
backing_job(const struct gpu_job *j)
{
    return j->hdr.type == VGPU_CMD_ATTACH_BACKING || j->hdr.type == VGPU_CMD_DETACH_BACKING || j->hdr.type == VGPU_CMD_RESOURCE_UNREF;
}

/* The backing jobs of `id` that parked behind a context's stream before a stream was held for the backing: they run now, in their order, or the stream and they would wait for each other. */
static void
backing_unpark(struct gpu_dev *g, u32 id)
{
    u32 i;

    for (i = 0; g->parked_lifetimes != 0 && i < GPU_CTX_TABLE; i++) {
        struct gpu_ctx *q = &g->ctx[i];
        struct gpu_job **at = &q->dq_head, *prev = NULL, *j;

        while ((j = *at) != NULL) {
            if (!backing_job(j) || job_resource(j) != id) {
                prev = j;
                at = &j->next;
                continue;
            }
            *at = j->next;
            if (q->dq_tail == j)
                q->dq_tail = prev;
            j->next = NULL;
            g->parked_lifetimes--;
            replay_jobs(g, j, j);
        }
    }
}

static int
virgl_hold(struct gpu_dev *g, struct gpu_ctx *c, struct gpu_res *r)
{
    struct gpu_vsub *vs = &c->vs;
    const u64 now = gpu_now_ms();

    if (vs->hold_end == 0) {
        const u64 waited = vs->job->order <= g->hold_late_order ? now - vs->job->enq_ms : 0;

        vs->hold_end = now + (waited < GPU_BACKING_HOLD_MS - GPU_BACKING_LATE_MS ? GPU_BACKING_HOLD_MS - waited : GPU_BACKING_LATE_MS);
    }
    vs->hold_until = r->backing_late != 0 && now + GPU_BACKING_LATE_MS < vs->hold_end ? now + GPU_BACKING_LATE_MS : vs->hold_end;
    vs->hold_res = r->id;
    retire_wake_before(g, vs->hold_until);
    g->vs_held++;
    backing_unpark(g, r->id);
    if (g->backing_want == 0)
        backing_want_set(g, r->id);
    return GPU_VIRGL_SUBMIT_HELD;
}

static void submit_continue(struct gpu_dev *g, struct gpu_ctx *c, int e);

/* A held stream goes on: with the backing (`ok`), or without it, leaving out that one transfer (BACKING_NONE, the resource's UNREF, a refused attach, the hold's time limit). */
static void
virgl_hold_release(struct gpu_dev *g, struct gpu_ctx *c, int ok)
{
    c->vs.hold_res = 0;
    c->vs.hold_skip = !ok;
    g->vs_held--;
    watch_pause(g, c);
    submit_continue(g, c, virgl_submit_run(g, c));
}

/* ATTACH_BACKING of `id` answered (`ok` = it has backing now), or no backing will come for it (`ok` = 0): every stream held for it goes on. */
static void
virgl_backing_arrived(struct gpu_dev *g, u32 id, int ok)
{
    u32 i;

    for (i = 0; i < GPU_CTX_TABLE; i++) {
        struct gpu_ctx *c = &g->ctx[i];

        if (c->state == GC_LIVE && c->vs.hold_res == id)
            virgl_hold_release(g, c, ok);
    }
    backing_want_next(g);
}

/* 1 = some held stream waits for this resource's backing (its ATTACH_BACKING / BACKING_NONE is never parked behind them). */
static int
virgl_held_on(const struct gpu_dev *g, u32 id)
{
    u32 i;

    for (i = 0; id != 0 && i < GPU_CTX_TABLE; i++)
        if (g->ctx[i].state == GC_LIVE && g->ctx[i].vs.hold_res == id)
            return 1;
    return 0;
}

static int
backing_queued(const struct gpu_job *j, u32 id)
{
    for (; j != NULL; j = j->next)
        if (j->deferred && j->hdr.type == VGPU_CMD_ATTACH_BACKING && job_resource(j) == id)     /* (a new job in the inbox is not parsed yet) */
            return 1;
    return 0;
}

/* 1 = an ATTACH_BACKING of this resource is at the server, or waits for its turn: its answer decides. */
static int
virgl_backing_coming(struct gpu_dev *g, u32 id)
{
    const struct gpu_res *r = res_find(g, id);
    const struct gpu_job *q;
    int queued;
    u32 i;

    if ((r != NULL && r->backing_busy) || backing_queued(g->hq_head, id) || backing_queued(g->anchor_head, id))
        return 1;
    for (i = 0; g->parked_lifetimes != 0 && i < GPU_CTX_TABLE; i++)
        if (backing_queued(g->ctx[i].dq_head, id))
            return 1;
    for (q = g->retire_head; q != NULL; q = q->ret_next)
        if (backing_queued(q->ret_head, id))
            return 1;
    lkl_host_hlock_lock(g->lock);
    queued = backing_queued(g->in_head, id);        /* a job that waited comes back through the inbox */
    lkl_host_hlock_unlock(g->lock);
    return queued;
}

/* The worker's tick: a hold past its time limit leaves its transfer out. */
static void
virgl_hold_tick(struct gpu_dev *g, u64 now)
{
    u32 i;

    for (i = 0; g->vs_held != 0 && i < GPU_CTX_TABLE; i++) {
        struct gpu_ctx *c = &g->ctx[i];
        struct gpu_res *r;

        if (c->state != GC_LIVE || c->vs.hold_res == 0)
            continue;
        if (now < c->vs.hold_until) {
            retire_wake_before(g, c->vs.hold_until);
            continue;
        }
        r = res_find(g, c->vs.hold_res);
        if (r != NULL)
            r->backing_late = c->vs.job->order;
        if (now >= c->vs.hold_end) {
            c->vs.hold_over = 1;
            g->hold_late_order = __atomic_load_n(&g->next_order, __ATOMIC_RELAXED);
        }
        virgl_hold_release(g, c, 0);
    }
    backing_want_next(g);
}

static int
virgl_stream_layout(struct gpu_dev *g, struct gpu_ctx *c, const u32 v[13],
                    struct gpu_res **res, struct vgpu_xfer_3d *x, struct vt_virgl_layout *l)
{
    struct gpu_res *r = res_find(g, v[0]);
    int e;

    if (r == NULL || r->kind != GRK_3D || r->ctx_gen != g->virgl_anchor_gen ||
        g->virgl_anchor.fd < 0 || r->nents == 0 ||
        !res_has_import(r, ctx_slot(g, c)) ||
        (v[12] != VIRGL_STREAM_TO_HOST && v[12] != VIRGL_STREAM_FROM_HOST)) {
        VT_TRACE_FAIL(&c->c, "transfer3d/resource-or-backing-or-direction", GB_EINVAL);
        return GB_EINVAL;
    }
    dev_memset(x, 0, sizeof(*x));
    x->resource_id = v[0];
    x->level = v[1];
    x->stride = v[3];
    x->layer_stride = v[4];
    x->box.x = v[5]; x->box.y = v[6]; x->box.z = v[7];
    x->box.w = v[8]; x->box.h = v[9]; x->box.d = v[10];
    x->offset = v[11];
    e = virgl_layout_get(g, &c->c, r, x, l);
    if (e != 0)
        return e;
    if (!virgl_layout_ok(r, x, l, r->backing_bytes)) {
        VT_TRACE_FAIL(&c->c, "transfer3d/geometry-or-backing-bounds", GB_EINVAL);
        return GB_EINVAL;
    }
    *res = r;
    return 0;
}
/* COPY_TRANSFER3D (opcode 45) has a separate GL resource and backing iov.
 * Word 1 is the GL resource; word 12 is the staging resource, whether the
 * copy is TO_HOST (staging source) or FROM_HOST (staging destination).
 * Query geometry on the GL object, bound byte offset against the other. */
static int
virgl_copy_layout(struct gpu_dev *g, struct gpu_ctx *c, const u32 v[14],
                  struct gpu_res **staging, struct vgpu_xfer_3d *x,
                  struct vt_virgl_layout *l, u32 *direction)
{
    struct gpu_res *gl = res_find(g, v[0]), *s = res_find(g, v[11]);
    u32 slot = ctx_slot(g, c);
    int e;

    if ((v[13] & ~3u) != 0 || gl == NULL || s == NULL ||
        gl->kind != GRK_3D || s->kind != GRK_3D ||
        gl->ctx_gen != g->virgl_anchor_gen || s->ctx_gen != g->virgl_anchor_gen ||
        g->virgl_anchor.fd < 0 || s->nents == 0 ||
        !res_has_import(gl, slot) || !res_has_import(s, slot)) {
        VT_TRACE_FAIL(&c->c, "copy-transfer3d/flags-or-resource-or-attachment", GB_EINVAL);
        return GB_EINVAL;
    }
    dev_memset(x, 0, sizeof(*x));
    x->resource_id = v[0];
    x->level = v[1];
    x->stride = v[3];
    x->layer_stride = v[4];
    x->box.x = v[5]; x->box.y = v[6]; x->box.z = v[7];
    x->box.w = v[8]; x->box.h = v[9]; x->box.d = v[10];
    x->offset = v[12];
    e = virgl_layout_get(g, &c->c, gl, x, l);
    if (e != 0)
        return e;
    if (!virgl_layout_ok(gl, x, l, s->backing_bytes)) {
        VT_TRACE_FAIL(&c->c, "copy-transfer3d/geometry-or-backing-bounds", GB_EINVAL);
        return GB_EINVAL;
    }
    *staging = s;
    *direction = (v[13] & 2u) != 0 ? VIRGL_STREAM_FROM_HOST : VIRGL_STREAM_TO_HOST;
    return 0;
}


/* A staged transfer went out with sync point (`sync`, `value`); the renderer runs it later (gpud decodes asynchronously).  The stream stops here and the worker goes on with the
 * other contexts: the SYNC_WAIT reply arms the doorbell on the device pump (GPU_CK_STAGE), the doorbell resumes the stream (virgl_stage_resume), which releases the server's staging
 * pages (TO_HOST) or pulls the renderer's bytes (FROM_HOST).  No deadline: the wait ends on the doorbell, its EOF, the context's loss or destruction, or the device's stop.  Until then
 * the context is busy (ctx_busy): its later jobs, and the jobs that must follow them, park. */
static int
virgl_stage_wait(struct gpu_dev *g, struct gpu_ctx *c, u32 sync, u64 value, u32 res,
                 u32 direction, const struct vgpu_xfer_3d *x, const struct vt_virgl_layout *l)
{
    struct gpu_vsub *vs = &c->vs;
    int e = vt_sync_wait_start(g, &c->c, sync, value);

    if (e != 0)
        return e;
    vs->stage = VS_STAGE_REPLY;
    vs->stage_res = res;
    vs->stage_dir = direction;
    vs->stage_x = *x;
    vs->stage_l = *l;
    vs->resume = VSR_AFTER_STAGE;
    g->vs_staged++;
    vs_pending_set(g, c);
    return GPU_VIRGL_SUBMIT_PENDING;
}

/* The SYNC_WAIT reply of a staged transfer: its descriptor goes on the pump (0), GB_EAGAIN while the reply is incomplete. */
static int
virgl_stage_arm(struct gpu_dev *g, struct gpu_ctx *c)
{
    struct gpu_vsub *vs = &c->vs;
    int fd, e = vt_sync_wait_step(g, &c->c, &fd);

    if (e != 0)
        return e;
    vs->stage_fd = fd;
    vs->stage_gen = gpu_next_gen(g);
    vs->stage = VS_STAGE_BELL;
    return kq_add(g, fd, GPU_CK_MAKE(GPU_CK_STAGE, ctx_slot(g, c), 0, vs->stage_gen));
}

/* The context lets go of its staged wait (the stream goes on, or the context is released). */
static void
virgl_stage_clear(struct gpu_dev *g, struct gpu_ctx *c)
{
    struct gpu_vsub *vs = &c->vs;

    if (vs->stage == VS_STAGE_NONE)
        return;
    if (vs->stage == VS_STAGE_BELL)
        vt_fd_close(g, vs->stage_fd);
    vs->stage = VS_STAGE_NONE;
    vs->stage_fd = -1;
    vs->stage_gen = 0;
    g->vs_staged--;
}

/* The staged transfer ran and the context's wire is free: the stream goes on from it. */
static void
virgl_stage_resume(struct gpu_dev *g, struct gpu_ctx *c)
{
    virgl_stage_clear(g, c);
    watch_pause(g, c);
    submit_continue(g, c, virgl_submit_run(g, c));
}

static int
virgl_stream_pull(struct gpu_dev *g, struct gpu_ctx *c, struct gpu_res *r,
                  const struct vgpu_xfer_3d *x, const struct vt_virgl_layout *l)
{
    struct bk_cur cur;
    u8 *data = lkl_host_gpu_xferbuf();
    u32 status = 0, z, y, n;
    u64 p;
    int e = 0;

    if (data == NULL) {
        VT_TRACE_FAIL(&c->c, "staging-pull/alloc", GB_ENOMEM);
        return GB_ENOMEM;
    }
    /* In pieces of the device's one transfer buffer: each piece's share of the live rows is written as soon as it arrived (a failed pull, which loses the context, may have written part). */
    gpu_xfer_lock(g, c->c.hold);
    bk_init(&cur, r);
    for (p = 0; p < l->bytes && e == 0; p += n) {
        n = l->bytes - p > GPU_XFER_PIECE ? GPU_XFER_PIECE : (u32)(l->bytes - p);
        e = vt_virgl_stage_pull(g, &c->c, r->id, x->offset + p, data, n, &status);
        if (e == 0 && status != 0) {
            VT_TRACE_FAIL(&c->c, "staging-pull/server-status", (int)status);
            e = GB_EPROTO;
        }
        for (z = 0; z < x->box.d && e == 0; z++)
            for (y = 0; y < l->rows && e == 0; y++) {
                const u64 row = (u64)z * l->layer_stride + (u64)y * l->stride, lo = row > p ? row : p,
                          hi = row + l->row_bytes < p + n ? row + l->row_bytes : p + n;

                if (lo < hi)
                    e = bk_write(&cur, x->offset + lo, data + (lo - p), (u32)(hi - lo));
            }
    }
    gpu_xfer_unlock(g, c->c.hold);
    return e;
}

/* The result of a SUBMIT_STATUS (0x109): 0 = the renderer accepted the stream, GPU_VIRGL_SUBMIT_REJECTED = it refused it (counted; four consecutive refusals with an error quarantine the context).
 * GB_EOPNOTSUPP is a DECLINE, not an error: the renderer declined one request it cannot serve (PIPE_RESOURCE_SET_TYPE of a client's buffer in a format or layout it cannot sample: the
 * 500x500 B10G10R10X2 dmabuf of vkcube, format 233) and the context is intact.  The submit fails for the guest as before (the importer sees its import fail), but the declines are not the
 * four consecutive refusals of a dead renderer context: four of them in a burst (a client commits the same refused buffer every frame) quarantined KWin's context for good (pf95b sessions
 * of 2026-12-19: KWin's every later submit answered renderer-quarantined and it retried TRANSFER_FROM_HOST_3D 13 000 times a second, the desktop frozen). */
static int
virgl_status_apply(struct gpu_dev *g, struct gpu_ctx *c, u32 status)
{
    (void)g;
    if (status == 0) {
        c->renderer_status_failures = 0;
        return 0;
    }
    GSS_ADD(submit_status_errors, 1);
    if (GSS_GET(submit_status_errors) <= 32u ||
        (GSS_GET(submit_status_errors) & 255u) == 0)
        lkl_printf("ps5: gpu virgl submit error id=%u count=%llu wire=0x109 check=submit-status errno=%u\n",
                   c->id, (unsigned long long)GSS_GET(submit_status_errors), status);
    if (status == GB_EOPNOTSUPP) {
        const u32 n = ++c->renderer_declines;

        /* the 1st, 2nd, 4th, 8th ... decline of the context is logged, with the resource ring once */
        if (n == 1)
            GPU_RT_DUMP("first-decline", c->id);
        if ((n & (n - 1u)) == 0)
            lkl_printf("ps5: gpu virgl renderer declined id=%u count=%u errno=%u stream_bytes=%u parsed=%u (the context is intact; not a quarantine count; gpud logs the stream: 'virgl submit2 rejected')\n",
                       c->id, n, status, c->vs.cmd_bytes, c->vs.pos);
        return GPU_VIRGL_SUBMIT_REJECTED;
    }
    if (c->renderer_status_failures == 0)
        GPU_RT_DUMP("first-refusal", c->id);
    if (c->renderer_status_failures == 0)
        lkl_printf("ps5: gpu virgl first refusal id=%u errno=%u split state: stream_bytes=%u parsed=%u sent=%u coalesced_jobs=%u (gpud logs the rejected stream: 'virgl submit2 rejected')\n",
                   c->id, status, c->vs.cmd_bytes, c->vs.pos, c->vs.sent_bytes, 1u + c->vs.nmore);
    if (c->renderer_status_failures < 4u)
        c->renderer_status_failures++;
    if (c->renderer_status_failures == 4u && !c->renderer_error) {
        c->renderer_error = 1;
        GSS_ADD(ctx_renderer_error, 1);
        lkl_printf("ps5: gpu virgl renderer quarantined id=%u consecutive=%u last_status=%u\n",
                   c->id, c->renderer_status_failures, status);
    }
    return GPU_VIRGL_SUBMIT_REJECTED;
}

/* Every one-way submit has an ordered result only on a capable server.
 * A renderer refusal stops this whole split stream without losing the socket.
 * The fence sequence is consumed by a submitted command even if vrend rejects
 * its contents, lest a later fence reuse the same value.
 * With asynchronous status enabled, `pending` transfers ownership to the
 * connection reactor until its ordered query is written and answered. */
static int
virgl_submit_next_d(struct gpu_dev *g, struct gpu_ctx *c,
                    const struct dev_iovec *seg, u32 nseg, struct vt_seg_cursor *cur,
                    u32 bytes, u32 sync_id, u64 sync_value, int *pending)
{
    u32 status;
    int e = vt_submit_next(g, &c->c, 0, seg, nseg, cur, bytes, sync_id, sync_value);

    if (pending != NULL)
        *pending = 0;
    if (e != 0)
        return e;
    if (sync_id != 0)
        c->rings[0].seq_sub = sync_value;
    if (!c->c.submit_status_supported)
        return 0;
    if (pending != NULL && __atomic_load_n(&gpu_async_status, __ATOMIC_RELAXED) != 0) {
        e = vt_fixed_start(g, &c->c, VT_CMD_SUBMIT_STATUS, NULL);
        if (e != 0)
            return e;
        vs_pending_set(g, c);
        *pending = 1;
        return 0;
    }
    e = vt_virgl_submit_status(g, &c->c, &status);
    if (status == 0 && e != 0)
        return e;
    return virgl_status_apply(g, c, status);
}

static int
virgl_submit_next(struct gpu_dev *g, struct gpu_ctx *c,
                  const struct dev_iovec *seg, u32 nseg, struct vt_seg_cursor *cur,
                  u32 bytes, u32 sync_id, u64 sync_value)
{
    return virgl_submit_next_d(g, c, seg, nseg, cur, bytes, sync_id, sync_value, NULL);
}

/* The split-stream walk over c->vs: everything the loop needs between calls lives there, so it can stop at a pending status (GPU_VIRGL_SUBMIT_PENDING, vs->resume says where it goes on) and be
 * entered again once the reply was applied.  The staging push / pull sites keep their blocking status replies (the server answers them at once) and stop the stream at their fence wait
 * (virgl_stage_wait: VSR_AFTER_STAGE). */
static int virgl_submit_stream(struct gpu_dev *g, struct gpu_ctx *c);

/* The transfer that ends at vs->pos is not done: the job of the submit it belongs to. */
static void
submit_left_out(struct gpu_vsub *vs)
{
    u32 k, end = 0;

    for (k = 0; k <= vs->nmore; k++) {
        struct vgpu_cmd_submit sc;

        if (jr(k == 0 ? vs->job : vs->more[k - 1], 0, &sc, sizeof(sc)) == sizeof(sc))
            end += sc.size;
        if (vs->pos <= end)
            break;
    }
    vs->left_out |= 1u << k;
}

/* A socket that does not take the stream (or a staging answer that is not there yet) holds back this context only. */
static int
virgl_submit_run(struct gpu_dev *g, struct gpu_ctx *c)
{
    struct gpu_hold h;
    int e;

    gpu_hold_begin(g, &h, &c->c, c, c->vs.job);
    e = virgl_submit_stream(g, c);
    gpu_hold_end(g, &h);
    return e;
}

static int
virgl_submit_stream(struct gpu_dev *g, struct gpu_ctx *c)
{
    struct gpu_vsub *vs = &c->vs;
    const struct dev_iovec *seg = vs->seg;
    const u32 nseg = vs->nseg, cmd_bytes = vs->cmd_bytes;
    u32 header, v[14], status;
    struct gpu_res *want;
    int e, pend;

    if (vs->resume == VSR_AFTER_FINAL) {
        vs->resume = VSR_NONE;
        return 0;
    }
    if (vs->resume == VSR_HOLD)                             /* the bytes before an unbacked transfer went out: the transfer is parsed again (held, or sent when it has backing now) */
        vs->resume = VSR_NONE;
    if (vs->resume == VSR_AFTER_SKIP) {                     /* the bytes before a left-out transfer went out; now step the sent cursor over the transfer itself */
        vs->resume = VSR_NONE;
        e = virgl_stream_take(seg, nseg, &vs->sent, NULL, vs->skip_bytes);
        if (e != 0)
            return e;
        vs->sent_bytes = vs->pos;
    }
    if (vs->resume == VSR_AFTER_STAGE) {                    /* the staged transfer ran: the server's staging pages go back (TO_HOST), or its bytes come to the guest (FROM_HOST) */
        struct gpu_res *r = res_find(g, vs->stage_res);

        vs->resume = VSR_NONE;
        if (r == NULL) {
            VT_TRACE_FAIL(&c->c, "staging/resource-gone", GB_EINVAL);
            return GB_EINVAL;
        }
        if (vs->stage_dir == VIRGL_STREAM_TO_HOST) {
            status = 0;
            e = vt_virgl_stage_release(g, &c->c, r->id, vs->stage_x.offset, vs->stage_l.bytes, &status);
            if (e == 0 && status != 0)
                e = GB_EPROTO;
        } else {
            e = virgl_stream_pull(g, c, r, &vs->stage_x, &vs->stage_l);
        }
        if (e != 0)
            return e;
        vs->sent_bytes = vs->pos;
    }
    while (vs->pos < cmd_bytes) {
        const struct vt_seg_cursor at = vs->parse;
        u32 n, i, before, opcode, direction;

        e = virgl_stream_take(seg, nseg, &vs->parse, &header, 4);
        if (e != 0)
            return e;
        vs->pos += 4;
        n = header >> 16;
        if (n > (cmd_bytes - vs->pos) / 4u) {
            VT_TRACE_FAIL(&c->c, "submit/stream-length", GB_EINVAL);
            return GB_EINVAL;
        }
        opcode = header & 0xffu;
        if (opcode != VIRGL_STREAM_TRANSFER3D &&
            opcode != VIRGL_STREAM_COPY_TRANSFER3D) {
            e = virgl_stream_take(seg, nseg, &vs->parse, NULL, n * 4u);
            if (e != 0)
                return e;
            vs->pos += n * 4u;
            continue;
        }
        if ((opcode == VIRGL_STREAM_TRANSFER3D ? n != 13u : n != 14u) ||
            (header & 0xff00u) != 0) {
            VT_TRACE_FAIL(&c->c, "submit/transfer-opcode-or-length", GB_EINVAL);
            return GB_EINVAL;
        }
        for (i = 0; i < n; i++) {
            e = virgl_stream_take(seg, nseg, &vs->parse, &v[i], 4);
            if (e != 0)
                return e;
        }
        vs->pos += n * 4u;
        want = virgl_transfer_unbacked(g, opcode, v);
        if (vs->hold_skip || (want != NULL && virgl_backing_given_up(g, vs, want))) {
            /* No backing will come for this transfer's resource: only this one command is left out (never sent: the commands before and after it go out unchanged and in order; failing the
             * whole stream would drop the object creations around it, and vrend latches the first context error for the session).  Its submit is answered OUT_OF_MEMORY. */
            const u32 skip = (n + 1u) * 4u, before2 = vs->pos - vs->sent_bytes - skip;

            vs->hold_skip = 0;
            submit_left_out(vs);
            if (before2 != 0) {
                e = virgl_submit_next_d(g, c, seg, nseg, &vs->sent, before2, 0, 0, &pend);
                if (e != 0)
                    return e;
                if (pend) {
                    vs->skip_bytes = skip;
                    vs->resume = VSR_AFTER_SKIP;
                    return GPU_VIRGL_SUBMIT_PENDING;
                }
            }
            e = virgl_stream_take(seg, nseg, &vs->sent, NULL, skip);
            if (e != 0)
                return e;
            vs->sent_bytes = vs->pos;
            continue;
        }
        if (want != NULL) {
            /* The resource has no CPU backing yet (the guest gives it on first use): the commands before the transfer go out, the stream is held at the transfer (never dropped). */
            const u32 before2 = vs->pos - (n + 1u) * 4u - vs->sent_bytes;

            vs->parse = at;
            vs->pos -= (n + 1u) * 4u;
            if (before2 != 0) {
                e = virgl_submit_next_d(g, c, seg, nseg, &vs->sent, before2, 0, 0, &pend);
                if (e != 0)
                    return e;
                vs->sent_bytes = vs->pos;
                if (pend) {
                    vs->resume = VSR_HOLD;
                    return GPU_VIRGL_SUBMIT_PENDING;
                }
                continue;                                   /* the send may have given the device away: the transfer is parsed again (its backing may be there now) */
            }
            return virgl_hold(g, c, want);
        }
        {
            struct gpu_res *r;
            struct vgpu_xfer_3d x;
            struct vt_virgl_layout layout;

            e = opcode == VIRGL_STREAM_TRANSFER3D ?
                virgl_stream_layout(g, c, v, &r, &x, &layout) :
                virgl_copy_layout(g, c, v, &r, &x, &layout, &direction);
            if (e != 0)
                return e;
            if (opcode == VIRGL_STREAM_TRANSFER3D)
                direction = v[12];
            before = vs->pos - vs->sent_bytes - (n + 1u) * 4u;
            if (r->inplace) {
                /* The server's iov IS the guest pages: the transfer reads or writes them when vrend runs the command, and nothing is copied or waited for here, so the stream is NOT split at it: its bytes stay
                 * in the pending part and go out with the commands around them in ONE submit (one SUBMIT_CMD2 + one status per stream instead of one per transfer).  The layout was validated above. */
                (void)before;
                continue;
            } else if (direction == VIRGL_STREAM_TO_HOST) {
                if (before != 0) {
                    e = virgl_submit_next(g, c, seg, nseg, &vs->sent, before, 0, 0);
                    if (e != 0)
                        return e;
                }
                status = 0;
                e = vt_virgl_stage_push(g, &c->c, r, x.offset, layout.bytes, &status);
                if (e != 0 || status != 0) {
                    if (e == 0)
                        VT_TRACE_FAIL(&c->c, "staging-push/server-status", (int)status);
                    return e != 0 ? e : GB_EPROTO;
                }
                /* The staging pages remain live until vrend has consumed
                 * them.  Fence the transfer before asking the server to
                 * release its anonymous pages, then leave later commands
                 * and the guest's final fence in their original order. */
                {
                    struct gpu_ring *ring = &c->rings[0];
                    u64 value;

                    if (ring->sync_id == 0) {
                        e = vt_sync_create(g, &c->c, &ring->sync_id);
                        if (e != 0)
                            return e;
                    }
                    if (ring->seq_sub == ~(u64)0)
                        return GB_EINVAL;
                    value = ring->seq_sub + 1u;
                    e = virgl_submit_next(g, c, seg, nseg, &vs->sent,
                                          (n + 1u) * 4u, ring->sync_id, value);
                    if (e == 0)
                        return virgl_stage_wait(g, c, ring->sync_id, value, r->id, direction, &x, &layout);
                }
            } else {
                struct gpu_ring *ring = &c->rings[0];
                u64 value;

                if (ring->sync_id == 0) {
                    e = vt_sync_create(g, &c->c, &ring->sync_id);
                    if (e != 0)
                        return e;
                }
                if (ring->seq_sub == ~(u64)0) {
                    VT_TRACE_FAIL(&c->c, "submit/sync-sequence-overflow", GB_EINVAL);
                    return GB_EINVAL;
                }
                value = ring->seq_sub + 1u;
                e = virgl_submit_next(g, c, seg, nseg, &vs->sent,
                                      before + (n + 1u) * 4u, ring->sync_id, value);
                if (e == 0)
                    return virgl_stage_wait(g, c, ring->sync_id, value, r->id, direction, &x, &layout);
            }
            if (e != 0)
                return e;
            vs->sent_bytes = vs->pos;
        }
    }
    if (vs->sync_id != 0)
        vs->sync_value = c->rings[0].seq_sub + vs->nfence;                 /* nfence = 1 for one fenced stream; a coalesced submit carries the fences of every fenced job in it */
    e = virgl_submit_next_d(g, c, seg, nseg, &vs->sent,
                            cmd_bytes - vs->sent_bytes, vs->sync_id, vs->sync_value, &pend);
    if (e == 0 && pend) {
        vs->resume = VSR_AFTER_FINAL;
        return GPU_VIRGL_SUBMIT_PENDING;
    }
    return e;
}
