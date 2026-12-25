/*
 * dev_gpu_scanout.c - the 2D / scanout half of the virtio-gpu device (plan docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.20, contracts in dev_gpu.h and below).
 * Commands, presenter buffers, completion and fence ordering run on lkl-gpu, never on the LKL CPU lease.  Only the independent vtest GET and its private staging
 * buffer run on lkl-gpu's dedicated scanout-readback executor.
 *
 * COMMANDS (num_scanouts == 1 iff lkl_gpu_cfg.scanout_w != 0; scanout 0 is the only one):
 *   GET_DISPLAY_INFO (dev_gpu.c)  pmodes[0] = {0, 0, cfg_w, cfg_h, enabled = the presenter is connected}.
 *   RESOURCE_CREATE_2D            B8G8R8X8_UNORM / B8G8R8A8_UNORM only, 1..8192 per side; the id must be new in the shared id space (blobs and 2D resources).  stride = 4 * width.
 *   RESOURCE_ATTACH_BACKING       1..GPU_BACKING_MAX entries (addr, len) inside LKL RAM; one attach per resource until DETACH_BACKING.  The entries are walked when a frame is
 *                                 copied; LKL pages are never given to anyone else.
 *   TRANSFER_TO_HOST_2D           validated only (rect inside the resource, offset == y * stride + x * 4 as every Linux driver sends it, the span inside the backing, a backing
 *                                 exists).  The pixels are NOT copied here: the guest's backing is the resource, and RESOURCE_FLUSH reads the damaged rectangle from it.  (A guest that
 *                                 rewrites the backing between its transfer and its flush shows the newer pixels: stock drivers wait for the flip event first.)
 *   SET_SCANOUT                   scanout_id 0; resource 0 unbinds; otherwise the rect inside the resource becomes the surface size, regardless of the advertised
 *                                 mode or the resource's full size; a size change resizes the presenter's buffers (every held flush completes first).
 *   SET_SCANOUT_BLOB              scanout 0; a Venus blob (guest pages, or a host SHM object) is exported as a pinned sampled image; any failed export refuses the bind, and no path copies blob rows.
 *   RESOURCE_FLUSH                a flush of the bound resource that intersects the scanout rect queues behind the frame in flight: all queued flushes merge into ONE frame (damage = their
 *                                 union) that is presented when the previous frame's callback arrived and a buffer is free; every merged flush completes at that frame's callback (fenced
 *                                 flushes: the fence signals then; the driver's page-flip event follows, kernel patch L4). A presenter that misses the callback cannot hold a flush beyond
 *                                 eight advertised frame periods: it completes with an error, never pretending that an unshown frame was presented. A flush waiting for a GPU writer fence
 *                                 is exempt: the writer, not a missing presenter callback, gates it, so a hung writer can still reach DRM's ten-second commit timeout.
 *                                 A flush of another resource, or one that misses the scanout, completes at once. While the presenter is disconnected nothing is held.
 *   UPDATE_CURSOR / MOVE_CURSOR   cursorq; a 64x64 (or smaller) ARGB image is read from the backing at UPDATE time; nothing is answered.
 *   fenced order                  fences without ring info are one dma-fence timeline: the driver signals every smaller fence when a larger one arrives.  A fenced command that would
 *                                 complete while an EARLIER fenced flush still waits is held behind it (sc_defer_fenced); ring fences (Venus contexts) are unaffected.
 *
 * FRAMES.  GPU_SC_NBUF buffers owned by the presenter, w * 4 bytes per row; one frame in flight; the buffer that is shown stays busy until the presenter releases it.  A buffer that missed
 * frames owes their damage (a bounding box per buffer, full after a resize or a change of the source resource) and gets it copied together with the new frame's damage.
 *
 * PRESENTERS.  struct gpu_pres_ops: this file implements the headless one (buffers in core memory, a frame callback every 1000/hz ms, optional crc of every frame in
 * gpu_st.sc_crc); the Wayland surface client of plan 3.20 plugs in through the same ops.
 */
#include "dev_gpu.h"
#include "lkl_ft.h"

#define KB (dev_kabi)

/* Wire sizes (virtio_gpu.h).  Not _Static_assert: the interface inventory (tools/bsd_iface_extract.py) catalogues every _Static_assert token of the sources. */
typedef char sc_wire_sizes_ok[(sizeof(struct vgpu_res_create_2d) == 40 && sizeof(struct vgpu_set_scanout) == 48 && sizeof(struct vgpu_res_flush) == 48 &&
                               sizeof(struct vgpu_xfer_2d) == 56 && sizeof(struct vgpu_attach_backing) == 32 && sizeof(struct vgpu_mem_entry) == 16 &&
                               sizeof(struct vgpu_update_cursor) == 56) ? 1 : -1];

u64
gpu_now_ns(void)
{
    struct { lkl_s64 sec, nsec; } ts;

    DK(nanouptime)(&ts);
    return (u64)ts.sec * 1000000000u + (u64)ts.nsec;
}

u64
gpu_now_ms(void)
{
    struct { lkl_s64 sec, nsec; } ts;

    DK(nanouptime)(&ts);
    return (u64)ts.sec * 1000u + (u64)ts.nsec / 1000000u;
}

#if LKL_TARGET_GPU_TIMELINE
u64
gpu_now_us(void)
{
    struct { lkl_s64 sec, nsec; } ts;

    DK(nanouptime)(&ts);
    return (u64)ts.sec * 1000000u + (u64)ts.nsec / 1000u;
}
#endif

/* ---- rectangles -------------------------------------------------------------------------------------------------------------------------------------- */

static int
rect_empty(const struct vgpu_rect *r)
{
    return r->w == 0 || r->h == 0;
}

static int
rect_inside(const struct vgpu_rect *r, u32 w, u32 h)
{
    return r->w != 0 && r->h != 0 && r->x <= w && r->w <= w - r->x && r->y <= h && r->h <= h - r->y;
}

static void
rect_union(struct vgpu_rect *a, const struct vgpu_rect *b)
{
    u32 x2, y2;

    if (rect_empty(b))
        return;
    if (rect_empty(a)) {
        *a = *b;
        return;
    }
    x2 = a->x + a->w > b->x + b->w ? a->x + a->w : b->x + b->w;
    y2 = a->y + a->h > b->y + b->h ? a->y + a->h : b->y + b->h;
    a->x = a->x < b->x ? a->x : b->x;
    a->y = a->y < b->y ? a->y : b->y;
    a->w = x2 - a->x;
    a->h = y2 - a->y;
}

/* a ∩ b, empty when disjoint */
static struct vgpu_rect
rect_clip(const struct vgpu_rect *a, const struct vgpu_rect *b)
{
    struct vgpu_rect o;
    u32 x1 = a->x > b->x ? a->x : b->x, y1 = a->y > b->y ? a->y : b->y;
    u32 x2 = a->x + a->w < b->x + b->w ? a->x + a->w : b->x + b->w;
    u32 y2 = a->y + a->h < b->y + b->h ? a->y + a->h : b->y + b->h;

    dev_memset(&o, 0, sizeof(o));
    if (x2 > x1 && y2 > y1) {
        o.x = x1;
        o.y = y1;
        o.w = x2 - x1;
        o.h = y2 - y1;
    }
    return o;
}

/* ---- resources ----------------------------------------------------------------------------------------------------------------------------------------- */

static struct gpu_res *
sc_res(struct gpu_dev *g, u32 id)
{
    struct gpu_res *r = gpu_res_find(g, id);

    return r != NULL && r->kind == GRK_2D ? r : NULL;
}

static int
id_taken(struct gpu_dev *g, u32 id)
{
    return gpu_res_id_taken(g, id);
}

static int sc_unbind_if(struct gpu_dev *g, u32 id);
static int sc_prepare_size(struct gpu_dev *g, u32 w, u32 h);

/* A blob resource (SET_SCANOUT_BLOB / its flushes); the 2D table lookup above skips them. */
static struct gpu_res *
sc_blob_res(struct gpu_dev *g, u32 id)
{
    struct gpu_res *r = gpu_res_find(g, id);

    return r != NULL && r->kind == GRK_BLOB ? r : NULL;
}

static void sc_zc_res_gone(struct gpu_dev *g, u32 res, int tell_server);

void
sc_free_res(struct gpu_dev *g, struct gpu_res *r)
{
    sc_zc_res_gone(g, r->id, 0);             /* any server aliases were already retired */
    if (sc_unbind_if(g, r->id))
        sc_rb_retire(g);                     /* the bound resource is destroyed: nothing shows any more, the readback connection ends (a later bind makes one) */
    dev_free(r->ents);
    gpu_res_put(g, r);
    dev_memset(r, 0, sizeof(*r));
    r->fd = -1;
}

void
bk_init(struct bk_cur *c, const struct gpu_res *r)
{
    c->r = r;
    c->i = 0;
    c->start = 0;
}

/* Copy len bytes from backing offset off; 0, or -1 when the range is not inside the backing. */
static int
bk_read(struct bk_cur *c, u64 off, u8 *dst, u64 len)
{
    const struct gpu_res *r = c->r;

    if (off > r->backing_bytes || len > r->backing_bytes - off)
        return -1;
    while (off < c->start && c->i > 0) {
        c->i--;
        c->start -= r->ents[c->i].length;
    }
    while (c->i < r->nents && off >= c->start + r->ents[c->i].length) {
        c->start += r->ents[c->i].length;
        c->i++;
    }
    while (len != 0) {
        u64 in, take;
        const struct vgpu_mem_entry *e;

        if (c->i >= r->nents)
            return -1;
        e = &r->ents[c->i];
        in = off - c->start;
        take = e->length - in;
        if (take > len)
            take = len;
        dev_memcpy(dst, (const u8 *)(unsigned long)e->addr + in, (unsigned long)take);
        dst += take;
        off += take;
        len -= take;
        if (len != 0) {
            c->start += e->length;
            c->i++;
        }
    }
    return 0;
}

/* A GET advances one cursor across successive live rows.  The caller
 * bounds its whole transfer first; each row still checks its own span. */
int
bk_write(struct bk_cur *c, u64 off, const u8 *src, u64 len)
{
    const struct gpu_res *r = c->r;

    if (off > r->backing_bytes || len > r->backing_bytes - off)
        return -1;
    while (off < c->start && c->i > 0) {
        c->i--;
        c->start -= r->ents[c->i].length;
    }
    while (c->i < r->nents && off >= c->start + r->ents[c->i].length) {
        c->start += r->ents[c->i].length;
        c->i++;
    }
    while (len != 0) {
        u64 in, take;
        const struct vgpu_mem_entry *e;

        if (c->i >= r->nents)
            return -1;
        e = &r->ents[c->i];
        in = off - c->start;
        take = e->length - in;
        if (take > len)
            take = len;
        dev_memcpy((u8 *)(unsigned long)e->addr + in, src, (unsigned long)take);
        src += take;
        off += take;
        len -= take;
        if (len != 0) {
            c->start += e->length;
            c->i++;
        }
    }
    return 0;
}

/* The host-3D transfer path uses the same checked guest backing map as 2D.
 * A GET writes only live pixel rows; neither stride padding nor uninitialized
 * bytes from a renderer are ever copied into guest RAM. */
int
sc_backing_copy(const struct gpu_res *r, u64 off, void *data, u32 bytes, int write_guest)
{
    struct bk_cur c;

    bk_init(&c, r);
    return write_guest ? bk_write(&c, off, data, bytes) :
                         bk_read(&c, off, data, bytes);
}

static int
ram_ok(u64 addr, u64 len)
{
    u64 base = (u64)lkl_host_ram_base(), size = (u64)lkl_host_ram_size();

    return base != 0 && len != 0 && addr >= base && addr - base <= size && len <= size - (addr - base);
}

/* ---- the flush pipeline -------------------------------------------------------------------------------------------------------------------------------- */

#if LKL_PF
/* Gate intervals follow the head of the merging flush FIFO. Independent
 * bits may overlap (readback and a previous frame can both block launch). */
static void
sc_pf_gates(struct gpu_scanout *sc, u32 mask)
{
    u64 now = gpu_pf_stamp();
    u64 job = sc->wait_head != NULL ? sc->wait_head->pf_id : 0;

    if (sc->pf_gate_job != job) {
        for (u32 i = 0; now && i < 5; ++i)
            if (sc->pf_gates & (1u << i))
                lkl_pf_rec(GPU_FRAME_GATE, gpu_pf_tid(), gpu_pf_start(sc->pf_gate_at[i], now),
                           now, sc->pf_gate_job, 1u << i, sc->pf_gate_resource);
        sc->pf_gates = 0;
    }
    for (u32 i = 0; i < 5; ++i) {
        u32 bit = 1u << i;

        if ((mask & bit) && !(sc->pf_gates & bit)) {
            sc->pf_gate_at[i] = now;
            if (now)
                GPU_PF_REC(GPU_FRAME_GATE_BEGIN, now, job, bit, sc->bound);
        } else if (now && !(mask & bit) && (sc->pf_gates & bit))
            lkl_pf_rec(GPU_FRAME_GATE, gpu_pf_tid(), gpu_pf_start(sc->pf_gate_at[i], now),
                       now, sc->pf_gate_job, bit, sc->pf_gate_resource);
    }
    sc->pf_gate_job = job;
    sc->pf_gates = mask;
    sc->pf_gate_resource = sc->bound;
}

static void
sc_pf_launch(struct gpu_scanout *sc, u32 route, u32 seq)
{
    struct gpu_job *j = sc->wait_head;
    u64 now = gpu_pf_stamp();
    u64 id = j->pf_frame != 0 ? j->pf_frame : ++sc->pf_next_frame;

    sc_pf_gates(sc, 0);
    sc->pf_frame = id;
    if (now)
        GPU_PF_REC(GPU_FRAME_LAUNCH, now, id, gpu_pf_pair(sc->bound, route), seq);
    for (; j != NULL; j = j->snext) {
        j->pf_frame = id;
        if (now)
            GPU_PF_REC(GPU_FRAME_MEMBER, now, id, j->pf_id, j->hdr.fence_id);
        gpu_pf_wait_begin(j, GPF_WAIT_FRAME_RESULT, id, now);
    }
}

static void
sc_pf_end(struct gpu_scanout *sc, u32 stage)
{
    if (!sc->pf_frame)
        return;
    GPU_PF_POINT(GPU_FRAME_STAGE, sc->pf_frame, stage, 0);
    sc->pf_frame = 0;
}
#endif

/* The guest kernel's flip (flush) fence is on the device-wide dma-fence context in older guests (no ring info): every later fenced answer of that context is held behind it (the driver signals every smaller fence of the
 * context).  With ring info (INFO_RING_IDX: the flush fence has its OWN context, docs/PS5_FENCE_TIMELINES.md) the flush is a timeline of its own: it is answered when its frame was shown and holds nothing. */
static int
sc_flush_on_tl0(const struct gpu_job *j)
{
    return (j->hdr.flags & VGPU_FLAG_FENCE) && !(j->hdr.flags & VGPU_FLAG_INFO_RING_IDX);
}

static void tl0_append(struct gpu_scanout *sc, struct gpu_job *j);

void
sc_tl0_forget(struct gpu_dev *g, struct gpu_job *j)
{
    struct gpu_scanout *sc = &g->sc;
    struct gpu_job **pp = &sc->tl0_head, *prev = NULL;

    while (*pp != NULL && *pp != j) {
        prev = *pp;
        pp = &(*pp)->tnext;
    }
    if (*pp == j) {
        *pp = j->tnext;
        if (sc->tl0_tail == j)
            sc->tl0_tail = prev;
    }
    j->tnext = NULL;
    j->tl0_in = 0;
}

void
sc_flush_enter_tl0(struct gpu_dev *g, struct gpu_job *j)
{
    if (!j->tl0_in && sc_flush_on_tl0(j)) {
        j->tl0_in = 1;
        j->tl0_ready = 0;
        j->resp_type = VGPU_RESP_OK_NODATA;
        j->plen = 0;
        tl0_append(&g->sc, j);
    }
}

static void
tl0_drain(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;
    struct gpu_job *j;

    while ((j = sc->tl0_head) != NULL && j->tl0_ready) {
        sc->tl0_head = j->tnext;
        if (sc->tl0_head == NULL)
            sc->tl0_tail = NULL;
        j->tnext = NULL;
        j->tl0_in = 0;
        job_resp(g, j, j->resp_type, j->payload, j->plen);
    }
}

static void
tl0_append(struct gpu_scanout *sc, struct gpu_job *j)
{
    j->tnext = NULL;
    if (sc->tl0_tail != NULL)
        sc->tl0_tail->tnext = j;
    else
        sc->tl0_head = j;
    sc->tl0_tail = j;
}

int
sc_defer_fenced(struct gpu_dev *g, struct gpu_job *j, u32 type, const void *payload, u32 plen)
{
    struct gpu_scanout *sc = &g->sc;

    if (j->tl0_in) {                                 /* a parked flush that is answered before it ran (rejected): it answers from its place in the list */
        j->resp_type = type;
        j->plen = plen;
        if (plen != 0)
            dev_memcpy(j->payload, payload, plen);
        GPU_PF_DO(if (sc->tl0_head != NULL && sc->tl0_head != j)
            GPU_PF_WAIT(j, GPF_WAIT_TL0_ORDER, sc->tl0_head->pf_id));
        j->tl0_ready = 1;
        tl0_drain(g);
        return 1;
    }
    if (sc->tl0_head == NULL)
        return 0;
    j->resp_type = type;
    j->plen = plen;
    if (plen != 0)
        dev_memcpy(j->payload, payload, plen);
    j->tl0_ready = 1;
    GPU_PF_WAIT(j, GPF_WAIT_TL0_ORDER, sc->tl0_head->pf_id);
    tl0_append(sc, j);
    return 1;
}

/* A flush finished (shown, dropped or abandoned): answer it. */
static void
flush_complete(struct gpu_dev *g, struct gpu_job *j)
{
    gpu_ft_job(g, j, GFT_DONE, 0);
    GPIPE_RESULT(j);
    GPU_PF_RESULT(j, j->resp_type);
    if (j->tl0_ready == 0 && sc_flush_on_tl0(j)) {                     /* a fenced flush of the device-wide timeline sits in the timeline list */
        GPU_PF_DO(if (g->sc.tl0_head != NULL && g->sc.tl0_head != j)
            GPU_PF_WAIT(j, GPF_WAIT_TL0_ORDER, g->sc.tl0_head->pf_id));
        j->tl0_ready = 1;
        tl0_drain(g);
    } else {
        job_resp(g, j, j->resp_type, NULL, 0);
    }
}

static void
list_complete(struct gpu_dev *g, struct gpu_job **head, struct gpu_job **tail)
{
    struct gpu_job *j = *head;

    *head = *tail = NULL;
    while (j != NULL) {
        struct gpu_job *n = j->snext;

        j->snext = NULL;
        flush_complete(g, j);
        j = n;
    }
}

/* Every held flush completes (the scanout changes, the presenter is gone, or the device stops). */
static void
sc_complete_all(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;

    GPU_PF_DO(sc_pf_gates(sc, 0); sc_pf_end(sc, GPF_FRAME_DROP));
    list_complete(g, &sc->infl_head, &sc->infl_tail);
    list_complete(g, &sc->rb_head, &sc->rb_tail);
    list_complete(g, &sc->wait_head, &sc->wait_tail);
    dev_memset(&sc->wait_dmg, 0, sizeof(sc->wait_dmg));
    GPIPE_NOTE(GPN_DROPPED);
    sc->rb_epoch++;                             /* invalidate a detached frame without touching its socket/buffer */
    sc->wait_writers = 0;
    sc->wait_due_ms = 0;
    sc->infl_due_ms = 0;
    sc->guest_fallback = 0;
}

static u64
hash_frame(const u8 *p, u64 bytes)
{
    const u64 *w = (const u64 *)(const void *)p;
    u64 h = 0xcbf29ce484222325ull, i, n = bytes / 8;

    for (i = 0; i < n; i++) {
        h = (h ^ w[i]) * 0x100000001b3ull;
        h ^= h >> 29;
    }
    return h;
}

static void
sc_reset_buffers(struct gpu_scanout *sc)
{
    u32 i;

    for (i = 0; i < GPU_SC_NBUF; i++) {
        sc->busy[i] = 0;
        sc->rel_early[i] = 0;
        sc->owed_full[i] = 1;
        dev_memset(&sc->owed[i], 0, sizeof(sc->owed[i]));
    }
    sc->shown = -1;
    sc->infl_due_ms = 0;
    sc->infl_idx = -1;
    sc->last_src = 0;
}

/* The anchor's socket is not the writer's socket: SUBMIT_CMD2's reply is not
 * a cross-context GPU barrier.  Sequence snapshots are taken at FLUSH time,
 * so a later submit cannot delay a frame that the submitter may be waiting
 * for.  This worker never blocks on the writer's doorbell. */
static int
sc_wait_writers(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;
    u32 i;

    if (!sc->wait_writers)
        return 0;
    for (i = 0; i < GPU_CTX_TABLE; i++) {
        struct gpu_ctx *c = &g->ctx[i];
        u64 seq = sc->wait_writer_seq[i];

        if (seq == 0)
            continue;
        if (c->gen != sc->wait_writer_gen[i] || c->state != GC_LIVE ||
            c->rings == NULL) {
            struct gpu_res *r = sc_res(g, sc->bound);
            struct gpu_job *j;
            sc->wait_writers = 0;
            if (r != NULL && r->nents != 0) {
                sc->guest_fallback = 1;             /* a dumb buffer still has safe CPU pixels */
                return 0;
            }
            for (j = sc->wait_head; j != NULL; j = j->snext)
                j->resp_type = VGPU_RESP_ERR_UNSPEC;
            list_complete(g, &sc->wait_head, &sc->wait_tail);
            dev_memset(&sc->wait_dmg, 0, sizeof(sc->wait_dmg));
            return 1;
        }
        if (c->vs.job != NULL && c->vs.fenced && c->vs.ring == 0 && c->vs.sync_value <= seq)
            return 1;                                       /* the writer's stream is still in flight (status pending): its fence is not in the ring yet */
        if (c->rings[0].head != NULL && c->rings[0].head->seq <= seq)
            return 1;
    }
    sc->wait_writers = 0;
    return 0;
}

/* vtest returns the resource's native four-byte texels.  The presenter is
 * little-endian B,G,R,A/X; normalize other legal virtio formats only on the
 * readback path.  Two common BGRA formats stay a single row copy. */
static void
sc_copy_pixel_row(u8 *dst, const u8 *src, u32 width, u32 fmt)
{
    u32 x;

    if (fmt == VGPU_FMT_B8G8R8A8_UNORM || fmt == VGPU_FMT_B8G8R8X8_UNORM) {
        dev_memcpy(dst, src, width * 4u);
        return;
    }
    for (x = 0; x < width; x++, src += 4, dst += 4) {
        switch (fmt) {
        case VGPU_FMT_A8R8G8B8_UNORM:
        case VGPU_FMT_X8R8G8B8_UNORM:
            dst[0] = src[3]; dst[1] = src[2]; dst[2] = src[1];
            dst[3] = fmt == VGPU_FMT_A8R8G8B8_UNORM ? src[0] : 255;
            break;
        case VGPU_FMT_R8G8B8A8_UNORM:
        case VGPU_FMT_R8G8B8X8_UNORM:
            dst[0] = src[2]; dst[1] = src[1]; dst[2] = src[0];
            dst[3] = fmt == VGPU_FMT_R8G8B8A8_UNORM ? src[3] : 255;
            break;
        default:                                   /* X8B8G8R8 / A8B8G8R8 */
            dst[0] = src[1]; dst[1] = src[2]; dst[2] = src[3];
            dst[3] = fmt == VGPU_FMT_A8B8G8R8_UNORM ? src[0] : 255;
            break;
        }
    }
}

static int
sc_rb_frame(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;
    struct vgpu_xfer_3d *cmd = &sc->rb_cmd;
    int e = 0;

    if (sc->rb_connect)
        e = gpu_virgl_readback_connect(g, &sc->rb_conn);
    if (e == 0)
        e = gpu_virgl_readback_attach(g, sc->rb_res, &sc->rb_conn);
    if (e == 0)
        e = vt_virgl_xfer(g, &sc->rb_conn, cmd, sc->rb_res, sc->rb_pixels, cmd->box.w * cmd->box.h * 4u, 1);
    if (e == 0)
        e = vt_res_unref(g, &sc->rb_conn, sc->rb_res);   /* the connection and its context stay; the next frame's ATTACH_GLOBAL follows in order */
    return e;
}

/* The readback executor owns only its vtest connection and private pixels.
 * The worker owns all jobs, resources, presenter buffers, and frame callbacks.
 * The server's ATTACH_GLOBAL reference was acquired before publication. */
static void
sc_readback_main(void *arg)
{
    struct gpu_dev *g = arg;
    struct gpu_scanout *sc = &g->sc;

    for (;;) {
        GPU_PF_DO(lkl_pf_thread_cpu_tick(LKL_PF_NATIVE_GPU_READBACK));
        u32 seen = __atomic_load_n(&sc->rb_kick, __ATOMIC_ACQUIRE);

        if (__atomic_load_n(&sc->rb_stop, __ATOMIC_ACQUIRE))
            break;
        if (__atomic_load_n(&sc->rb_state, __ATOMIC_ACQUIRE) == 1) {
            struct vgpu_xfer_3d *cmd = &sc->rb_cmd;

            GTL(GTL_RB_BEGIN, 0);
            GPIPE_EV(GPE_RB_BEGIN);
            GPU_PF_POINT(GPU_FRAME_STAGE, sc->pf_rb_frame, GPF_FRAME_RB_BEGIN,
                         (u64)cmd->box.w * cmd->box.h * 4u);
            sc->rb_error = sc_rb_frame(g);
            GTL(GTL_RB_END, 0);
            GPIPE_EV(GPE_RB_END);
            GPU_PF_POINT(GPU_FRAME_STAGE, sc->pf_rb_frame, GPF_FRAME_RB_END, (u32)sc->rb_error);
            __atomic_store_n(&sc->rb_state, 2, __ATOMIC_RELEASE);
            __atomic_add_fetch(&g->kick, 1, __ATOMIC_SEQ_CST);
            lkl_host_wake(&g->kick);
            continue;
        }
        (void)lkl_host_wait_ms_teardown(&sc->rb_kick, seen, GPU_IDLE_MS);
    }
}

static void sc_pump(struct gpu_dev *g);

/* One line: how many of the animating and of the late frames each context submitted in, busiest first; then start again. */
static void
sc_frame_late_line(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;
    u32 id[GPU_LATE_TOP] = { 0 }, late[GPU_LATE_TOP] = { 0 }, anim[GPU_LATE_TOP] = { 0 }, ci, k, m;

    for (ci = 0; ci < GPU_CTX_TABLE; ci++) {
        struct gpu_ctx *c = &g->ctx[ci];

        if (c->state == 0 || !c->anim_frames)
            continue;
        for (k = 0; k < GPU_LATE_TOP && anim[k] >= c->anim_frames; k++)
            ;
        if (k < GPU_LATE_TOP) {
            for (m = GPU_LATE_TOP - 1; m > k; m--) {
                id[m] = id[m - 1];
                late[m] = late[m - 1];
                anim[m] = anim[m - 1];
            }
            id[k] = c->id;
            late[k] = c->late_frames;
            anim[k] = c->anim_frames;
        }
        c->anim_frames = c->late_frames = 0;
    }
    lkl_printf("ps5: frame-late animating=%u late=%u nobody=%u ctx=%u:%u/%u,%u:%u/%u,%u:%u/%u,%u:%u/%u,%u:%u/%u,%u:%u/%u\n",
               sc->gap.animating, sc->gap.late, sc->gap.nobody, id[0], late[0], anim[0], id[1], late[1], anim[1],
               id[2], late[2], anim[2], id[3], late[3], anim[3], id[4], late[4], anim[4], id[5], late[5], anim[5]);
    sc->gap.animating = sc->gap.late = sc->gap.nobody = 0;
}

/* A presented frame's part in the late-frame counts (gpu_frame_gap.h). */
static void
sc_frame_late(struct gpu_dev *g, u64 now)
{
    struct gpu_scanout *sc = &g->sc;
    const u32 pace = gpu_frame_gap_pace(&sc->gap, now);

    if (pace & GPU_FRAME_ANIMATING) {
        const u32 late = !!(pace & GPU_FRAME_LATE);
        u32 ci, drew = 0;

        for (ci = 0; ci < GPU_CTX_TABLE; ci++) {
            struct gpu_ctx *c = &g->ctx[ci];

            if (c->state == 0 || c->gap_epoch != sc->gap.epoch || !c->gap_submits)
                continue;
            c->anim_frames++;
            c->late_frames += late;
            drew = 1;
        }
        sc->gap.animating++;
        sc->gap.late += late;
        sc->gap.nobody += late && !drew;
    }
    if (gpu_frame_gap_late_due(&sc->gap, now))
        sc_frame_late_line(g);
}

/* A frame was presented: report the pause it ends, with who submitted GPU work during it (gpu_frame_gap.h). */
static void
sc_frame_gap(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;
    const u64 now = gpu_now_ms();

    sc_frame_late(g, now);
    const u32 ms = gpu_frame_gap_present(&sc->gap, now);

    if (ms) {
        u32 id[GPU_GAP_TOP] = { 0 }, n[GPU_GAP_TOP] = { 0 }, total = 0, ci, k, m;

        for (ci = 0; ci < GPU_CTX_TABLE; ci++) {
            const struct gpu_ctx *c = &g->ctx[ci];

            if (c->state == 0 || c->gap_epoch != sc->gap.epoch || !c->gap_submits)
                continue;
            total += c->gap_submits;
            for (k = 0; k < GPU_GAP_TOP && n[k] >= c->gap_submits; k++)
                ;
            if (k == GPU_GAP_TOP)
                continue;
            for (m = GPU_GAP_TOP - 1; m > k; m--) {
                id[m] = id[m - 1];
                n[m] = n[m - 1];
            }
            id[k] = c->id;
            n[k] = c->gap_submits;
        }
        lkl_printf("ps5: frame-gap ms=%u submits=%u ctx=%u:%u,%u:%u,%u:%u,%u:%u\n",
                   ms, total, id[0], n[0], id[1], n[1], id[2], n[2], id[3], n[3]);
    }
    sc->gap.epoch++;
}
static void sc_unbind(struct gpu_dev *g);

/* One frame of resource r is about to be read (worker only; rb_state == 0).  ONE vtest connection + virgl context serves every frame: only the resource reference (ATTACH_GLOBAL before
 * the GET, UNREF after it) is per frame.  A connection made under another anchor generation (the server was replaced) or a dead one is dropped and rebuilt; any failure closes it; it is also closed
 * when the scanout is disabled or the renderer anchor is lost (sc_rb_retire) and at sc_stop.  A connection + CONTEXT_INIT per frame (every earlier core) cost the server a vrend context per frame
 * that gpud never gave back (~8 MiB/s of the PS5 compositor's memory at 30 fps: the glmark2 death).  The server calls are all made by the readback thread (sc_rb_frame): none of them holds the
 * device. */
static int
sc_rb_prepare(struct gpu_dev *g, const struct gpu_res *r)
{
    struct gpu_scanout *sc = &g->sc;
    int e = gpu_virgl_readback_check(g, r);

    if (e != 0)
        return e;
    if (sc->rb_keep && (sc->rb_conn.fd < 0 || sc->rb_keep_gen != g->virgl_anchor_gen)) {
        vt_close(g, &sc->rb_conn);
        sc->rb_keep = 0;
    }
    sc->rb_connect = !sc->rb_keep;
    sc->rb_keep = 1;
    sc->rb_keep_gen = g->virgl_anchor_gen;
    sc->rb_close_after = 0;
    return 0;
}

/* The scanout stops showing 3D frames (disabled) or the renderer anchor went away: the persistent connection ends.  Idle: closed now.  A frame in flight still owns it: it is closed by
 * sc_readback_done after that frame's GET and UNREF. */
void
sc_rb_retire(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;

    if (!sc->rb_keep)
        return;
    if (__atomic_load_n(&sc->rb_state, __ATOMIC_ACQUIRE) == 0) {
        vt_close(g, &sc->rb_conn);
        sc->rb_keep = 0;
        sc->rb_close_after = 0;
    } else {
        sc->rb_close_after = 1;
    }
}

/* Worker-only commit.  The display timeline is not released here: the
 * presenter callback still retires infl_head, exactly as before. */
static void
sc_present(struct gpu_dev *g, int idx, const struct vgpu_rect *dmg,
           const struct vgpu_rect *copy, int readback)
{
    struct gpu_scanout *sc = &g->sc;
    u32 i;
    lkl_u64 ft;
    int ftp;
    GPU_PF_VAR(pf_frame, sc->pf_frame);

    GST_ADD(g, sc_copy_bytes, 4ull * copy->w * copy->h);
    __atomic_store_n(&gpu_st.sc_last_copy, (u64)(copy->x & 0xffff) | (u64)(copy->y & 0xffff) << 16 |
                     (u64)(copy->w & 0xffff) << 32 | (u64)(copy->h & 0xffff) << 48, __ATOMIC_RELAXED);
    GTL(GTL_COPY_DONE, 0);
    GPIPE_EV(GPE_COPY_DONE);
    GPU_PF_POINT(GPU_FRAME_STAGE, pf_frame, GPF_FRAME_COPY_DONE, 4ull * copy->w * copy->h);
    GTL(GTL_PR0, 0);
    GPIPE_EV(GPE_PR0);
    GPU_PF_POINT(GPU_FRAME_STAGE, pf_frame, GPF_FRAME_PRESENT_BEGIN, 0);
    ft = lkl_ft_tsc();
    ftp = sc->pres->present(sc, (u32)idx, copy);
    GTL(GTL_PR1, 0);
    GPU_PF_POINT(GPU_FRAME_STAGE, pf_frame, GPF_FRAME_PRESENT_RETURN, (u32)ftp);
    LKL_FT_END("gpu.present", ft); /* Wayland commit, whether sync or async readback */
    if (ftp != 0) {
        GPU_IO_ERR(g);
        GPU_PF_DO(sc_pf_end(sc, GPF_FRAME_DROP));
        GPIPE_NOTE(GPN_DROPPED);
        sc->owed_full[idx] = 1;
        if (readback)
            list_complete(g, &sc->rb_head, &sc->rb_tail);
        else {
            list_complete(g, &sc->wait_head, &sc->wait_tail);
            dev_memset(&sc->wait_dmg, 0, sizeof(sc->wait_dmg));
        }
        return;
    }
    GPIPE_PRESENTED();
    GST_ADD(g, sc_frames, 1);
    sc_frame_gap(g);
    sc->busy[idx] = 1;
    sc->owed_full[idx] = 0;
    dev_memset(&sc->owed[idx], 0, sizeof(sc->owed[idx]));
    for (i = 0; i < GPU_SC_NBUF; i++) {
        if ((int)i == idx || sc->owed_full[i])
            continue;
        if (sc->last_src != sc->bound)
            sc->owed_full[i] = 1;
        else
            rect_union(&sc->owed[i], dmg);
    }
    sc->last_src = sc->bound;
    if (readback) {
        sc->infl_head = sc->rb_head;
        sc->infl_tail = sc->rb_tail;
        sc->rb_head = sc->rb_tail = NULL;
    } else {
        sc->infl_head = sc->wait_head;
        sc->infl_tail = sc->wait_tail;
        sc->wait_head = sc->wait_tail = NULL;
        dev_memset(&sc->wait_dmg, 0, sizeof(sc->wait_dmg));
        sc->guest_fallback = 0;
        sc->wait_writers = 0;
    }
    sc->wait_due_ms = 0;
    sc->infl_due_ms = gpu_now_ms() + sc->pace_ms * GPU_SC_FRAME_WAIT_PERIODS;
    sc->infl_idx = idx;
    gpu_ft_list(g, sc->infl_head, GFT_PRESENT, 0);
}

void
sc_readback_done(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;
    struct gpu_res *r;
    int e, valid;
    u32 row;
    u8 *dst;

    if (__atomic_load_n(&sc->rb_state, __ATOMIC_ACQUIRE) != 2)
        return;
    GTL(GTL_PICK, 0);
    GPIPE_EV(GPE_PICK);
    GPU_PF_POINT(GPU_FRAME_STAGE, sc->pf_rb_frame, GPF_FRAME_PICKUP, 0);
    e = sc->rb_error;
    if (e != 0 || !sc->rb_keep || sc->rb_close_after) {
        vt_close(g, &sc->rb_conn);                /* a failed connect / GET / UNREF, or a retire that arrived while this frame was in flight: the connection ends (the server drops its references) */
        sc->rb_keep = 0;
        sc->rb_close_after = 0;
    }
    valid = sc->rb_frame_epoch == sc->rb_epoch && sc->connected &&
            sc->pres_up && sc->bound == sc->rb_res && sc->rb_head != NULL &&
            sc->w == sc->rb_width;
    r = valid ? gpu_res_find(g, sc->rb_res) : NULL;
    valid = valid && r != NULL && r->kind == sc->rb_kind;
    if (valid && r->ctx_gen != sc->rb_gen)
        e = GB_ECANCELED;                          /* a 2D mirror lost its renderer: use guest backing */
    gpu_trace_sc_readback(g, e ? 0 : sc->rb_cmd.box.w * sc->rb_cmd.box.h * 4u,
                          gpu_now_ms() - sc->rb_started_ms, e);
    __atomic_store_n(&sc->rb_state, 0, __ATOMIC_RELEASE);
    if (valid && e == 0 && g->virgl_anchor.fd >= 0 &&
        sc->rb_gen == g->virgl_anchor_gen) {
        dst = sc->pres->buf(sc, (u32)sc->rb_idx);
        GPU_PF_POINT(GPU_FRAME_STAGE, sc->pf_rb_frame, GPF_FRAME_COPY_BEGIN, 0);
        for (row = 0; row < sc->rb_copy.h; row++)
            sc_copy_pixel_row(dst + ((u64)(sc->rb_copy.y + row) * sc->w + sc->rb_copy.x) * 4,
                              sc->rb_pixels + (u64)(sc->rb_flip ? sc->rb_copy.h - 1 - row : row) * sc->rb_copy.w * 4,
                              sc->rb_copy.w, sc->rb_fmt);
        sc_present(g, sc->rb_idx, &sc->rb_damage, &sc->rb_copy, 1);
    } else if (valid) {
        GPU_IO_ERR(g);
        GPU_PF_POINT(GPU_FRAME_STAGE, sc->pf_rb_frame, GPF_FRAME_RB_FAIL, (u32)e);
        if (r->kind == GRK_2D && r->nents != 0) {
            struct bk_cur cur;
            u8 *line;
            int swap = sc->rb_fmt != VGPU_FMT_B8G8R8A8_UNORM &&
                       sc->rb_fmt != VGPU_FMT_B8G8R8X8_UNORM;

            if (swap && sc->virgl_tmp_bytes < sc->rb_copy.w * 4u) {
                u8 *tmp = dev_alloc(sc->rb_copy.w * 4u);

                if (tmp != NULL) {
                    dev_free(sc->virgl_tmp);
                    sc->virgl_tmp = tmp;
                    sc->virgl_tmp_bytes = sc->rb_copy.w * 4u;
                } else
                    valid = 0;
            }
            if (valid) {
                dst = sc->pres->buf(sc, (u32)sc->rb_idx);
                bk_init(&cur, r);
                GPU_PF_POINT(GPU_FRAME_ROUTE, sc->pf_rb_frame, gpu_pf_pair(sc->bound, GPR_COPY2D), 0);
                GPU_PF_POINT(GPU_FRAME_STAGE, sc->pf_rb_frame, GPF_FRAME_COPY_BEGIN, 0);
                for (row = 0; row < sc->rb_copy.h; row++) {
                    u64 off = ((u64)(sc->r.y + sc->rb_copy.y + row) * r->w +
                               sc->r.x + sc->rb_copy.x) * 4;

                    line = dst + ((u64)(sc->rb_copy.y + row) * sc->w + sc->rb_copy.x) * 4;
                    if (bk_read(&cur, off, swap ? sc->virgl_tmp : line, sc->rb_copy.w * 4u) != 0) {
                        valid = 0;
                        break;
                    }
                    if (swap)
                        sc_copy_pixel_row(line, sc->virgl_tmp, sc->rb_copy.w, sc->rb_fmt);
                }
                if (valid)
                    sc_present(g, sc->rb_idx, &sc->rb_damage, &sc->rb_copy, 1);
            }
        } else
            valid = 0;
        if (!valid) {
            GPU_PF_DO(sc_pf_end(sc, GPF_FRAME_DROP));
            struct gpu_job *j;

            for (j = sc->rb_head; j != NULL; j = j->snext)
                j->resp_type = VGPU_RESP_ERR_UNSPEC;
            list_complete(g, &sc->rb_head, &sc->rb_tail);
        }
    }
    if (sc->rb_head != NULL) {                     /* cancellation without sc_complete_all must not strand a timeline */
        GPU_PF_DO(sc_pf_end(sc, GPF_FRAME_DROP));
        struct gpu_job *j;

        for (j = sc->rb_head; j != NULL; j = j->snext)
            j->resp_type = VGPU_RESP_ERR_UNSPEC;
        list_complete(g, &sc->rb_head, &sc->rb_tail);
    }
    sc_pump(g);
}

/* ---- zero-copy route (gpu_zc_present; docs/PS5_ZERO_COPY_PRESENT.md) ------------------------------------------------------------------------------------ */

/* A cached blob view is valid only for its backing generation and exact plane
 * layout/crop, even if the guest rebinds the same resource at the same size. */
static int
sc_zc_find(struct gpu_scanout *sc, const struct gpu_res *r, const struct gpu_sc_view *v)
{
    u32 i;

    for (i = 0; i < GPU_ZC_CACHE; i++) {
        const struct gpu_zc_ent *e = &sc->zc_ent[i];
        if (!e->used || e->res != r->id || e->w != v->r.w || e->h != v->r.h)
            continue;
        if (r->kind != GRK_BLOB)
            return (int)i;
        if (e->ctx_gen == r->ctx_gen && e->ctx_slot == r->ctx_slot &&
            e->blob_stride == v->stride && e->blob_off == v->off &&
            e->blob_fmt == v->fmt && e->src_w == v->src_w &&
            e->src_h == v->src_h && e->crop.x == v->r.x &&
            e->crop.y == v->r.y && e->crop.w == v->r.w &&
            e->crop.h == v->r.h)
            return (int)i;
    }
    return -1;
}

/* The bound image goes (the scanout shows another resource / nothing): the CACHE keeps it. */
static void
sc_zc_unbind_cur(struct gpu_scanout *sc)
{
    if (sc->zc)
        sc->infl_idx = -1;                              /* a frame in flight belonged to the image that leaves: its done() is stale from now on (gpu_sc_img_done matches the BOUND image) and must not keep the next image's flushes queued; its flushes are completed by the caller */
    sc->zc = 0;
    sc->img_cur = -1;
    sc->img_handle = 0;
    sc->img_n = 0;
    sc->img_res = 0;
}

/* Forget one cached image for good: tell the server (unless it is gone) and the presenter; when it is the bound one the scanout loses its image too. */
static void
sc_zc_ent_drop(struct gpu_dev *g, int idx, int tell_server)
{
    struct gpu_scanout *sc = &g->sc;
    struct gpu_zc_ent *e = &sc->zc_ent[idx];
    u64 h = e->handle;
    u32 slot = e->ctx_slot, gen = e->ctx_gen;
    int blob = e->blob_fmt != 0;

    if (!e->used)
        return;
    if (sc->img_cur == idx)
        sc_zc_unbind_cur(sc);
    dev_memset(e, 0, sizeof(*e));
    if (tell_server || blob) {
        if (blob)
            gpu_virgl_scanout_release_blob(g, slot, gen, h);
        else
            gpu_virgl_scanout_release(g, h);
    }
    if (sc->pres != NULL && sc->pres->img_release != NULL)
        sc->pres->img_release(sc, h);
}

static void
sc_zc_flush_all(struct gpu_dev *g, int tell_server)
{
    u32 i;

    for (i = 0; i < GPU_ZC_CACHE; i++)
        sc_zc_ent_drop(g, (int)i, tell_server);
}

/* The resource is gone (UNREF / DETACH of its backing): its images go, bound or not. */
static void
sc_zc_res_gone(struct gpu_dev *g, u32 res, int tell_server)
{
    u32 i;

    for (i = 0; i < GPU_ZC_CACHE; i++)
        if (g->sc.zc_ent[i].used && g->sc.zc_ent[i].res == res)
            sc_zc_ent_drop(g, (int)i, tell_server);
}

void
gpu_sc_zc_anchor_lost(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;
    struct gpu_job *j;
    u32 i;

    if (sc->pres == NULL)
        return;
    /* Venus blob tickets belong to their originating context, not the
     * VirGL anchor. Its loss must leave their image, pending flip and guest
     * flushes intact. Dumb and 3D tickets belong to the lost anchor. */
    if (sc->zc && sc->img_cur >= 0 &&
        sc->zc_ent[sc->img_cur].used &&
        sc->zc_ent[sc->img_cur].blob_fmt == 0) {
        for (j = sc->infl_head; j != NULL; j = j->snext)
            j->resp_type = VGPU_RESP_ERR_UNSPEC;
        for (j = sc->wait_head; j != NULL; j = j->snext)
            j->resp_type = VGPU_RESP_ERR_UNSPEC;
        sc_unbind(g); /* answers the dropped image's in-flight flush */
    }
    for (i = 0; i < GPU_ZC_CACHE; i++)
        if (sc->zc_ent[i].used && sc->zc_ent[i].blob_fmt == 0)
            sc_zc_ent_drop(g, (int)i, 0);
}

void
gpu_sc_zc_presenter_reset(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;
    u32 i;

    for (i = 0; i < GPU_ZC_CACHE; i++)
        sc->zc_ent[i].imported = 0;                     /* the compositor's copies are gone: imported again when used */
    if (sc->zc && sc->img_cur >= 0 && sc->pres != NULL && sc->pres->img_import != NULL) {
        struct gpu_zc_ent *e = &sc->zc_ent[sc->img_cur];

        if (sc->pres->img_import(sc, e->handle, e->desc, e->n, e->w, e->h) == 0)
            e->imported = 1;
    }
}

int
gpu_sc_zc_desc(struct gpu_dev *g, u64 handle, const u32 **desc, u32 *n, u32 *w, u32 *h)
{
    u32 i;

    for (i = 0; i < GPU_ZC_CACHE; i++)
        if (g->sc.zc_ent[i].used && g->sc.zc_ent[i].handle == handle) {
            *desc = g->sc.zc_ent[i].desc;
            *n = g->sc.zc_ent[i].n;
            *w = g->sc.zc_ent[i].w;
            *h = g->sc.zc_ent[i].h;
            return 0;
        }
    return GB_ENOENT;
}

static int
sc_export(struct gpu_dev *g, struct gpu_res *r, const struct gpu_sc_view *v, u32 *desc, u32 *n)
{
    return r->kind == GRK_2D ? gpu_virgl_scanout_export_dumb(g, r, desc, n) :
           r->kind == GRK_BLOB ? gpu_virgl_scanout_export_blob(g, r, v, desc, n) :
           gpu_virgl_scanout_export(g, r, desc, n);
}

/* The image a bind is about to need is not cached: exported now, while nothing of the scanout has changed yet.  The server may take long: only the jobs of the scanout wait (gpu_hold, sc).
 * sc_zc_bind takes the result. */
static void
sc_export_ahead(struct gpu_dev *g, const struct gpu_job *j, struct gpu_res *r, const struct gpu_sc_view *v)
{
    struct gpu_scanout *sc = &g->sc;
    struct gpu_ctx *owner = NULL;
    struct gpu_hold h;

    if (sc->pres == NULL || sc->pres->img_import == NULL || sc->pres->img_ready == NULL || sc_zc_find(sc, r, v) >= 0)
        return;
    if (r->kind == GRK_BLOB) {
        if (r->ctx_slot >= GPU_CTX_TABLE || g->ctx[r->ctx_slot].state != GC_LIVE || g->ctx[r->ctx_slot].gen != r->ctx_gen)
            return;
        owner = &g->ctx[r->ctx_slot];
    }
    gpu_hold_begin(g, &h, owner != NULL ? &owner->c : &g->virgl_anchor, owner, j);
    h.sc = 1;
    scanout_releases_send(g, owner != NULL ? &owner->c : &g->virgl_anchor);    /* their tickets are free before another one is taken */
    sc->ahead.n = 0;
    sc->ahead.err = sc_export(g, r, v, sc->ahead.desc, &sc->ahead.n);
    gpu_hold_end(g, &h);
    sc->ahead.res = r->id;
    sc->ahead.valid = 1;
    if (owner != NULL && h.yielded)
        gpu_ctx_resumed(g, owner);
}

/* The bind did not take the image exported ahead (it failed before): the server's image goes back. */
static void
sc_export_drop(struct gpu_dev *g, const struct gpu_res *r)
{
    struct gpu_scanout *sc = &g->sc;
    u64 handle;

    if (!sc->ahead.valid)
        return;
    sc->ahead.valid = 0;
    if (sc->ahead.err != 0)
        return;
    handle = (u64)sc->ahead.desc[0] | (u64)sc->ahead.desc[1] << 32;
    if (r->kind == GRK_BLOB)
        gpu_virgl_scanout_release_blob(g, r->ctx_slot, r->ctx_gen, handle);
    else
        gpu_virgl_scanout_release(g, handle);
}

/* The bound resource becomes the scanout image: the cached image of (resource, size), or a fresh export handed to the presenter.  0 or a FreeBSD errno; the caller fails the bind (never a readback). */
static int
sc_zc_bind(struct gpu_dev *g, struct gpu_res *r)
{
    struct gpu_scanout *sc = &g->sc;
    struct gpu_zc_ent *e;
    struct gpu_sc_view view;
    u32 n = 0, i, lim = __atomic_load_n(&gpu_zc_cache_max, __ATOMIC_RELAXED);
    int idx, err;

    if (sc->pres == NULL || sc->pres->img_import == NULL || sc->pres->img_ready == NULL)
        return GB_EINVAL;
    if (lim < 1u || lim > GPU_ZC_CACHE)
        lim = GPU_ZC_CACHE;
    if (sc->zc_limit < 8u)
        sc->zc_limit = 8u;
    if (lim > sc->zc_limit)
        sc->zc_limit = lim;
    view.src_w = sc->src_w;
    view.src_h = sc->src_h;
    view.stride = sc->blob_stride;
    view.off = sc->blob_off;
    view.fmt = sc->blob_fmt;
    view.r = sc->r;
    view.r.w = sc->w;
    view.r.h = sc->h;
    idx = sc_zc_find(sc, r, &view);
    if (idx < 0) {
        u32 used = 0;

        for (i = 0; i < GPU_ZC_CACHE; i++)                      /* another size of the same resource is stale: drop it first */
            if (sc->zc_ent[i].used && sc->zc_ent[i].res == r->id)
                sc_zc_ent_drop(g, (int)i, 1);
        for (i = 0; i < GPU_ZC_CACHE; i++)
            if (sc->zc_ent[i].used)
                used++;
        if (used >= sc->zc_limit && sc->zc_limit < GPU_ZC_CACHE)
            sc->zc_limit++;                          /* new distinct image: grow before evicting a rotating guest framebuffer */
        lim = sc->zc_limit;
        while (used >= lim) {                                   /* LRU: the least recently bound image goes */
            int victim = -1;

            for (i = 0; i < GPU_ZC_CACHE; i++)
                if (sc->zc_ent[i].used && (victim < 0 || (int)(sc->zc_ent[i].stamp - sc->zc_ent[victim].stamp) < 0))
                    victim = (int)i;
            if (victim < 0)
                break;
            sc_zc_ent_drop(g, victim, 1);
            used--;
        }
        for (i = 0; i < GPU_ZC_CACHE && sc->zc_ent[i].used; i++)
            ;
        if (i == GPU_ZC_CACHE)
            return GB_ENOMEM;
        idx = (int)i;
        e = &sc->zc_ent[idx];
        dev_memset(e, 0, sizeof(*e));
        if (sc->ahead.valid && sc->ahead.res == r->id) {
            sc->ahead.valid = 0;
            err = sc->ahead.err;
            n = sc->ahead.n;
            dev_memcpy(e->desc, sc->ahead.desc, sizeof(e->desc));
        } else {
            err = sc_export(g, r, &view, e->desc, &n);
        }
        if (err != 0)
            return err;
        e->used = 1;
        e->res = r->id;
        e->w = sc->w;
        e->h = sc->h;
        e->n = n;
        e->handle = (u64)e->desc[0] | (u64)e->desc[1] << 32;
        if (r->kind == GRK_BLOB) {
            e->ctx_slot = r->ctx_slot;
            e->ctx_gen = r->ctx_gen;
            e->blob_stride = sc->blob_stride;
            e->blob_off = sc->blob_off;
            e->blob_fmt = sc->blob_fmt;
            e->src_w = sc->src_w;
            e->src_h = sc->src_h;
            e->crop = sc->r;
        }
    }
    e = &sc->zc_ent[idx];
    e->stamp = ++sc->zc_clock;
    sc->img_cur = idx;
    sc->img_handle = e->handle;
    sc->img_n = e->n;
    sc->img_res = r->id;
    sc->zc = 1;                                      /* img_seq keeps counting across rebinds: the compositor orders presents per image by it */
    if (!e->imported) {
        err = sc->pres->img_import(sc, e->handle, e->desc, e->n, e->w, e->h);
        if (err != 0) {
            GPU_IO_ERR(g);
            sc_zc_ent_drop(g, idx, 1);
            return err;
        }
        e->imported = 1;
    }
    return 0;
}

static void
sc_zc_fail(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;
    struct gpu_job *j;

    GPU_IO_ERR(g);
    GPU_PF_DO(sc_pf_gates(sc, 0); sc_pf_end(sc, GPF_FRAME_DROP));
    GPIPE_NOTE(GPN_DROPPED);
    for (j = sc->wait_head; j != NULL; j = j->snext)
        j->resp_type = VGPU_RESP_ERR_UNSPEC;
    list_complete(g, &sc->wait_head, &sc->wait_tail);
    dev_memset(&sc->wait_dmg, 0, sizeof(sc->wait_dmg));
}

/* Show merged flushes as one exported frame after its writers' fences retire.
 * The presenter answers after its render releases the image, before VideoOut flips. */
static void
sc_zc_pump(struct gpu_dev *g, struct gpu_res *r, int src_ok)
{
    struct gpu_scanout *sc = &g->sc;
    struct vgpu_rect dmg = sc->wait_dmg, full = { 0, 0, sc->w, sc->h };
    int e;

    if (!src_ok || r == NULL || sc->img_handle == 0 || r->id != sc->img_res || !rect_inside(&dmg, sc->w, sc->h)) {
        sc_zc_fail(g);
        return;
    }
    if (sc->last_src != sc->bound || rect_empty(&dmg))
        dmg = full;
    sc->img_seq++;
    if (sc->img_seq == 0)
        sc->img_seq++;
    GTL(GTL_START, 0);                                 /* the writers' fences retired: this flush batch is the frame in the pipeline (wait = first arrival -> here) */
    GPU_PF_DO(sc_pf_launch(sc, r->kind == GRK_BLOB ? GPR_ZCBLOB :
                 r->kind == GRK_2D ? GPR_ZCDUMB : GPR_ZC3D, sc->img_seq));
    GPU_PF_VAR(pf_frame, sc->pf_frame);
    GPIPE_LAUNCH(g, r->kind == GRK_BLOB ? GPR_ZCBLOB :
                    r->kind == GRK_2D ? GPR_ZCDUMB : GPR_ZC3D, sc->img_seq);
    GTL(GTL_PR0, 0);
    GPIPE_EV(GPE_PR0);
    GPU_PF_POINT(GPU_FRAME_STAGE, pf_frame, GPF_FRAME_PRESENT_BEGIN, 0);
    e = sc->pres->img_ready(sc, sc->img_handle, sc->img_seq, &dmg);
    GPU_PF_POINT(GPU_FRAME_STAGE, pf_frame, GPF_FRAME_PRESENT_RETURN, (u32)e);
    if (e == GB_EAGAIN) {                              /* this IMAGE still has a present the compositor has not answered: the flushes stay queued, gpu_sc_img_idle() presents them */
        GPIPE_BLOCK(GPB_IMG);
        GPU_PF_DO(sc_pf_gates(sc, GPB_IMG));
        GPU_PF_DO(for (struct gpu_job *j = sc->wait_head; j != NULL; j = j->snext)
            GPU_PF_WAIT(j, GPF_WAIT_FRAME_QUEUE, sc->bound));
        sc->img_seq--;
        return;
    }
    if (e != 0) {
        sc_zc_fail(g);
        return;
    }
    GTL(GTL_PR1, 0);                                   /* present sent; done(seq) measures render-release latency, not VideoOut flip latency */
    GPIPE_PRESENTED();
    GST_ADD(g, sc_frames, 1);
    sc_frame_gap(g);
    sc->last_src = sc->bound;
    sc->infl_head = sc->wait_head;
    sc->infl_tail = sc->wait_tail;
    sc->infl_idx = 0;
    sc->wait_head = sc->wait_tail = NULL;
    sc->wait_due_ms = 0;
    sc->infl_due_ms = gpu_now_ms() + sc->pace_ms * GPU_SC_FRAME_WAIT_PERIODS;
    gpu_ft_list(g, sc->infl_head, GFT_PRESENT, sc->img_seq);
    dev_memset(&sc->wait_dmg, 0, sizeof(sc->wait_dmg));
}

void
gpu_sc_img_done(struct gpu_dev *g, u64 handle, u32 seq)
{
    struct gpu_scanout *sc = &g->sc;

    if (!sc->zc || handle != sc->img_handle || seq != sc->img_seq || sc->infl_idx < 0)
        return;                                         /* a stale answer (rebound / replaced image) */
    sc->infl_due_ms = 0;
    GTL(GTL_FRAME_DONE, 0);
    GPU_PF_DO(sc_pf_end(sc, GPF_FRAME_CALLBACK));
    GPIPE_DONE(g);
    sc->infl_idx = -1;
    list_complete(g, &sc->infl_head, &sc->infl_tail);
    sc_pump(g);
}

void
gpu_sc_img_timeout(struct gpu_dev *g, u64 handle, u32 seq)
{
    struct gpu_scanout *sc = &g->sc;
    struct gpu_job *j;

    if (!sc->zc || handle != sc->img_handle || seq != sc->img_seq || sc->infl_idx < 0)
        return;
    sc->infl_due_ms = 0;
    GPU_PF_DO(sc_pf_end(sc, GPF_FRAME_DROP));
    GPIPE_NOTE(GPN_DROPPED);
    for (j = sc->infl_head; j != NULL; j = j->snext)
        j->resp_type = VGPU_RESP_ERR_UNSPEC;
    sc->infl_idx = -1;
    list_complete(g, &sc->infl_head, &sc->infl_tail);
    sc_pump(g);
}

void
gpu_sc_img_lost(struct gpu_dev *g, u64 handle)
{
    struct gpu_scanout *sc = &g->sc;
    struct gpu_job *j;

    int idx = -1;
    u32 i;

    for (i = 0; i < GPU_ZC_CACHE; i++)
        if (sc->zc_ent[i].used && sc->zc_ent[i].handle == handle)
            idx = (int)i;
    if (idx < 0)
        return;
    GPU_IO_ERR(g);
    if (!sc->zc || handle != sc->img_handle) {          /* a cached image that is not on the scanout: it is only forgotten (re-exported when its resource is bound again) */
        sc_zc_ent_drop(g, idx, 1);
        return;
    }
    sc_zc_ent_drop(g, idx, 1);
    for (j = sc->infl_head; j != NULL; j = j->snext)
        j->resp_type = VGPU_RESP_ERR_UNSPEC;
    for (j = sc->wait_head; j != NULL; j = j->snext)
        j->resp_type = VGPU_RESP_ERR_UNSPEC;
    sc->infl_idx = -1;
    sc_unbind(g);                                       /* completes both lists with the errors set above */
}

void
gpu_sc_img_idle(struct gpu_dev *g)
{
    sc_pump(g);
}

/* Present the merged waiting flushes as one frame if nothing is in flight and a buffer is free. */
static void
sc_pump(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;
    struct gpu_res *r;
    struct vgpu_rect dmg, full, copy;
    int idx = -1;
    u32 i, row;
    struct bk_cur cur;
    u8 *dst;
    u64 res_stride;
    int src_ok;
    lkl_u64 ft0;

    /* A replaced scanout cancels its guest flush, not the presenter's
     * committed buffer.  Wait for that frame callback before reusing idx. */
    if (__atomic_load_n(&sc->rb_state, __ATOMIC_ACQUIRE) != 0 || sc->infl_idx >= 0 ||
        sc->wait_head == NULL || !sc->connected) {
        if (sc->wait_head != NULL && sc->connected) {
            GTL(GTL_BLOCK, (__atomic_load_n(&sc->rb_state, __ATOMIC_ACQUIRE) != 0 ? 1 : 0) | (sc->infl_idx >= 0 ? 2 : 0));
            GPIPE_BLOCK((__atomic_load_n(&sc->rb_state, __ATOMIC_ACQUIRE) != 0 ? GPB_RB : 0) | (sc->infl_idx >= 0 ? GPB_INFL : 0));
            GPU_PF_DO(sc_pf_gates(sc, (__atomic_load_n(&sc->rb_state, __ATOMIC_ACQUIRE) != 0 ? GPB_RB : 0) |
                                      (sc->infl_idx >= 0 ? GPB_INFL : 0)));
        }
        return;
    }
    if (sc_wait_writers(g)) {
        GTL(GTL_BLOCK, 4);
        GPIPE_BLOCK(GPB_WRIT);
        GPU_PF_DO(sc_pf_gates(sc, sc->wait_head != NULL ? GPB_WRIT : 0));
        return;                                     /* doorbell retirement re-enters the pump */
    }
    r = sc->src_blob ? sc_blob_res(g, sc->bound) : sc_res(g, sc->bound);
    if (r == NULL && !sc->src_blob) {
        r = gpu_res_find(g, sc->bound);
        if (r != NULL && r->kind != GRK_3D)
            r = NULL;
    }
    /* A program's image stays on the display after the program: the presenter holds it, and the guest its resource. */
    src_ok = sc->src_blob ? r != NULL :
        (r != NULL && (r->kind == GRK_3D ?
         (g->virgl_anchor.fd >= 0 && r->ctx_gen == g->virgl_anchor_gen) :
         (r->nents != 0 || (g->virgl_anchor.fd >= 0 &&
          r->ctx_gen == g->virgl_anchor_gen))));
    if (sc->zc) {
        sc_zc_pump(g, r, src_ok); /* no readback, copy or presenter buffer */
        return;
    }
    if (sc->src_blob || (sc->pres != NULL && sc->pres->img_only)) {
        lkl_printf("ps5: gpu scanout res=%u has no exported image: frame refused (never copied)\n", sc->bound);
        sc_zc_fail(g);
        return;
    }
    for (i = 0; i < GPU_SC_NBUF; i++)
        if (!sc->busy[i]) {
            idx = (int)i;
            break;
        }
    if (idx < 0) {
        GTL(GTL_BLOCK, 8);
        GPIPE_BLOCK(GPB_NOBUF);
        GPU_PF_DO(sc_pf_gates(sc, GPB_NOBUF));
        return; /* presenter SHM buffers are only used by legacy non-blob resources */
    }
    full.x = full.y = 0;
    full.w = sc->w;
    full.h = sc->h;
    dmg = sc->wait_dmg;
    if (!src_ok || sc->last_src != sc->bound) {
        dmg = full;
    }
    copy = dmg;
    if (sc->owed_full[idx])
        copy = full;
    else
        rect_union(&copy, &sc->owed[idx]);
    if (!src_ok || !rect_inside(&copy, sc->w, sc->h)) {
        /* the resource vanished or lost its backing since the flush was queued: nothing can be shown */
        GPU_IO_ERR(g);
        GPU_PF_DO(sc_pf_gates(sc, 0); sc_pf_end(sc, GPF_FRAME_DROP));
        list_complete(g, &sc->wait_head, &sc->wait_tail);
        dev_memset(&sc->wait_dmg, 0, sizeof(sc->wait_dmg));
        return;
    }
    GTL(GTL_START, 0);
    ft0 = lkl_ft_tsc();
    dst = sc->pres->buf(sc, (u32)idx);
    if (r != NULL) {
        int from_renderer = !sc->guest_fallback && (r->kind == GRK_3D ||
            (g->virgl_anchor.fd >= 0 && r->ctx_gen == g->virgl_anchor_gen));
        if (from_renderer) {
            struct vgpu_rect box = { sc->r.x + copy.x, sc->r.y + copy.y, copy.w, copy.h };
            u32 n = copy.w * copy.h * 4;
            int flip = (r->flags & 1u) != 0;       /* Y_0_TOP=1 uses GL-origin rows */
            int readback_error;

            GPIPE_LAUNCH(g, GPR_RB3D, 0);
            GPU_PF_DO(sc_pf_launch(sc, GPR_RB3D, 0));
            if (flip)
                box.y = r->h - box.y - box.h;
            if (sc->rb_capacity < n) {
                u8 *tmp = dev_alloc(n);

                if (tmp == NULL) {
                    GPU_IO_ERR(g);
                    GPU_PF_DO(sc_pf_end(sc, GPF_FRAME_DROP));
                    list_complete(g, &sc->wait_head, &sc->wait_tail);
                    dev_memset(&sc->wait_dmg, 0, sizeof(sc->wait_dmg));
                    return;
                }
                dev_free(sc->rb_pixels);
                sc->rb_pixels = tmp;
                sc->rb_capacity = n;
            }
            readback_error = sc_rb_prepare(g, r);
            if (readback_error == 0) {
                dev_memset(&sc->rb_cmd, 0, sizeof(sc->rb_cmd));
                sc->rb_cmd.box.x = box.x;
                sc->rb_cmd.box.y = box.y;
                sc->rb_cmd.box.w = box.w;
                sc->rb_cmd.box.h = box.h;
                sc->rb_cmd.box.d = 1;
                sc->rb_cmd.stride = box.w * 4u;
                sc->rb_res = r->id;
                sc->rb_kind = r->kind;
                sc->rb_gen = r->ctx_gen;
                sc->rb_fmt = r->fmt;
                sc->rb_flip = flip;
                sc->rb_copy = copy;
                sc->rb_damage = dmg;
                sc->rb_width = sc->w;
                sc->rb_idx = idx;
                sc->rb_frame_epoch = sc->rb_epoch;
#if LKL_TARGET_GPU_CTX_TRACE
                sc->rb_started_ms = gpu_now_ms();
#endif
                sc->rb_head = sc->wait_head;
                sc->rb_tail = sc->wait_tail;
                sc->wait_head = sc->wait_tail = NULL;
                dev_memset(&sc->wait_dmg, 0, sizeof(sc->wait_dmg));
                sc->wait_writers = 0;
                sc->guest_fallback = 0;
                GPU_PF_DO(sc->pf_rb_frame = sc->pf_frame);
                __atomic_store_n(&sc->rb_state, 1, __ATOMIC_RELEASE);
                __atomic_add_fetch(&sc->rb_kick, 1, __ATOMIC_SEQ_CST);
                lkl_host_wake(&sc->rb_kick);
                return;
            }
            GPU_IO_ERR(g);
            GPIPE_NOTE(GPN_RB_FAIL);
            GPU_PF_POINT(GPU_FRAME_STAGE, sc->pf_frame, GPF_FRAME_RB_FAIL, (u32)readback_error);
            if (r->kind == GRK_3D || r->nents == 0) {
                struct gpu_job *j;

                GPU_PF_DO(sc_pf_end(sc, GPF_FRAME_DROP));
                for (j = sc->wait_head; j != NULL; j = j->snext)
                    j->resp_type = VGPU_RESP_ERR_UNSPEC;
                list_complete(g, &sc->wait_head, &sc->wait_tail);
                dev_memset(&sc->wait_dmg, 0, sizeof(sc->wait_dmg));
                return;
            }
            from_renderer = 0;                    /* dumb RAM survives renderer/connection loss */
        }
        if (!from_renderer) {
            int swap = r->fmt != VGPU_FMT_B8G8R8A8_UNORM &&
                       r->fmt != VGPU_FMT_B8G8R8X8_UNORM;

            GPIPE_LAUNCH(g, GPR_COPY2D, 0);
            GPU_PF_DO(sc_pf_launch(sc, GPR_COPY2D, 0));
            if (swap && sc->virgl_tmp_bytes < copy.w * 4u) {
                u8 *tmp = dev_alloc(copy.w * 4u);

                if (tmp == NULL) {
                    GPU_IO_ERR(g);
                    list_complete(g, &sc->wait_head, &sc->wait_tail);
                    GPU_PF_DO(sc_pf_end(sc, GPF_FRAME_DROP));
                    dev_memset(&sc->wait_dmg, 0, sizeof(sc->wait_dmg));
                    return;
                }
                dev_free(sc->virgl_tmp);
                sc->virgl_tmp = tmp;
                sc->virgl_tmp_bytes = copy.w * 4u;
            }
            res_stride = 4ull * r->w;
            bk_init(&cur, r);
            GPU_PF_POINT(GPU_FRAME_STAGE, sc->pf_frame, GPF_FRAME_COPY_BEGIN, 0);
            for (row = 0; row < copy.h; row++) {
                u64 off = (u64)(sc->r.y + copy.y + row) * res_stride + 4ull * (sc->r.x + copy.x);
                u8 *line = dst + ((u64)(copy.y + row) * sc->w + copy.x) * 4;

                if (bk_read(&cur, off, swap ? sc->virgl_tmp : line, 4ull * copy.w) != 0) {
                    GST_ADD(g, malformed, 1);       /* the backing is shorter than the resource: show what exists */
                    break;
                }
                if (swap)
                    sc_copy_pixel_row(line, sc->virgl_tmp, copy.w, r->fmt);
            }
        }
    }
    LKL_FT_SPAN("gpu.fbcopy", ft0, lkl_ft_tsc());
    sc_present(g, idx, &dmg, &copy, 0);
}

void
gpu_sc_writer_done(struct gpu_dev *g, u32 slot, u32 gen)
{
    if (g->sc.wait_writer_gen[slot] == gen)
        g->sc.wait_writer_seq[slot] = 0;
}

void
gpu_sc_fence_done(struct gpu_dev *g)
{
    if (g->sc.wait_head != NULL && g->sc.wait_writers)
        sc_pump(g);
}

void
gpu_sc_frame_done(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;

    /* SET_SCANOUT may cancel an in-flight flush while its presenter buffer
     * still awaits a frame callback.  Retire that buffer even without a
     * guest job, or repeated same-size rebinding leaks every busy buffer. */
    if (sc->infl_idx < 0)
        return;
    sc->infl_due_ms = 0;
    sc->frame_misses = 0;
    sc->frame_reset_logged = 0;
    GTL(GTL_FRAME_DONE, 0);
    GPU_PF_DO(sc_pf_end(sc, GPF_FRAME_CALLBACK));
    GPIPE_DONE(g);
    sc->shown = sc->infl_idx;
    sc->infl_idx = -1;
    if (sc->shown >= 0 && sc->rel_early[sc->shown]) {   /* the compositor already released this buffer (before its frame callback): it is not on screen any more, free it now */
        sc->rel_early[sc->shown] = 0;
        sc->busy[sc->shown] = 0;
        sc->shown = -1;
    }
    list_complete(g, &sc->infl_head, &sc->infl_tail);
    sc_pump(g);
}

void
gpu_sc_buf_release(struct gpu_dev *g, u32 idx)
{
    struct gpu_scanout *sc = &g->sc;

    if (idx >= GPU_SC_NBUF || !sc->busy[idx])
        return;
    if ((int)idx == sc->infl_idx) {                 /* the release of the frame in flight overtook its frame callback: remember it (gpu_sc_frame_done applies it); dropping it left the buffer busy for ever */
        sc->rel_early[idx] = 1;
        return;
    }
    sc->busy[idx] = 0;
    if ((int)idx == sc->shown)
        sc->shown = -1;
    sc_pump(g);
}

void
gpu_sc_refresh(struct gpu_dev *g, u32 mhz)
{
    struct gpu_scanout *sc = &g->sc;

    if (mhz == sc->cfg_mhz)
        return;
    sc->cfg_mhz = mhz;
    __atomic_store_n((u32 *)&g->config[GPU_CFG_DISPLAY_PERIOD], mhz >= 1000u ? (u32)(1000000000000ull / mhz) : 0u, __ATOMIC_RELEASE);
    if (sc->connected)
        gpu_cfg_event(g, VGPU_EVENT_DISPLAY);       /* else the connection raises it */
}

void
gpu_sc_connection(struct gpu_dev *g, int connected, u32 w, u32 h)
{
    struct gpu_scanout *sc = &g->sc;
    int changed = connected != sc->connected;

    if (connected && w >= 32 && h >= 32 && (u64)w * h <= GPU_SC_MAX_PIXELS) {
        changed |= w != sc->cfg_w || h != sc->cfg_h;
        sc->cfg_w = w;
        sc->cfg_h = h;
    }
    if (!changed)
        return;
    if (!connected) {
        __atomic_store_n(&sc->connected, 0, __ATOMIC_RELEASE);
        sc_complete_all(g);                         /* nothing waits on a vanished display */
        sc_reset_buffers(sc);
        sc->frame_misses = 0;
        sc->frame_reset_logged = 0;
    } else {
        __atomic_store_n(&sc->connected, 1, __ATOMIC_RELEASE);
    }
    gpu_cfg_event(g, VGPU_EVENT_DISPLAY);
}

/* ---- commands ------------------------------------------------------------------------------------------------------------------------------------------ */

/* Answer j now, except that a fenced command (without ring info) never overtakes an earlier fenced flush that still waits for its frame. */
static void
reply(struct gpu_dev *g, struct gpu_job *j, u32 type)
{
    GPIPE_RESULT(j);
    GPU_PF_RESULT(j, type);
    if ((j->hdr.flags & VGPU_FLAG_FENCE) && !(j->hdr.flags & VGPU_FLAG_INFO_RING_IDX) && sc_defer_fenced(g, j, type, NULL, 0))
        return;
    job_resp(g, j, type, NULL, 0);
}

/* A blob has no kernel mapping; gpud's image ticket alone pins the SHM. */
static void
sc_blob_release(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;

    sc->src_blob = 0;
    sc->blob_fmt = sc->blob_stride = sc->blob_off = 0;
    sc->src_w = sc->src_h = 0;
}

/* The scanout shows nothing any more: held flushes complete, the source is forgotten. */
static void
sc_unbind(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;

    sc_complete_all(g);
    sc_zc_unbind_cur(sc);
    sc->bound = 0;
    sc->last_src = 0;
    sc_blob_release(g);
}

/* Unbind when `id` is the bound resource (resource went away). */
static int
sc_unbind_if(struct gpu_dev *g, u32 id)
{
    struct gpu_scanout *sc = &g->sc;

    if (sc->bound == 0 || sc->bound != id)
        return 0;
    sc_unbind(g);
    return 1;
}

void
sc_res_gone(struct gpu_dev *g, struct gpu_res *r)
{
    sc_zc_res_gone(g, r->id, r->retiring == NULL);
    if ((r->kind != GRK_2D || r->alias_gen != 0 ||
         (r->retiring != NULL && r->retiring->ret_kind == VT_RET_OWNER)) && sc_unbind_if(g, r->id))
        sc_rb_retire(g);
    else if (r->retiring != NULL && __atomic_load_n(&g->sc.rb_state, __ATOMIC_ACQUIRE) != 0 && g->sc.rb_res == r->id)
        sc_rb_retire(g);
}

static void
do_create_2d(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_res_create_2d c;
    struct gpu_res *r = NULL;

    if (jr(j, 0, &c, sizeof(c)) < sizeof(c)) {
        GST_ADD(g, malformed, 1);
        reply(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    if (c.resource_id == 0 || id_taken(g, c.resource_id)) {
        reply(g, j, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        return;
    }
    if ((c.format != VGPU_FMT_B8G8R8X8_UNORM && c.format != VGPU_FMT_B8G8R8A8_UNORM &&
         (g->config[12] != 3 || !gpu_virgl_scanout_fmt(c.format))) ||
        c.width == 0 || c.height == 0 || c.width > 8192 || c.height > 8192) {
        reply(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    r = gpu_res_get(g);
    if (r == NULL) {
        reply(g, j, VGPU_RESP_ERR_OUT_OF_MEMORY);
        return;
    }
    r->state = GR_CREATED;
    r->kind = GRK_2D;
    r->id = c.resource_id;
    gpu_res_publish(g, r);
    r->fmt = c.format;
    r->w = c.width;
    r->h = c.height;
    reply(g, j, VGPU_RESP_OK_NODATA);
}

static void
do_attach_backing(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_attach_backing c;
    struct gpu_res *r;
    struct vgpu_mem_entry *e;
    u64 total = 0, bytes;
    u32 i;

    if (jr(j, 0, &c, sizeof(c)) < sizeof(c)) {
        GST_ADD(g, malformed, 1);
        reply(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    r = sc_res(g, c.resource_id);
    if (r == NULL) {
        reply(g, j, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        return;
    }
    bytes = (u64)c.nr_entries * sizeof(*e);
    if (r->nents != 0 || c.nr_entries == 0 || c.nr_entries > GPU_BACKING_MAX || sizeof(c) + bytes > j->out_bytes) {
        GST_ADD(g, malformed, 1);
        reply(g, j, r->nents != 0 ? VGPU_RESP_ERR_UNSPEC : VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    e = dev_alloc((unsigned long)bytes);
    if (e == NULL) {
        reply(g, j, VGPU_RESP_ERR_OUT_OF_MEMORY);
        return;
    }
    if (jr(j, sizeof(c), e, (u32)bytes) < (u32)bytes) {
        dev_free(e);
        GST_ADD(g, malformed, 1);
        reply(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    for (i = 0; i < c.nr_entries; i++) {
        if (!ram_ok(e[i].addr, e[i].length) || total + e[i].length < total) {
            dev_free(e);
            GST_ADD(g, malformed, 1);
            reply(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
            return;
        }
        total += e[i].length;
    }
    r->ents = e;
    r->nents = c.nr_entries;
    r->backing_bytes = total;
    reply(g, j, VGPU_RESP_OK_NODATA);
}

static void
do_detach_backing(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_res_ref c;
    struct gpu_res *r;

    if (jr(j, 0, &c, sizeof(c)) < sizeof(c)) {
        GST_ADD(g, malformed, 1);
        reply(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    r = sc_res(g, c.resource_id);
    if (r == NULL) {
        reply(g, j, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        return;
    }
    if (r->nents != 0 && r->id == g->sc.bound &&
        (g->sc.zc || !(g->virgl_anchor.fd >= 0 && r->ctx_gen == g->virgl_anchor_gen)))     /* zero-copy: the shown image IS these pages: they go back to the guest, so the scanout goes off first */
        (void)sc_unbind_if(g, r->id);               /* a mirrored 2D texture can stay on screen without CPU backing */
    sc_zc_res_gone(g, r->id, 1);                    /* resources with negotiated dumb aliases retire before reaching this path */
    dev_free(r->ents);
    r->ents = NULL;
    r->nents = 0;
    r->backing_bytes = 0;
    reply(g, j, VGPU_RESP_OK_NODATA);
}

/* A dumb resource has a renderer texture (the "mirror") for exactly one reason: a guest GL context imported it (CTX_ATTACH_RESOURCE makes the mirror then, dev_gpu.c do_attach) and may draw into it or sample it.  A
 * resource that no live virgl context imports is only ever the guest CPU's pixels: its flushes read the guest's pages (the shm copy) or show them in place (the zero-copy image), and its TRANSFER_TO_HOST_2D
 * validates and returns.  Creating the mirror at the first flush anyway (the old rule) cost a full-frame upload at that flush and then a CPU copy + vtest PUT of every transfer's rectangle on the serial worker
 * (R43t, zero-copy desktop: gpu.transfer 6.5 ms on average per frame, nothing ever read the texture). */
static int
sc_res_imported(struct gpu_dev *g, const struct gpu_res *r)
{
    u32 slot;

    for (slot = 0; slot < GPU_CTX_TABLE; slot++)
        if (g->ctx[slot].state == GC_LIVE && g->ctx[slot].capset_id != GPU_CAPSET_ID && res_has_import(r, slot))
            return 1;
    return 0;
}

static void
do_transfer(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_xfer_2d c;
    struct gpu_res *r;
    u64 stride, last;

    if (jr(j, 0, &c, sizeof(c)) < sizeof(c)) {
        GST_ADD(g, malformed, 1);
        reply(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    r = sc_res(g, c.resource_id);
    if (r == NULL) {
        reply(g, j, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        return;
    }
    if (r->nents == 0) {
        reply(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    stride = 4ull * r->w;
    if (!rect_inside(&c.r, r->w, r->h) || c.offset != (u64)c.r.y * stride + 4ull * c.r.x) {
        reply(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    __atomic_store_n(&gpu_st.sc_last_xfer, (u64)(c.r.x & 0xffff) | (u64)(c.r.y & 0xffff) << 16 | (u64)(c.r.w & 0xffff) << 32 | (u64)(c.r.h & 0xffff) << 48, __ATOMIC_RELAXED);
    last = c.offset + (u64)(c.r.h - 1) * stride + 4ull * c.r.w;
    if (last > r->backing_bytes) {
        reply(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    if (g->virgl_anchor.fd >= 0 && r->ctx_gen == g->virgl_anchor_gen && !sc_res_imported(g, r))
        r->mirror_stale = 1;                        /* the display shows the guest's pages; the texture is brought up to date when a context attaches it again */
    else if (g->virgl_anchor.fd >= 0 && r->ctx_gen == g->virgl_anchor_gen) {
        struct gpu_hold h;
        int e;

        gpu_hold_begin(g, &h, &g->virgl_anchor, NULL, j);
        h.sc = 1;
        e = gpu_virgl_mirror_upload(g, r, &c.r);
        gpu_hold_end(g, &h);
        if (e != 0) {
            GPU_IO_ERR(g);
            reply(g, j, VGPU_RESP_ERR_UNSPEC);
            return;
        }
    }
    reply(g, j, VGPU_RESP_OK_NODATA);
}

/* Keep diagnosis on the failure path: the DRM error line only prints the
 * response type, not the request. Bound consecutive failures, but a successful
 * modeset starts a fresh diagnostic window for the next game launch. */
static void
sc_log_set_reject(struct gpu_dev *g, const struct vgpu_set_scanout *c,
                  const struct gpu_res *r, const char *check, u32 response,
                  int detail)
{
    if (g->sc.reject_log_count++ >= 32u)
        return;
    lkl_printf("ps5: gpu SET_SCANOUT rejected check=%s response=0x%x detail=%d scanout=%u resource=%u resource_size=%ux%u format=%u rect=%u,%u+%ux%u\n",
               check, response, detail, c->scanout_id, c->resource_id,
               r != NULL ? r->w : 0, r != NULL ? r->h : 0,
               r != NULL ? r->fmt : 0, c->r.x, c->r.y, c->r.w, c->r.h);
}

static void
do_set_scanout(struct gpu_dev *g, struct gpu_job *j)
{
    struct gpu_scanout *sc = &g->sc;
    struct vgpu_set_scanout c;
    struct gpu_res *r;
    int e;
    u32 got;

    got = jr(j, 0, &c, sizeof(c));
    if (got < sizeof(c)) {
        dev_memset(&c, 0, sizeof(c));
        (void)jr(j, 0, &c, got);
        sc_log_set_reject(g, &c, NULL, "short-request", VGPU_RESP_ERR_INVALID_PARAMETER, (int)got);
        gpu_trace_sc_bind(g, GPU_SC_KIND_REJECTED, j->hdr.ctx_id, 0, 0, 0, GPU_SC_BIND_RECT);
        GST_ADD(g, malformed, 1);
        reply(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    if (c.scanout_id != 0 || sc->cfg_w == 0) {
        sc_log_set_reject(g, &c, gpu_res_find(g, c.resource_id), "scanout-id", VGPU_RESP_ERR_INVALID_SCANOUT_ID, 0);
        gpu_trace_sc_bind(g, GPU_SC_KIND_REJECTED, c.resource_id, 0, c.r.w, c.r.h, GPU_SC_BIND_SCANOUT);
        reply(g, j, VGPU_RESP_ERR_INVALID_SCANOUT_ID);
        return;
    }
    if (c.resource_id == 0) {
        gpu_trace_sc_bind(g, GPU_SC_KIND_NONE, 0, 0, 0, 0, GPU_SC_BIND_OK);
        sc_unbind(g);
        sc->reject_log_count = 0;
        sc_rb_retire(g);                            /* the scanout is disabled: the readback connection ends (a plain rebind to another resource keeps it) */
        reply(g, j, VGPU_RESP_OK_NODATA);
        return;
    }
    r = sc_res(g, c.resource_id);
    if (r == NULL) {
        r = gpu_res_find(g, c.resource_id);
        if (r != NULL && r->kind == GRK_3D &&
            !gpu_virgl_scanout_fmt(r->fmt)) {
            gpu_trace_sc_bind(g, GPU_SC_KIND_3D, r->id, r->fmt, c.r.w, c.r.h, GPU_SC_BIND_FORMAT);
            r = NULL;
        } else if (r != NULL && (r->kind != GRK_3D ||
                   g->virgl_anchor.fd < 0 || r->ctx_gen != g->virgl_anchor_gen)) {
            gpu_trace_sc_bind(g, r->kind == GRK_3D ? GPU_SC_KIND_3D : GPU_SC_KIND_REJECTED,
                              r->id, r->fmt, c.r.w, c.r.h, GPU_SC_BIND_RESOURCE);
            r = NULL;
        }
    }
    if (r == NULL) {
        const struct gpu_res *bad = gpu_res_find(g, c.resource_id);
        const char *check = bad == NULL ? "resource-id" :
                            bad->kind != GRK_3D ? "resource-kind" :
                            !gpu_virgl_scanout_fmt(bad->fmt) ? "unsupported-format" :
                            g->virgl_anchor.fd < 0 ? "missing-renderer-anchor" :
                            "stale-renderer-generation";

        sc_log_set_reject(g, &c, bad, check, VGPU_RESP_ERR_INVALID_RESOURCE_ID, 0);
        gpu_trace_sc_bind(g, GPU_SC_KIND_REJECTED, c.resource_id, 0, c.r.w, c.r.h, GPU_SC_BIND_RESOURCE);
        reply(g, j, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        return;
    }
    if (!rect_inside(&c.r, r->w, r->h)) {
        sc_log_set_reject(g, &c, r, rect_empty(&c.r) ? "empty-rectangle" : "rect-outside-resource",
                          VGPU_RESP_ERR_INVALID_PARAMETER, 0);
        gpu_trace_sc_bind(g, r->kind == GRK_3D ? GPU_SC_KIND_3D : GPU_SC_KIND_2D,
                          r->id, r->fmt, c.r.w, c.r.h, GPU_SC_BIND_RECT);
        reply(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    if (sc->pres != NULL && sc->pres->img_only &&
        !__atomic_load_n(&gpu_zc_present, __ATOMIC_RELAXED)) {
        sc_log_set_reject(g, &c, r, "zero-copy-disabled", VGPU_RESP_ERR_UNSPEC, 0);
        lkl_printf("ps5: gpu scanout res=%u refused: zero-copy presenter disabled (never copied)\n", r->id);
        GPU_IO_ERR(g);
        reply(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    if (sc->bound == r->id && !sc->src_blob && sc->r.x == c.r.x && sc->r.y == c.r.y && sc->r.w == c.r.w && sc->r.h == c.r.h) {
        sc->reject_log_count = 0;
        reply(g, j, VGPU_RESP_OK_NODATA);
        return;
    }
    if (__atomic_load_n(&gpu_zc_present, __ATOMIC_RELAXED)) {
        const struct gpu_sc_view view = { .r = c.r };

        sc_export_ahead(g, j, r, &view);
    }
    sc_unbind(g);
    e = sc_prepare_size(g, c.r.w, c.r.h);
    if (e != 0) {
        sc_export_drop(g, r);
        sc_log_set_reject(g, &c, r, "presenter-resize", VGPU_RESP_ERR_OUT_OF_MEMORY, e);
        gpu_trace_sc_bind(g, r->kind == GRK_3D ? GPU_SC_KIND_3D : GPU_SC_KIND_2D,
                          r->id, r->fmt, c.r.w, c.r.h, GPU_SC_BIND_MEMORY);
        reply(g, j, VGPU_RESP_ERR_OUT_OF_MEMORY);
        return;
    }
    sc->bound = r->id;
    gpu_trace_sc_bind(g, r->kind == GRK_3D ? GPU_SC_KIND_3D : GPU_SC_KIND_2D,
                      r->id, r->fmt, c.r.w, c.r.h, GPU_SC_BIND_OK);
    sc->r = c.r;
    sc->last_src = 0;                               /* a new source: the next frame copies everything */
    if (__atomic_load_n(&gpu_zc_present, __ATOMIC_RELAXED)) {
        e = sc_zc_bind(g, r);
        sc_export_drop(g, r);
        if (e != 0) {
            sc_log_set_reject(g, &c, r, "image-export-or-import", VGPU_RESP_ERR_UNSPEC, e);
            gpu_trace_sc_bind(g, r->kind == GRK_3D ? GPU_SC_KIND_3D : GPU_SC_KIND_2D,
                              r->id, r->fmt, c.r.w, c.r.h, GPU_SC_BIND_RESOURCE);
            sc_unbind(g);
            reply(g, j, VGPU_RESP_ERR_UNSPEC);
            return;
        }
    }
    sc->reject_log_count = 0;
    reply(g, j, VGPU_RESP_OK_NODATA);
}

/* The presenter's buffers follow the shown size. */
static int
sc_prepare_size(struct gpu_dev *g, u32 w, u32 h)
{
    struct gpu_scanout *sc = &g->sc;
    int e;

    if (sc->pres_up && sc->w == w && sc->h == h)
        return 0;
    sc_reset_buffers(sc);
    e = sc->pres->resize(sc, w, h);
    if (e != 0) {
        sc->bound = 0;
        sc->pres_up = 0;
        GPU_IO_ERR(g);
        return e;
    }
    sc->pres_up = 1;
    sc->w = w;
    sc->h = h;
    return 0;
}

struct gpu_ctx *
sc_blob_exporter(struct gpu_dev *g, struct gpu_job *j)
{
    struct vgpu_set_scanout_blob c;
    struct gpu_res *r;

    if (jr(j, 0, &c, sizeof(c)) < sizeof(c) || (r = sc_blob_res(g, c.resource_id)) == NULL || r->virgl_blob || r->ctx_slot >= GPU_CTX_TABLE ||
        g->ctx[r->ctx_slot].state != GC_LIVE || g->ctx[r->ctx_slot].gen != r->ctx_gen)
        return NULL;
    const struct gpu_sc_view view = { c.width, c.height, c.strides[0], c.offsets[0], c.format, c.r };

    return sc_zc_find(&g->sc, r, &view) >= 0 ? NULL : &g->ctx[r->ctx_slot];
}

/* SET_SCANOUT_BLOB: validate the guest's plane and crop, then obtain a
 * generation-bound gpud ticket. The core neither maps nor reads blob pages.
 * A refused image is an error, never a SHM-upload fallback. */
static void
do_set_scanout_blob(struct gpu_dev *g, struct gpu_job *j)
{
    struct gpu_scanout *sc = &g->sc;
    struct vgpu_set_scanout_blob c;
    struct gpu_res *r;
    u64 need;
    int e;

    if (jr(j, 0, &c, sizeof(c)) < sizeof(c)) {
        gpu_trace_sc_bind(g, GPU_SC_KIND_REJECTED, j->hdr.ctx_id, 0, 0, 0, GPU_SC_BIND_RECT);
        GST_ADD(g, malformed, 1);
        reply(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    if (c.scanout_id != 0 || sc->cfg_w == 0) {
        gpu_trace_sc_bind(g, GPU_SC_KIND_REJECTED, c.resource_id, c.format, c.r.w, c.r.h, GPU_SC_BIND_SCANOUT);
        reply(g, j, VGPU_RESP_ERR_INVALID_SCANOUT_ID);
        return;
    }
    r = c.resource_id == 0 ? NULL : sc_blob_res(g, c.resource_id);
    if (r == NULL) {
        gpu_trace_sc_bind(g, GPU_SC_KIND_REJECTED, c.resource_id, c.format, c.r.w, c.r.h, GPU_SC_BIND_RESOURCE);
        reply(g, j, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        return;
    }
    if ((c.format != VGPU_FMT_B8G8R8X8_UNORM && c.format != VGPU_FMT_B8G8R8A8_UNORM) || c.width == 0 || c.height == 0 || c.width > 8192 || c.height > 8192 || !rect_inside(&c.r, c.width, c.height) ||
        (u64)c.r.w * c.r.h > GPU_SC_MAX_PIXELS || c.strides[0] < 4u * c.width || (c.strides[0] & 3u) != 0 || (c.offsets[0] & 3u) != 0) {
        gpu_trace_sc_bind(g, GPU_SC_KIND_BLOB, c.resource_id, c.format, c.r.w, c.r.h, GPU_SC_BIND_FORMAT);
        reply(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    need = (u64)c.offsets[0] + (u64)(c.height - 1) * c.strides[0] + 4ull * c.width;
    if (need > r->size) {
        gpu_trace_sc_bind(g, GPU_SC_KIND_BLOB, r->id, c.format, c.r.w, c.r.h, GPU_SC_BIND_RECT);
        reply(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    if (r->fd < 0 && r->gents == NULL) {
        lkl_printf("ps5: gpu Venus blob scanout res=%u refused: neither guest pages nor a shareable fd behind it (never copied)\n", r->id);
        gpu_trace_sc_bind(g, GPU_SC_KIND_BLOB, r->id, c.format, c.r.w, c.r.h, GPU_SC_BIND_IO);
        GPU_IO_ERR(g);
        reply(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    if (sc->bound == r->id && sc->src_blob && sc->zc &&
        sc->blob_stride == c.strides[0] && sc->blob_off == c.offsets[0] &&
        sc->blob_fmt == c.format && sc->src_w == c.width && sc->src_h == c.height &&
        sc->r.x == c.r.x && sc->r.y == c.r.y &&
        sc->r.w == c.r.w && sc->r.h == c.r.h) {
        reply(g, j, VGPU_RESP_OK_NODATA);
        return;
    }
    if (!__atomic_load_n(&gpu_zc_present, __ATOMIC_RELAXED)) {
        lkl_printf("ps5: gpu blob scanout res=%u refused: zero-copy presenter disabled (never copied)\n", r->id);
        gpu_trace_sc_bind(g, GPU_SC_KIND_BLOB, r->id, c.format, c.r.w, c.r.h, GPU_SC_BIND_IO);
        GPU_IO_ERR(g);
        reply(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    {
        const struct gpu_sc_view view = { c.width, c.height, c.strides[0], c.offsets[0], c.format, c.r };

        sc_export_ahead(g, j, r, &view);
    }
    sc_unbind(g);
    e = sc_prepare_size(g, c.r.w, c.r.h);
    if (e != 0) {
        sc_export_drop(g, r);
        gpu_trace_sc_bind(g, GPU_SC_KIND_BLOB, r->id, c.format, c.r.w, c.r.h, GPU_SC_BIND_MEMORY);
        reply(g, j, VGPU_RESP_ERR_OUT_OF_MEMORY);
        return;
    }
    sc->blob_fmt = c.format;
    sc->blob_stride = c.strides[0];
    sc->blob_off = c.offsets[0];
    sc->src_w = c.width;
    sc->src_h = c.height;
    sc->src_blob = 1;
    sc->bound = r->id;
    sc->r = c.r;
    sc->last_src = 0;
    e = sc_zc_bind(g, r);
    sc_export_drop(g, r);
    if (e != 0) {
        lkl_printf("ps5: gpu Venus blob scanout export refused res=%u server=%u err=%d (never copied)\n",
                   r->id, r->srv_id, e);
        gpu_trace_sc_bind(g, GPU_SC_KIND_BLOB, r->id, c.format, c.r.w, c.r.h, GPU_SC_BIND_IO);
        sc_unbind(g);
        reply(g, j, VGPU_RESP_ERR_UNSPEC);
        return;
    }
    gpu_trace_sc_bind(g, GPU_SC_KIND_BLOB, r->id, c.format, c.r.w, c.r.h, GPU_SC_BIND_OK);
    GST_ADD(g, sc_blob_binds, 1);
    reply(g, j, VGPU_RESP_OK_NODATA);
}

static void
do_flush(struct gpu_dev *g, struct gpu_job *j)
{
    struct gpu_scanout *sc = &g->sc;
    struct vgpu_res_flush c;
    struct gpu_res *r;
    struct vgpu_rect hit, dmg;
    u32 rw, rh;

    if (jr(j, 0, &c, sizeof(c)) < sizeof(c)) {
        gpu_trace_sc_flush(g, GPU_SC_KIND_REJECTED);
        GST_ADD(g, malformed, 1);
        reply(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    GPU_PF_POINT(GPU_FRAME_ARRIVE, j->pf_id, c.resource_id, 0);
    r = sc_res(g, c.resource_id);
    if (r == NULL) {
        r = gpu_res_find(g, c.resource_id);
        if (r != NULL && r->kind != GRK_3D)
            r = NULL;
    }
    if (r != NULL) {
        rw = r->w;
        rh = r->h;
    } else {
        r = sc_blob_res(g, c.resource_id);
        if (r == NULL) {
            gpu_trace_sc_flush(g, GPU_SC_KIND_REJECTED);
            reply(g, j, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
            return;
        }
        if (sc->bound == r->id && sc->src_blob) {
            rw = sc->src_w;
            rh = sc->src_h;
        } else {                                    /* a blob that is not on the scanout: nothing to show (a flush of another framebuffer) */
            GST_ADD(g, sc_flushes, 1);
            reply(g, j, VGPU_RESP_OK_NODATA);
            return;
        }
    }
    if (!rect_inside(&c.r, rw, rh)) {
        gpu_trace_sc_flush(g, GPU_SC_KIND_REJECTED);
        reply(g, j, VGPU_RESP_ERR_INVALID_PARAMETER);
        return;
    }
    gpu_trace_sc_flush(g, r->kind == GRK_3D ? GPU_SC_KIND_3D :
                       r->kind == GRK_BLOB ? GPU_SC_KIND_BLOB : GPU_SC_KIND_2D);
    GST_ADD(g, sc_flushes, 1);
    __atomic_store_n(&gpu_st.sc_last_flush, (u64)(c.r.x & 0xffff) | (u64)(c.r.y & 0xffff) << 16 | (u64)(c.r.w & 0xffff) << 32 | (u64)(c.r.h & 0xffff) << 48, __ATOMIC_RELAXED);
    if (sc->bound != r->id || !sc->connected || !sc->pres_up) {
        reply(g, j, VGPU_RESP_OK_NODATA);
        return;
    }
    hit = rect_clip(&c.r, &sc->r);
    if (rect_empty(&hit)) {
        reply(g, j, VGPU_RESP_OK_NODATA);
        return;
    }
    dmg.x = hit.x - sc->r.x;
    dmg.y = hit.y - sc->r.y;
    dmg.w = hit.w;
    dmg.h = hit.h;
    /* A dumb framebuffer a guest GL context imported may predate the current server: its host texture is re-established lazily at the first visible flush.  One nobody imported has none (sc_res_imported). */
    if (r->kind == GRK_2D && g->config[12] == 3 &&
        g->virgl_anchor.fd >= 0 && r->ctx_gen != g->virgl_anchor_gen && sc_res_imported(g, r)) {
        struct gpu_hold h;

        gpu_hold_begin(g, &h, &g->virgl_anchor, NULL, j);
        h.sc = 1;
        (void)gpu_virgl_mirror_create(g, r);
        gpu_hold_end(g, &h);
    }
    if (sc->wait_head == NULL) {
        sc->guest_fallback = 0;
        sc->wait_due_ms = gpu_now_ms() + sc->pace_ms * GPU_SC_FRAME_WAIT_PERIODS;
    }
    j->resp_type = VGPU_RESP_OK_NODATA;
    j->plen = 0;
    j->tl0_ready = 0;
    if (sc_flush_on_tl0(j) && !j->tl0_in) {
        j->tl0_in = 1;
        tl0_append(sc, j);
    }
    GTL(GTL_ARRIVE, (sc->infl_idx >= 0 ? 1 : 0) | (__atomic_load_n(&sc->rb_state, __ATOMIC_ACQUIRE) != 0 ? 2 : 0) | (sc->wait_head != NULL ? 4 : 0));
    GPIPE_FLUSH_PARK(g, j);
    GPU_PF_WAIT(j, GPF_WAIT_FRAME_QUEUE, r->id);
    j->snext = NULL;
    if (sc->wait_tail != NULL)
        sc->wait_tail->snext = j;
    else
        sc->wait_head = j;
    sc->wait_tail = j;
    rect_union(&sc->wait_dmg, &dmg);
    if (r->kind == GRK_BLOB || r->kind == GRK_3D ||
        (r->kind == GRK_2D && g->virgl_anchor.fd >= 0 &&
         r->ctx_gen == g->virgl_anchor_gen)) {
        u32 slot;

        if (!sc->wait_writers)
            dev_memset(sc->wait_writer_seq, 0, sizeof(sc->wait_writer_seq));
        for (slot = 0; slot < GPU_CTX_TABLE; slot++) {
            struct gpu_ctx *writer = &g->ctx[slot];
            struct gpu_ring *ring;
            u64 seq;

            if (writer->state != GC_LIVE || writer->rings == NULL ||
                (r->kind == GRK_BLOB ?
                 (writer->capset_id != GPU_CAPSET_ID ||
                  (slot != r->ctx_slot && !res_has_import(r, slot))) :
                 (writer->capset_id == GPU_CAPSET_ID || !res_has_import(r, slot))))
                continue;
            ring = &writer->rings[0];
            seq = ring->tail != NULL ? ring->tail->seq : 0;
            if (writer->vs.job != NULL && writer->vs.fenced && writer->vs.ring == 0 && writer->vs.sync_value > seq)
                seq = writer->vs.sync_value;                 /* the writer's last stream is still in flight (its status is pending): its fence joins the ring only when the status is answered, but the frame it draws is already owed */
            if (seq == 0)
                continue;
            GPU_PF_POINT(GPU_FRAME_WRITER, j->pf_id, writer->id, seq);
            sc->wait_writer_seq[slot] = seq;
            sc->wait_writer_gen[slot] = writer->gen;
            sc->wait_writers = 1;
        }
    }
    sc_pump(g);
}

static u32
hash32(const u8 *p, u32 n)
{
    u32 h = 2166136261u, i;

    for (i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

static void
do_cursor(struct gpu_dev *g, struct gpu_job *j)
{
    struct gpu_scanout *sc = &g->sc;
    struct vgpu_update_cursor c;

    if (jr(j, 0, &c, sizeof(c)) < sizeof(c) || c.scanout_id != 0) {
        GST_ADD(g, malformed, 1);
        job_finish(g, j, 0);
        return;
    }
    if (j->hdr.type == VGPU_CMD_MOVE_CURSOR) {
        if (sc->pres->cursor_move != NULL)
            sc->pres->cursor_move(sc, (int)c.x, (int)c.y);
        GPIPE_CURSOR_SENT(j);
        job_finish(g, j, 0);
        return;
    }
    {
        u32 img[GPU_SC_CURSOR_DIM * GPU_SC_CURSOR_DIM];
        struct gpu_res *r = sc_res(g, c.resource_id);
        int visible = 0;

        dev_memset(img, 0, sizeof(img));
        if (r != NULL && r->nents != 0 && r->w <= GPU_SC_CURSOR_DIM && r->h <= GPU_SC_CURSOR_DIM && r->w * 4ull * r->h <= r->backing_bytes) {
            struct bk_cur cur;
            u32 row;

            bk_init(&cur, r);
            visible = 1;
            for (row = 0; row < r->h && visible; row++)
                if (bk_read(&cur, (u64)row * r->w * 4, (u8 *)&img[row * GPU_SC_CURSOR_DIM], 4ull * r->w) != 0)
                    visible = 0;
        }
        GST_ADD(g, sc_cursor_updates, 1);
        __atomic_store_n(&gpu_st.sc_cursor_hash, hash32((const u8 *)img, sizeof(img)) ^ (visible ? c.hot_x * 31u + c.hot_y * 131u + 1u : 0u), __ATOMIC_RELAXED);
        if (sc->pres->cursor != NULL)           /* the image first: its hotspot is part of the pointer position */
            sc->pres->cursor(sc, img, c.hot_x, c.hot_y, visible);
        if (sc->pres->cursor_move != NULL)      /* UPDATE_CURSOR carries the plane's position too */
            sc->pres->cursor_move(sc, (int)c.x, (int)c.y);
    }
    GPIPE_CURSOR_SENT(j);
    job_finish(g, j, 0);
}

int
sc_handle(struct gpu_dev *g, struct gpu_job *j)
{
    if (j->cursor) {
        if (g->sc.cfg_w == 0 || (j->hdr.type != VGPU_CMD_UPDATE_CURSOR && j->hdr.type != VGPU_CMD_MOVE_CURSOR))
            return 0;
        do_cursor(g, j);
        return 1;
    }
    switch (j->hdr.type) {
    case VGPU_CMD_RESOURCE_CREATE_2D:   break;
    case VGPU_CMD_SET_SCANOUT:
    case VGPU_CMD_SET_SCANOUT_BLOB:
    case VGPU_CMD_RESOURCE_FLUSH:
    case VGPU_CMD_TRANSFER_TO_HOST_2D:
    case VGPU_CMD_ATTACH_BACKING:
    case VGPU_CMD_DETACH_BACKING:       break;
    default:                            return 0;
    }
    if (g->sc.cfg_w == 0) {                         /* num_scanouts 0: a driver must not use these (2D needs a scanout-less device too in stock QEMU, but none exists here) */
        if (j->hdr.type == VGPU_CMD_SET_SCANOUT) {
            struct vgpu_set_scanout c;
            u32 got;

            dev_memset(&c, 0, sizeof(c));
            got = jr(j, 0, &c, sizeof(c));
            sc_log_set_reject(g, &c, gpu_res_find(g, c.resource_id),
                              "no-scanout", VGPU_RESP_ERR_UNSPEC, (int)got);
        }
        reply(g, j, VGPU_RESP_ERR_UNSPEC);
        return 1;
    }
    switch (j->hdr.type) {
    case VGPU_CMD_RESOURCE_CREATE_2D:   do_create_2d(g, j); break;
    case VGPU_CMD_SET_SCANOUT:          do_set_scanout(g, j); break;
    case VGPU_CMD_SET_SCANOUT_BLOB:     do_set_scanout_blob(g, j); break;
    case VGPU_CMD_RESOURCE_FLUSH:       gpu_ft_recv(g, j); do_flush(g, j); break;
    case VGPU_CMD_TRANSFER_TO_HOST_2D:  do_transfer(g, j); break;
    case VGPU_CMD_ATTACH_BACKING:       do_attach_backing(g, j); break;
    case VGPU_CMD_DETACH_BACKING:       do_detach_backing(g, j); break;
    }
    return 1;
}

/* ---- the headless presenter -------------------------------------------------------------------------------------------------------------------------------- */

static void
tp_free(struct gpu_scanout *sc)
{
    u32 i;

    for (i = 0; i < GPU_SC_NBUF; i++) {
        dev_free(sc->tp.buf[i]);
        sc->tp.buf[i] = NULL;
    }
    sc->tp.pending = 0;
    sc->tp.size = 0;
}

static int
tp_resize(struct gpu_scanout *sc, u32 w, u32 h)
{
    u32 i;

    tp_free(sc);
    sc->tp.size = w * 4u * h;
    for (i = 0; i < GPU_SC_NBUF; i++) {
        sc->tp.buf[i] = dev_alloc(sc->tp.size);
        if (sc->tp.buf[i] == NULL) {
            tp_free(sc);
            return GB_ENOMEM;
        }
    }
    return 0;
}

static u8 *
tp_buf(struct gpu_scanout *sc, u32 idx)
{
    return sc->tp.buf[idx];
}

static int
tp_present(struct gpu_scanout *sc, u32 idx, const struct vgpu_rect *damage)
{
    (void)damage;
    if (sc->crc_on)
        __atomic_store_n(&gpu_st.sc_crc, hash_frame(sc->tp.buf[idx], sc->tp.size), __ATOMIC_RELAXED);
    sc->tp.pending = 1;
    sc->tp.due_ms = gpu_now_ms() + sc->pace_ms;
    return 0;
}

#ifdef LKL_DEV_TEST
u32 gpu_test_img_refuse;
u32 gpu_test_frame_swallow;
#endif
static int
tp_img_slot(struct gpu_scanout *sc, u64 handle)
{
    u32 i;

    for (i = 0; i < GPU_ZC_CACHE; i++)
        if (sc->tp.img[i] == handle && handle != 0)
            return (int)i;
    return -1;
}

static int
tp_img_import(struct gpu_scanout *sc, u64 handle, const u32 *desc, u32 n, u32 w, u32 h)
{
    int i;

    (void)desc; (void)n; (void)w; (void)h;
#ifdef LKL_DEV_TEST
    if (__atomic_load_n(&gpu_test_img_refuse, __ATOMIC_RELAXED))
        return GB_EINVAL;
#endif
    if (tp_img_slot(sc, handle) >= 0)
        return 0;
    for (i = 0; i < (int)GPU_ZC_CACHE; i++)
        if (sc->tp.img[i] == 0) {
            sc->tp.img[i] = handle;
            sc->tp.img_pending[i] = 0;
            sc->tp.img_imports++;
            return 0;
        }
    return GB_ENOMEM;
}

static int
tp_img_ready(struct gpu_scanout *sc, u64 handle, u32 seq, const struct vgpu_rect *damage)
{
    int i = tp_img_slot(sc, handle);

    (void)damage;
    if (i < 0)
        return GB_EINVAL;
    if (sc->tp.img_pending[i])
        return GB_EAGAIN;                           /* one frame in flight per image */
    sc->tp.img_seq[i] = seq;
    sc->tp.img_pending[i] = 1;
    sc->tp.img_due[i] = gpu_now_ms() + sc->pace_ms;
    return 0;
}

static void
tp_img_release(struct gpu_scanout *sc, u64 handle)
{
    int i = tp_img_slot(sc, handle);

    if (i >= 0) {
        sc->tp.img[i] = 0;
        sc->tp.img_pending[i] = 0;
        sc->tp.img_releases++;
    }
}

static u64
tp_deadline(struct gpu_scanout *sc)
{
    u64 d = sc->tp.pending ? sc->tp.due_ms : 0;
    u32 i;

    for (i = 0; i < GPU_ZC_CACHE; i++)
        if (sc->tp.img_pending[i] && (d == 0 || sc->tp.img_due[i] < d))
            d = sc->tp.img_due[i];
    return d;
}

static void
tp_tick(struct gpu_scanout *sc, u64 now)
{
    {
        u32 i;

        for (i = 0; i < GPU_ZC_CACHE; i++)
            if (sc->tp.img_pending[i] && now >= sc->tp.img_due[i]) {
                sc->tp.img_pending[i] = 0;
                gpu_sc_img_done(sc->g, sc->tp.img[i], sc->tp.img_seq[i]);
                gpu_sc_img_idle(sc->g);
                return;
            }
    }
    if (!sc->tp.pending || now < sc->tp.due_ms)
        return;
#ifdef LKL_DEV_TEST
    if (__atomic_load_n(&gpu_test_frame_swallow, __ATOMIC_RELAXED))
        return;
#endif
    sc->tp.pending = 0;
    if (sc->shown >= 0)
        gpu_sc_buf_release(sc->g, (u32)sc->shown);  /* the compositor released the previous buffer when it took the new one */
    gpu_sc_frame_done(sc->g);
}

static void
tp_close(struct gpu_scanout *sc)
{
    tp_free(sc);
}

static const struct gpu_pres_ops tp_ops = {
    .resize = tp_resize,
    .buf = tp_buf,
    .present = tp_present,
    .deadline_ms = tp_deadline,
    .tick = tp_tick,
    .close = tp_close,
    .img_import = tp_img_import,
    .img_ready = tp_img_ready,
    .img_release = tp_img_release,
};

/* ---- lifecycle -------------------------------------------------------------------------------------------------------------------------------------------------- */

void
sc_init(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;

    dev_memset(sc, 0, sizeof(*sc));
    sc->g = g;
    sc->rb_conn.fd = -1;
    sc->shown = -1;
    sc->infl_idx = -1;
    sc->img_cur = -1;
    sc->cfg_w = g->cfg.scanout_w;
    sc->cfg_h = g->cfg.scanout_h;
    if (sc->cfg_w == 0)
        return;
    sc->pace_ms = 1000u / (g->cfg.scanout_hz != 0 ? g->cfg.scanout_hz : 60u);
    sc->crc_on = (g->cfg.flags & LKL_GPU_F_SCANOUT_CRC) != 0;
    if (g->cfg.wl_name[0] != '\0') {                 /* the Wayland surface presenter: the display exists while the outer compositor answers */
        if (wl_attach(g) != 0) {
            sc->cfg_w = sc->cfg_h = 0;              /* no memory: the device comes up without a scanout */
            return;
        }
        sc->pres = &wl_pres_ops;
        sc->connected = 0;
    } else {
        sc->pres = &tp_ops;
        sc->headless = 1;
        sc->connected = 1;                          /* the headless presenter is always connected */
    }
    sc_reset_buffers(sc);
}

/* The 3D readback executor exists once virgl does (the capsets of the guest's SET_LIMITS, docs/PS5_GPU_GUEST_MEMORY.md). */
int
sc_rb_thread_start(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;

    if (sc->pres == NULL || g->config[12] != 3 || sc->rb_thread_up)
        return 0;
    sc->rb_thread = dev_thread_create(sc_readback_main, g);
    if (sc->rb_thread == 0)
        return GB_ENOMEM;
    sc->rb_thread_up = 1;
    GST_ADD(g, nthreads, 1);
    DEV_ATOMIC_ADD(&dev_stats.nworkers, 1);
    return 0;
}

int
sc_start(struct gpu_dev *g)
{
    int e = sc_rb_thread_start(g);

    if (e != 0)
        return e;
    g->sc.started = 1;
    return 0;
}

void
sc_stop(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;

    if (sc->pres == NULL)
        return;
    if (sc->rb_thread_up) {
        __atomic_store_n(&sc->rb_stop, 1, __ATOMIC_RELEASE);
        __atomic_add_fetch(&sc->rb_kick, 1, __ATOMIC_SEQ_CST);
        lkl_host_wake(&sc->rb_kick);
        dev_ops->thread_join(sc->rb_thread);
        sc->rb_thread_up = 0;
        GST_SUB(g, nthreads, 1);
        DEV_ATOMIC_SUB(&dev_stats.nworkers, 1);
    }
    vt_close(g, &sc->rb_conn);
    sc->rb_keep = 0;
    sc->rb_close_after = 0;
    dev_free(sc->rb_pixels);
    sc->rb_pixels = NULL;
    sc->rb_capacity = 0;
    dev_free(sc->virgl_tmp);
    sc->virgl_tmp = NULL;
    sc->virgl_tmp_bytes = 0;
    dev_free(sc->upload_tmp);
    sc->upload_tmp = NULL;
    sc->upload_tmp_bytes = 0;
    sc->connected = 0;
    sc_complete_all(g);
    if (sc->pres->close != NULL)
        sc->pres->close(sc);
    sc->pres_up = 0;
}

u64
sc_deadline_ms(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;
    u64 d;

    if (!sc->started || sc->pres == NULL)
        return 0;
    d = sc->pres->deadline_ms != NULL ? sc->pres->deadline_ms(sc) : 0;
    if (sc->infl_idx >= 0 && sc->infl_due_ms &&
        (d == 0 || sc->infl_due_ms < d))
        d = sc->infl_due_ms;
    if (sc->wait_head != NULL && sc->wait_due_ms &&
        (!sc->wait_writers || (sc->infl_idx >= 0 && !sc->infl_due_ms)) &&
        (d == 0 || sc->wait_due_ms < d))
        d = sc->wait_due_ms;
    return d;
}

/* The non-image presenter is headless today: clearing its pending synthetic
 * callback invalidates the old frame before the buffer slots are reused.
 * Never reuse a real presenter's buffer without first invalidating its old
 * callback, or a late callback could complete the next guest flip. */
static void
sc_frame_missed(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;

    if (!sc->headless || sc->infl_idx < 0 || ++sc->frame_misses < 2)
        return;
    sc->frame_misses = 0;
    if (!sc->frame_reset_logged) {
        lkl_printf("ps5: gpu scanout: frame callback missing twice; resetting presenter buffers\n");
        sc->frame_reset_logged = 1;
    }
    sc->tp.pending = 0;
    sc_reset_buffers(sc);
    sc_pump(g);
}

void
sc_tick(struct gpu_dev *g)
{
    struct gpu_scanout *sc = &g->sc;
    struct gpu_job *j;
    u64 now, presenter_due;

    if (!sc->started || sc->pres == NULL)
        return;
    presenter_due = sc->pres->deadline_ms != NULL ? sc->pres->deadline_ms(sc) : 0;
    if (!presenter_due && (!sc->infl_due_ms || sc->infl_idx < 0) &&
        (!sc->wait_due_ms || sc->wait_head == NULL ||
         (sc->wait_writers && (sc->infl_idx < 0 || sc->infl_due_ms))))
        return;
    now = gpu_now_ms();
    if (sc->pres->tick != NULL && presenter_due) {
        lkl_u64 ft0 = lkl_ft_tsc();

        sc->pres->tick(sc, now);
        LKL_FT_END("gpu.tick", ft0);
    }
    /* Give the presenter its due callback first. A missed callback cannot
     * keep either the committed flush or the next queued flip until DRM's
     * ten-second commit timeout. Error replies still echo the flip fence. */
    if (sc->infl_idx >= 0 && sc->infl_due_ms && now >= sc->infl_due_ms) {
        sc->infl_due_ms = 0;
        if (sc->zc) {
            gpu_sc_img_timeout(g, sc->img_handle, sc->img_seq);
        } else {
            GPU_PF_DO(sc_pf_end(sc, GPF_FRAME_TIMEOUT));
            GPIPE_NOTE(GPN_DROPPED);
            for (j = sc->infl_head; j != NULL; j = j->snext)
                j->resp_type = VGPU_RESP_ERR_UNSPEC;
            list_complete(g, &sc->infl_head, &sc->infl_tail);
            sc_frame_missed(g);
            /* Leave the old slot reserved until its callback or a bounded
             * presenter reset invalidates that callback before reuse. */
        }
    }
    if (sc->wait_head != NULL && sc->wait_due_ms &&
        (!sc->wait_writers || (sc->infl_idx >= 0 && !sc->infl_due_ms)) &&
        now >= sc->wait_due_ms) {
        GPU_PF_DO(sc_pf_gates(sc, 0));
        GPIPE_NOTE(GPN_DROPPED);
        for (j = sc->wait_head; j != NULL; j = j->snext)
            j->resp_type = VGPU_RESP_ERR_UNSPEC;
        list_complete(g, &sc->wait_head, &sc->wait_tail);
        dev_memset(&sc->wait_dmg, 0, sizeof(sc->wait_dmg));
        sc->wait_due_ms = 0;
        sc->wait_writers = 0;
        sc_frame_missed(g);
    }
}
