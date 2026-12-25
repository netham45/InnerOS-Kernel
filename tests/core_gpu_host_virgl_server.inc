/* Minimal vtest virgl/vrend stand-in: global handles, per-connection refs, block
 * layout query, and socket-backed transfers.  Only the test's RGBA and R8
 * formats are emulated; real format geometry comes from the renderer. */
#define SRV_VIRGL_MAX 1024
struct srv_virgl_res {
    u32 id, width, height, depth, bpp, refs, flags;
    u64 backing_bytes;
    u8 *pixels;
    u64 pix_bytes;                           /* the mapping's size (pixels come from mmap(MAP_NORESERVE), see srv_lazy_alloc) */
    u8 *staging;
    u64 staging_bytes;                       /* the same for the staging */
    struct { u64 off; u32 len; } *runs;      /* ATTACH_RUNS: offsets into the test guest RAM (the iov IS the guest pages; the wire carries their physical addresses, srv_pa_off) */
    u64 storage;                             /* CREATE_GLOBAL_STORAGE: guest bytes its GPU memory is (core_gpu_host_guest.inc) */
    u32 runs_total, runs_have;
};
static struct srv_virgl_res srv_virgl_res[SRV_VIRGL_MAX];
static void srv_guest_storage_gone_locked(u32 id, u64 bytes);
static void srv_guest_res_gone_locked(u32 id);
static long long srv_pa_off(u64 pa, u32 len);

/* The mock renderer's pixels and staging are LAZY zero pages (mmap MAP_NORESERVE), not a committed calloc(): the create-limits test makes a 1 GiB resource whose pixels it never touches, and a real 1 GiB calloc under TSAN /
 * a loaded gate returned NULL (ENOMEM) and failed the test for a reason outside the code under test.  A failure is still reported as the server's ENOMEM. */
static u8 *srv_lazy_alloc(u64 *size, u64 bytes)
{
    void *p = mmap(NULL, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

    if (p == MAP_FAILED)
        return NULL;
    *size = bytes;
    return p;
}

static void srv_lazy_free(u8 **p, u64 *size)
{
    if (*p != NULL)
        munmap(*p, (size_t)*size);
    *p = NULL;
    *size = 0;
}
static int srv_virgl_fail_rearm;
static int srv_virgl_fail_backing;
static u64 srv_virgl_backing_bytes;

static struct srv_virgl_res *srv_virgl_find_locked(u32 id)
{
    int i;

    for (i = 0; i < SRV_VIRGL_MAX; i++)
        if (srv_virgl_res[i].id == id)
            return &srv_virgl_res[i];
    return NULL;
}

static void srv_virgl_unref_locked(u32 id)
{
    struct srv_virgl_res *r = srv_virgl_find_locked(id);

    if (r && r->refs && --r->refs == 0) {
        srv_guest_storage_gone_locked(id, r->storage);
        srv_virgl_backing_bytes -= r->backing_bytes;
        srv_lazy_free(&r->staging, &r->staging_bytes);
        free(r->runs);
        srv_lazy_free(&r->pixels, &r->pix_bytes);
        memset(r, 0, sizeof(*r));
    }
}

static void srv_virgl_fini(void)
{
    int i;

    for (i = 0; i < SRV_VIRGL_MAX; i++) {
        srv_lazy_free(&srv_virgl_res[i].pixels, &srv_virgl_res[i].pix_bytes);
        srv_lazy_free(&srv_virgl_res[i].staging, &srv_virgl_res[i].staging_bytes);
        free(srv_virgl_res[i].runs);
        memset(&srv_virgl_res[i], 0, sizeof(srv_virgl_res[i]));
    }
    srv_virgl_backing_bytes = 0;
}

static int srv_virgl_ref_locked(struct srv_conn *c, struct srv_virgl_res *r)
{
    int i;

    for (i = 0; i < SRV_MAXRES; i++)
        if (c->res[i].used && c->res[i].id == r->id)
            return EEXIST;
    for (i = 0; i < SRV_MAXRES; i++)
        if (!c->res[i].used) {
            c->res[i].used = 1;
            c->res[i].id = r->id;
            c->res[i].fd = -1;
            r->refs++;
            return 0;
        }
    return ENOMEM;
}

static int srv_virgl_has_ref(struct srv_conn *c, u32 id)
{
    int i;

    for (i = 0; i < SRV_MAXRES; i++)
        if (c->res[i].used && c->res[i].id == id && c->res[i].fd == -1)
            return 1;
    return 0;
}

/* A stand-in draw is decoded on SUBMIT_CMD2, but reaches a shared texture
 * only when the writer's sync signals.  An anchor GET before that signal
 * observes the old pixels; the test can detect a missing cross-socket fence. */
static void srv_virgl_finish_draw_locked(struct srv_conn *c)
{
    struct srv_virgl_res *r = srv_virgl_find_locked(c->draw_id);
    u32 x, y;

    if (r == NULL || r->bpp != 4)
        return;
    for (y = 0; y < r->height; y++)
        for (x = 0; x < r->width; x++) {
            u8 *p = r->pixels + ((u64)(r->flags & 1u ? r->height - 1 - y : y) * r->width + x) * 4u;

            p[0] = (u8)c->draw_color ^ (u8)y;
            p[1] = (u8)(c->draw_color >> 8) ^ (u8)x;
            p[2] = (u8)(c->draw_color >> 16);
            p[3] = (u8)(c->draw_color >> 24);
        }
    c->draw_id = 0;
}

/* Input matches the 0x103 10-word request.  The output is [errno, bytes,
 * row_bytes, block_rows, effective_stride, effective_layer_stride]. */
static void srv_virgl_layout_locked(struct srv_conn *c, const u32 *p, u32 l[6])
{
    struct srv_virgl_res *r = srv_virgl_find_locked(p[0]);
    u64 row, stride, layer, size;

    memset(l, 0, 24);
    l[0] = EINVAL;
    if (!r || !srv_virgl_has_ref(c, p[0]) || p[1] != 0 ||
        !p[5] || !p[6] || !p[7] || p[2] >= r->width || p[5] > r->width - p[2] ||
        p[3] >= r->height || p[6] > r->height - p[3] ||
        p[4] >= r->depth || p[7] > r->depth - p[4])
        return;
    row = (u64)p[5] * r->bpp;
    stride = p[8] ? p[8] : (u64)r->width * r->bpp;
    layer = p[9] ? p[9] : stride * r->height;
    size = (u64)(p[7] - 1) * layer + (u64)(p[6] - 1) * stride + row;
    if (stride < row || layer < (u64)(p[6] - 1) * stride + row ||
        size > UINT32_MAX || size > (1u << 30))
        return;
    l[0] = 0;
    l[1] = (u32)size;
    l[2] = (u32)row;
    l[3] = p[6];
    l[4] = (u32)stride;
    l[5] = (u32)layer;
}

/* Does the resource have a complete backing, staged or in place? */
static int srv_back_live(const struct srv_virgl_res *r)
{
    return r->staging != NULL || (r->runs != NULL && r->runs_have == r->runs_total);
}

/* Copy n bytes between `buf` and the backing at byte offset `off` (to_backing: buf -> backing).  In place this walks the runs of the test guest RAM; 0 = out of range. */
static int srv_back_xfer(const struct srv_virgl_res *r, u64 off, u8 *buf, u32 n, int to_backing)
{
    u64 pos = 0;
    u32 i;

    if (r->staging != NULL) {
        if (off > r->backing_bytes || n > r->backing_bytes - off)
            return 0;
        if (to_backing)
            memcpy(r->staging + off, buf, n);
        else
            memcpy(buf, r->staging + off, n);
        return 1;
    }
    for (i = 0; i < r->runs_have && n != 0; i++) {
        if (off < pos + r->runs[i].len) {
            u32 take = (u32)(pos + r->runs[i].len - off);
            u8 *at = (u8 *)lkl_host_ram_base() + r->runs[i].off + (off - pos);

            if (take > n)
                take = n;
            if (to_backing)
                memcpy(at, buf, take);
            else
                memcpy(buf, at, take);
            buf += take;
            off += take;
            n -= take;
        }
        pos += r->runs[i].len;
    }
    return n == 0;
}

/* Tiny vrend command-stream TRANSFER3D and COPY_TRANSFER3D: unlike public
 * GET/PUT, these transfer through the renderer's persistent backing iov. */
static int srv_virgl_stream_locked(struct srv_conn *c, const u32 *words, u32 count)
{
    u32 pos = 0;

    while (pos < count) {
        u32 h = words[pos++], n = h >> 16;
        const u32 *v;
        u32 req[10], layout[6], z, y, opcode = h & 255u, offset, direction;
        struct srv_virgl_res *r, *stage;

        if (n > count - pos)
            return 0;
        v = words + pos;
        pos += n;
        if (opcode != 43u && opcode != 45u)
            continue;
        if ((opcode == 43u ? (n != 13 || (v[12] != 1 && v[12] != 2)) :
                             (n != 14 || (v[13] & ~3u) != 0)) ||
            (h & 0xff00u) != 0)
            return 0;
        direction = opcode == 43u ? v[12] : ((v[13] & 2u) ? 2u : 1u);
        offset = opcode == 43u ? v[11] : v[12];
        req[0] = v[0]; req[1] = v[1];
        req[2] = v[5]; req[3] = v[6]; req[4] = v[7];
        req[5] = v[8]; req[6] = v[9]; req[7] = v[10];
        req[8] = v[3]; req[9] = v[4];
        srv_virgl_layout_locked(c, req, layout);
        r = srv_virgl_find_locked(v[0]);
        stage = srv_virgl_find_locked(opcode == 43u ? v[0] : v[11]);
        if (layout[0] != 0 || r == NULL || stage == NULL ||
            !srv_virgl_has_ref(c, stage->id) || !srv_back_live(stage) ||
            offset > stage->backing_bytes ||
            layout[1] > stage->backing_bytes - offset)
            return 0;
        for (z = 0; z < v[10]; z++)
            for (y = 0; y < layout[3]; y++) {
                u8 *pix = r->pixels +
                    (((u64)(v[7] + z) * r->height + v[6] + y) * r->width + v[5]) * r->bpp;
                u64 at = offset + (u64)z * layout[5] + (u64)y * layout[4];

                if (!srv_back_xfer(stage, at, pix, layout[2], direction != 1))
                    return 0;
            }
        __atomic_add_fetch(&S.stream_exec, 1, __ATOMIC_SEQ_CST);        /* one transfer opcode executed */
    }
    return 1;
}

static void srv_scanout_add_locked(struct srv_conn *c, u32 id, u32 handle)
{
    for (unsigned i = 0; i < sizeof(S.scanout_alias) / sizeof(S.scanout_alias[0]); i++)
        if (!S.scanout_alias[i].id) {
            S.scanout_alias[i].conn = c->id;
            S.scanout_alias[i].id = id;
            S.scanout_alias[i].handle = handle;
            __atomic_add_fetch(&S.scanout_live, 1, __ATOMIC_SEQ_CST);
            return;
        }
    abort();
}

static unsigned srv_scanout_drop_locked(struct srv_conn *c, u32 id, u32 handle, int dumb)
{
    unsigned dropped = 0;

    for (unsigned i = 0; i < sizeof(S.scanout_alias) / sizeof(S.scanout_alias[0]); i++)
        if (S.scanout_alias[i].id && S.scanout_alias[i].conn == c->id &&
            (handle ? S.scanout_alias[i].handle == handle :
             S.scanout_alias[i].id == id && (S.scanout_alias[i].handle == 0x5d0001u) == dumb)) {
            S.scanout_alias[i].id = 0;
            ++dropped;
            if (handle)
                break;
        }
    if (dropped)
        __atomic_sub_fetch(&S.scanout_live, (int)dropped, __ATOMIC_SEQ_CST);
    return dropped;
}

/* A connection's reference goes: a blob's object, a vrend reference, a guest-page blob (fd -2: unmapped with it) or an import of one (fd -3: nothing of its own). */
static void srv_retire_ref_locked(struct srv_res *ref)
{
    if (ref->fd >= 0)
        close(ref->fd);
    else if (ref->fd == -1)
        srv_virgl_unref_locked(ref->id);
    else if (ref->fd == -2)
        srv_guest_res_gone_locked(ref->id);
    ref->used = 0;
}

/* Snapshot proofs (GET_PARAM 0x10A5 = 2): a REF / BACKING / OWNER proof waits for the work the stream had started when the request arrived (the nonce is retried unchanged), not for later work.
 * The renderer keeps up with the stream unless the test holds it (S.gpu_hold); srv_gpu_retire_upto then retires work to a given count. */
static int srv_proof_pending(struct srv_conn *c, const u32 *p)
{
    u64 nonce = p[2] | ((u64)p[3] << 32), work = __atomic_load_n(&c->work_seq, __ATOMIC_SEQ_CST);
    int pending;

    pthread_mutex_lock(&S.mu);
    if (c->ret_nonce != nonce) {
        c->ret_nonce = nonce;
        c->ret_snap = work;
    }
    if (S.gpu_hold != c->id + 1)
        c->retired_seq = work;
    pending = c->retired_seq < c->ret_snap;
    if (!pending && __atomic_load_n(&S.proof_jitter, __ATOMIC_RELAXED) > 0) {
        c->jit = c->jit * 1103515245u + 12345u + (u32)c->id;
        pending = (int)((c->jit >> 16) % 100u) < __atomic_load_n(&S.proof_jitter, __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&S.mu);
    return pending;
}

static struct srv_conn *srv_conn_by_id(int id);
/* Test control of one stream's renderer: hold it (it retires nothing by itself), retire its work up to `seq` started spans, release it, and read how many spans it has started. */
static void srv_gpu_hold(int conn)
{
    pthread_mutex_lock(&S.mu);
    S.gpu_hold = conn + 1;
    pthread_mutex_unlock(&S.mu);
}

static void srv_gpu_retire_upto(int conn, u64 seq)
{
    struct srv_conn *c;

    pthread_mutex_lock(&S.mu);
    c = srv_conn_by_id(conn);
    if (c != NULL && seq > c->retired_seq)
        c->retired_seq = seq;
    pthread_mutex_unlock(&S.mu);
}

static void srv_gpu_release(void)
{
    pthread_mutex_lock(&S.mu);
    S.gpu_hold = 0;
    pthread_mutex_unlock(&S.mu);
}

static u64 srv_conn_work(int conn)
{
    struct srv_conn *c = srv_conn_by_id(conn);

    return c != NULL ? __atomic_load_n(&c->work_seq, __ATOMIC_SEQ_CST) : 0;
}

static int srv_virgl_retire(struct srv_conn *c, const u32 *p, u32 n)
{
    const unsigned count = sizeof(c->res) / sizeof(c->res[0]);
    struct srv_virgl_res *r;
    unsigned i;
    int fault;
    u32 reply[5];

    if (n != 4 || p[0] < 1 || p[0] > 5)
        return 0;
    reply[0] = 0;
    memcpy(reply + 1, p, 4 * sizeof(*p));
    fault = __atomic_exchange_n(&S.retire_fault, 0, __ATOMIC_SEQ_CST);
    if (fault == 3)
        return 0;
    if (fault == 1) {
        reply[0] = 2;
    } else if (fault == 2) {
        reply[3] ^= 1u;                    /* a forged/stale DONE does not release storage */
    } else if (p[0] >= VT_RET_REF && p[0] <= VT_RET_OWNER && srv_proof_pending(c, p)) {
        reply[0] = 1;                      /* the work started before the request has not retired */
    } else if (__atomic_load_n(&S.retire_hold_kind, __ATOMIC_RELAXED) == (int)p[0] &&
               (__atomic_load_n(&S.retire_hold_conn, __ATOMIC_RELAXED) == -1 ||
                __atomic_load_n(&S.retire_hold_conn, __ATOMIC_RELAXED) == c->id)) {
        reply[0] = 1;
    } else {
        pthread_mutex_lock(&S.mu);
        r = srv_virgl_find_locked(p[1]);
        for (i = 0; i < count && (!c->res[i].used || c->res[i].id != p[1]); i++)
            ;
        if (p[0] == 4) {                   /* CLOSE */
            for (i = 0; i < count; i++)
                if (c->res[i].used)
                    srv_retire_ref_locked(&c->res[i]);
            c->ctx_inited = 0;
        } else if (p[0] == 5) {            /* DUMB alias-only, no renderer ID required */
            srv_scanout_drop_locked(c, p[1], 0, 1);
        } else if (i == count) {
            reply[0] = 2;
        } else if (p[0] == 3 && r && r->refs != 1) {
            reply[0] = 1;                 /* final owner cannot certify an importer drop */
        } else if (p[0] == 2) {
            if (!r) {
                reply[0] = 2;
            } else {
                srv_scanout_drop_locked(c, p[1], 0, 0);
                srv_virgl_backing_bytes -= r->backing_bytes;
                r->backing_bytes = 0;
                srv_lazy_free(&r->staging, &r->staging_bytes);
                free(r->runs);
                r->runs = NULL;
                r->runs_total = r->runs_have = 0;
            }
        } else {
            if (p[0] == 3)
                srv_scanout_drop_locked(c, p[1], 0, 0);
            srv_retire_ref_locked(&c->res[i]);
        }
        pthread_mutex_unlock(&S.mu);
    }
    srv_reply(c, 0x110, reply, 5);
    return 1;
}

/* RETIRE_LIST of REF or OWNER proofs: each entry waits for the work the stream had started when the frame it names arrived, and is answered by itself. */
static int srv_retire_list(struct srv_conn *c, const u32 *p, u32 n)
{
    const unsigned count = sizeof(c->res) / sizeof(c->res[0]);
    const u64 work = __atomic_load_n(&c->work_seq, __ATOMIC_SEQ_CST);
    u64 bits[3] = {0};
    u32 reply[6];
    __typeof__(c->rlist[0]) list[VT_RETIRE_LIST_MAX];

    if (!__atomic_load_n(&S.retire_lists, __ATOMIC_RELAXED) || n < 5 || p[0] == 0 || p[0] > VT_RETIRE_LIST_MAX || n != 3 + 3 * p[0] || (p[2] != VT_RET_REF && p[2] != VT_RET_OWNER))
        return 0;
    pthread_mutex_lock(&S.mu);
    if (c->nrseq == 0 || c->rseq[(c->nrseq - 1) % 64].work != work) {
        c->rseq[c->nrseq % 64].frame = p[1];
        c->rseq[c->nrseq++ % 64].work = work;
    }
    if (S.gpu_hold != c->id + 1)
        c->retired_seq = work;
    for (u32 i = 0; i < p[0]; i++) {
        unsigned k;

        list[i].id = p[3 + 3 * i];
        list[i].number = p[4 + 3 * i];
        list[i].status = VT_PROOF_PENDING;
        for (k = c->nrseq; k > 1 && c->nrseq - k < 63 && c->rseq[(k - 1) % 64].frame > p[5 + 3 * i]; k--)
            ;
        list[i].snap = c->rseq[(k - 1) % 64].work;
        for (k = 0; k < c->nrlist; k++)
            if (c->rlist[k].number == list[i].number && c->rlist[k].id == list[i].id)
                list[i] = c->rlist[k];
        if (list[i].status == VT_PROOF_PENDING && c->retired_seq >= list[i].snap && __atomic_load_n(&S.list_stuck, __ATOMIC_RELAXED) != list[i].id) {
            const struct srv_virgl_res *r = srv_virgl_find_locked(list[i].id);

            for (k = 0; k < count && (!c->res[k].used || c->res[k].id != list[i].id); k++)
                ;
            if (k == count) {
                list[i].status = VT_PROOF_REFUSED;
            } else if (p[2] == VT_RET_REF || r == NULL || r->refs == 1) {      /* the owner's release waits for the importers */
                list[i].status = VT_PROOF_DONE;
                if (p[2] == VT_RET_OWNER)
                    srv_scanout_drop_locked(c, list[i].id, 0, 0);
                srv_retire_ref_locked(&c->res[k]);
            }
        }
        bits[list[i].status] |= 1ull << i;
    }
    memcpy(c->rlist, list, p[0] * sizeof(list[0]));
    c->nrlist = p[0];
    pthread_mutex_unlock(&S.mu);
    reply[0] = p[0];
    reply[1] = p[1];
    reply[2] = (u32)bits[VT_PROOF_DONE];
    reply[3] = (u32)(bits[VT_PROOF_DONE] >> 32);
    reply[4] = (u32)bits[VT_PROOF_REFUSED];
    reply[5] = (u32)(bits[VT_PROOF_REFUSED] >> 32);
    srv_reply(c, 0x129, reply, 6);
    return 1;
}

/* Returns 0 only for an invalid command (server closes the connection). */
static int srv_virgl_dispatch(struct srv_conn *c, u32 cmd, const u32 *p, u32 n)
{
    u32 status = 0, i;

    if (!S.virgl_mode || !c->ctx_inited || c->capset_id == 4)
        return 0;
    if (cmd == 0x110)
        return srv_virgl_retire(c, p, n);
    if (cmd == 0x129)
        return srv_retire_list(c, p, n);
    if (cmd == 0x102) {                     /* CREATE_GLOBAL, on the device anchor */
        struct srv_virgl_res *r = NULL;
        u64 bytes;
        u32 bpp;

        if (n != 11 || !p[0] || p[0] >= 0x80000000u || !p[4] || !p[5] || !p[6])
            return 0;
        bpp = p[1] == 0 ? 1 :
              (p[2] == 1 || p[2] == 2 || p[2] == 3 || p[2] == 4 ||
               p[2] == 67 || p[2] == 68 || p[2] == 121 || p[2] == 134 ? 4 :
               p[2] == 64 ? 1 : 0);
        bytes = (u64)p[4] * p[5] * p[6] * bpp;
        pthread_mutex_lock(&S.mu);
        if (srv_virgl_find_locked(p[0]))
            status = EEXIST;
        else if (!bpp || bytes > (1u << 30) || !bytes)
            status = EINVAL;
        else {
            for (i = 0; i < SRV_VIRGL_MAX; i++)
                if (!srv_virgl_res[i].id) {
                    r = &srv_virgl_res[i];
                    break;
                }
            if (!r)
                status = ENOMEM;
            else {
                r->pixels = srv_lazy_alloc(&r->pix_bytes, bytes);
                if (!r->pixels)
                    status = ENOMEM;
                else {
                    r->id = p[0];
                    r->width = p[4];
                    r->height = p[5];
                    r->depth = p[6];
                    r->bpp = bpp;
                    r->flags = p[10];
                    status = (u32)srv_virgl_ref_locked(c, r);
                    if (status) {
                        srv_lazy_free(&r->pixels, &r->pix_bytes);
                        memset(r, 0, sizeof(*r));
                    }
                }
            }
        }
        pthread_mutex_unlock(&S.mu);
        if (__atomic_exchange_n(&srv_virgl_fail_rearm, 0, __ATOMIC_SEQ_CST))
            __atomic_store_n(&kq_fail_add, EIO, __ATOMIC_SEQ_CST);
        srv_reply(c, cmd, &status, 1);
        return 1;
    }
    if (cmd == 0x101) {                     /* ATTACH_GLOBAL, shared with a ctx */
        struct srv_virgl_res *r;

        if (n != 1)
            return 0;
        pthread_mutex_lock(&S.mu);
        r = srv_virgl_find_locked(p[0]);
        status = r ? (u32)srv_virgl_ref_locked(c, r) : ENOENT;
        pthread_mutex_unlock(&S.mu);
        srv_reply(c, cmd, &status, 1);
        return 1;
    }
    if (cmd == 0x10B) {                     /* SCANOUT_EXPORT [global id] -> [errno, N, handle lo, hi, w2..] */
        struct srv_virgl_res *r;
        u32 reply[2 + 8] = { 0, 8, 0, 0 };
        u32 st = 0;

        if (!__atomic_load_n(&S.scanout_support, __ATOMIC_RELAXED) || n != 1)
            return 0;
        pthread_mutex_lock(&S.mu);
        r = srv_virgl_find_locked(p[0]);
        if (!r || !srv_virgl_has_ref(c, p[0]))
            st = ENOENT;
        else if (__atomic_load_n(&S.scanout_status, __ATOMIC_RELAXED)) {
            st = (u32)__atomic_exchange_n(&S.scanout_status, 0, __ATOMIC_SEQ_CST);
        } else {
            reply[2] = 0x5c0000u + p[0];                /* handle lo: unique per resource id; hi = generation 1 */
            reply[3] = 1;
            reply[4] = r->width; reply[5] = r->height; reply[6] = 0x34325258; reply[7] = 0; reply[8] = 0; reply[9] = 0xd0d0;
            srv_scanout_add_locked(c, p[0], reply[2]);
        }
        pthread_mutex_unlock(&S.mu);
        if (st != 0) {
            reply[0] = st;
            reply[1] = 0;
            srv_reply(c, cmd, reply, 2);
        } else {
            srv_reply(c, cmd, reply, 10);
        }
        return 1;
    }
    if (cmd == 0x10E) {                     /* SCANOUT_DUMB_BEGIN [w, h, stride, fmt, total, id] */
        u32 reply[3] = { 0, 0, 0 };

        if (__atomic_load_n(&S.scanout_support, __ATOMIC_RELAXED) < 2 || n != 6 || !p[5])
            return 0;
        if (__atomic_load_n(&S.scanout_status, __ATOMIC_RELAXED)) {
            reply[0] = (u32)__atomic_exchange_n(&S.scanout_status, 0, __ATOMIC_SEQ_CST);
            srv_reply(c, cmd, reply, 1);
            return 1;
        }
        if (!p[0] || !p[1] || p[2] < p[0] * 4u || !p[4] || p[4] > 32768u) {
            reply[0] = EINVAL;
            srv_reply(c, cmd, reply, 1);
            return 1;
        }
        pthread_mutex_lock(&S.mu);
        S.scanout_dumb_total = p[4];
        S.scanout_dumb_have = 0;
        S.scanout_dumb_id = p[5];
        S.scanout_dumb_w = p[0]; S.scanout_dumb_h = p[1]; S.scanout_dumb_stride = p[2]; S.scanout_dumb_fmt = p[3];
        pthread_mutex_unlock(&S.mu);
        reply[1] = 0x5d0001u;
        reply[2] = 1;
        srv_reply(c, cmd, reply, 3);
        return 1;
    }
    if (cmd == 0x10F) {                     /* SCANOUT_DUMB_RUNS [handle lo, hi, start, n] + n x (off lo, off hi, len) */
        u32 reply[2 + 8] = { 0 }, k, i, st = 0, last = 0;

        if (__atomic_load_n(&S.scanout_support, __ATOMIC_RELAXED) < 2 || n < 4)
            return 0;
        k = p[3];
        if (p[0] != 0x5d0001u || p[1] != 1 || !k || n != 4u + 3u * k)
            st = EINVAL;
        pthread_mutex_lock(&S.mu);
        if (st == 0 && p[2] != (u32)S.scanout_dumb_have)
            st = EINVAL;
        for (i = 0; st == 0 && i < k; i++)
            if (srv_pa_off(p[4 + 3 * i] | ((u64)p[5 + 3 * i] << 32), p[6 + 3 * i]) < 0)
                st = EINVAL;                /* physical runs of the test guest RAM (srv_pa_off) */
        if (st == 0) {
            S.scanout_dumb_have += k;
            last = S.scanout_dumb_have == S.scanout_dumb_total;
            if (last) {
                srv_scanout_add_locked(c, S.scanout_dumb_id, 0x5d0001u);
                reply[0] = 0; reply[1] = 8; reply[2] = 0x5d0001u; reply[3] = 1;
                reply[4] = S.scanout_dumb_w; reply[5] = S.scanout_dumb_h; reply[6] = S.scanout_dumb_stride; reply[7] = S.scanout_dumb_fmt; reply[8] = 0; reply[9] = 0xd1d1;
            }
        }
        pthread_mutex_unlock(&S.mu);
        if (st != 0) {
            reply[0] = st;
            srv_reply(c, cmd, reply, 1);
        } else if (last) {
            srv_reply(c, cmd, reply, 10);
        } else {
            reply[0] = 0;
            srv_reply(c, cmd, reply, 1);
        }
        return 1;
    }
    if (cmd == 0x10C) {                     /* SCANOUT_RELEASE [handle lo, hi] -> [errno] */
        u32 st = 0;

        if (!__atomic_load_n(&S.scanout_support, __ATOMIC_RELAXED) || n != 2)
            return 0;
        pthread_mutex_lock(&S.mu);
        if (p[1] != 1 || !srv_scanout_drop_locked(c, 0, p[0], 0))
            st = ENOENT;
        pthread_mutex_unlock(&S.mu);
        srv_reply(c, cmd, &st, 1);
        return 1;
    }
    if (cmd == 0x10A) {                     /* ATTACH_RUNS: [id, total, start, n] + n x (off lo, off hi, len) */
        struct srv_virgl_res *r;
        u32 total, start, k, forced;

        if (!__atomic_load_n(&S.runs_support, __ATOMIC_RELAXED) || n < 4)
            return 0;
        total = p[1]; start = p[2]; k = p[3];
        if (!total || total > 32768u || !k || k > 128u || n != 4u + 3u * k)
            return 0;
        pthread_mutex_lock(&S.mu);
        r = srv_virgl_find_locked(p[0]);
        forced = __atomic_load_n(&S.runs_status, __ATOMIC_RELAXED) != 0 && __atomic_load_n(&S.runs_status_at, __ATOMIC_RELAXED) == start;
        if (!r || !srv_virgl_has_ref(c, p[0]))
            status = ENOENT;
        else if (start == 0 && (r->backing_bytes != 0 || r->staging != NULL || r->runs != NULL))
            status = EEXIST;
        else {
            if (start == 0) {
                r->runs = calloc(total, sizeof(*r->runs));
                if (r->runs == NULL)
                    status = ENOMEM;
                else
                    r->runs_total = total, r->runs_have = 0;
            }
            if (status != 0) {
                /* keep the status */
            } else if (r->runs == NULL || start != r->runs_have || total != r->runs_total || k > total - start) {
                status = EINVAL;
            } else if (forced) {
                status = (u32)__atomic_load_n(&S.runs_status, __ATOMIC_RELAXED);
            } else {
                for (i = 0; i < k && status == 0; i++) {
                    const long long o = srv_pa_off(p[4 + 3 * i] | ((u64)p[5 + 3 * i] << 32), p[6 + 3 * i]);
                    u64 off = o >= 0 ? (u64)o : ~0ull;
                    u32 len = p[6 + 3 * i];

                    if (!len || off > lkl_host_ram_size() || len > lkl_host_ram_size() - off) {
                        status = EINVAL;
                    } else {
                        r->runs[start + i].off = off;
                        r->runs[start + i].len = len;
                        r->backing_bytes += len;
                        srv_virgl_backing_bytes += len;
                        r->runs_have = start + i + 1u;
                    }
                }
            }
        }
        if (status != 0 && r != NULL && r->runs != NULL) {      /* a failing chunk leaves no backing */
            srv_virgl_backing_bytes -= r->backing_bytes;
            free(r->runs);
            r->runs = NULL;
            r->runs_total = r->runs_have = 0;
            r->backing_bytes = 0;
        }
        pthread_mutex_unlock(&S.mu);
        srv_reply(c, cmd, &status, 1);
        return 1;
    }
    if (cmd == 0x104 || cmd == 0x105) { /* renderer-owned staging backing */
        struct srv_virgl_res *r;
        u64 bytes = 0;

        if (n != (cmd == 0x104 ? 3u : 1u))
            return 0;
        if (cmd == 0x104)
            bytes = ((u64)p[2] << 32) | p[1];
        pthread_mutex_lock(&S.mu);
        r = srv_virgl_find_locked(p[0]);
        if (!r || !srv_virgl_has_ref(c, p[0]))
            status = ENOENT;
        else if (cmd == 0x104) {
            if (!bytes || bytes > (1u << 30))
                status = EINVAL;
            else if (r->backing_bytes != 0 || r->runs != NULL)
                status = EEXIST;
            else if (__atomic_exchange_n(&srv_virgl_fail_backing, 0, __ATOMIC_SEQ_CST))
                status = ENOMEM;
            else if (srv_virgl_backing_bytes > (4ull << 30) ||
                     bytes > (4ull << 30) - srv_virgl_backing_bytes)
                status = ENOMEM;
            else {
                r->staging = srv_lazy_alloc(&r->staging_bytes, bytes);
                if (r->staging != NULL) {
                    r->backing_bytes = bytes;
                    srv_virgl_backing_bytes += bytes;
                } else
                    status = ENOMEM;
            }
        } else if (r->backing_bytes != 0) {
            srv_virgl_backing_bytes -= r->backing_bytes;
            r->backing_bytes = 0;
            srv_lazy_free(&r->staging, &r->staging_bytes);
            free(r->runs);
            r->runs = NULL;
            r->runs_total = r->runs_have = 0;
        }
        pthread_mutex_unlock(&S.mu);
        srv_reply(c, cmd, &status, 1);
        return 1;
    }
    if (cmd == 0x106 || cmd == 0x107) { /* socket byte mirror of the staging iov */
        struct srv_virgl_res *r;
        u64 off;
        u8 *data = NULL;
        u32 count, reply[3];

        if (n < 4)
            return 0;
        count = p[3];
        if (!count || count > (64u << 20) ||
            n != 4u + (cmd == 0x106 ? (count + 3u) / 4u : 0u))
            return 0;
        off = p[1] | ((u64)p[2] << 32);
        data = malloc(count);
        if (data == NULL)
            return 0;
        if (cmd == 0x106 && srv_recv_all(c->fd, data, count) != 0) {
            free(data);
            return 0;
        }
        pthread_mutex_lock(&S.mu);
        r = srv_virgl_find_locked(p[0]);
        if (!r || !srv_virgl_has_ref(c, p[0]) || !r->staging ||
            off > r->backing_bytes || count > r->backing_bytes - off)
            status = EINVAL;
        else if (cmd == 0x106)
            memcpy(r->staging + off, data, count);
        else
            memcpy(data, r->staging + off, count);
        pthread_mutex_unlock(&S.mu);
        if (cmd == 0x106 || status != 0) {
            srv_reply(c, cmd, &status, 1);
        } else {
            reply[0] = 1u + (count + 3u) / 4u;
            reply[1] = cmd;
            reply[2] = status;
            srv_send_all(c->fd, reply, sizeof(reply));
            srv_send_all(c->fd, data, count);
        }
        free(data);
        return 1;
    }
    if (cmd == 0x108) { /* release pages after a signaled TO_HOST sync */
        struct srv_virgl_res *r;
        u64 off;

        if (n != 4)
            return 0;
        off = p[1] | ((u64)p[2] << 32);
        pthread_mutex_lock(&S.mu);
        r = srv_virgl_find_locked(p[0]);
        if (!r || !srv_virgl_has_ref(c, p[0]) || !r->staging ||
            !p[3] || off > r->backing_bytes ||
            p[3] > r->backing_bytes - off)
            status = EINVAL;
        pthread_mutex_unlock(&S.mu);
        srv_reply(c, cmd, &status, 1);
        return 1;
    }
    if (cmd == 0x103) {                     /* TRANSFER_LAYOUT */
        u32 l[6];

        if (n != 10)
            return 0;
        pthread_mutex_lock(&S.mu);
        srv_virgl_layout_locked(c, p, l);
        pthread_mutex_unlock(&S.mu);
        srv_reply(c, cmd, l, 6);
        return 1;
    }
    if (cmd == 4 || cmd == 5) {             /* vtest GET/PUT with socket data */
        struct srv_virgl_res *r;
        u32 request[10] = {p[0], p[1], p[4], p[5], p[6], p[7], p[8], p[9], p[2], p[3]};
        u32 l[6], z, y;
        u8 *data;

        if (n != 11u + (cmd == 5 ? (p[10] + 3u) / 4u : 0u) || p[10] > (64u << 20))
            return 0;
        pthread_mutex_lock(&S.mu);
        srv_virgl_layout_locked(c, request, l);
        r = srv_virgl_find_locked(p[0]);
        pthread_mutex_unlock(&S.mu);
        if (l[0] || !r || l[1] != p[10]) {
            u32 error = EINVAL;
            return c->transfer_status_enabled &&
                   srv_send_all(c->fd, &error, sizeof(error)) == 0;
        }
        if (cmd == 4) {
            u32 error = (u32)__atomic_exchange_n(&S.transfer_reply_errno, 0, __ATOMIC_SEQ_CST);
            if (error)
                return c->transfer_status_enabled &&
                       srv_send_all(c->fd, &error, sizeof(error)) == 0;
        }
        data = calloc(1, p[10]);
        if (!data) {
            u32 error = ENOMEM;
            return c->transfer_status_enabled &&
                   srv_send_all(c->fd, &error, sizeof(error)) == 0;
        }
        if (cmd == 5 && srv_recv_all(c->fd, data, p[10]) != 0) {
            free(data);
            return 0;
        }
        pthread_mutex_lock(&S.mu);
        r = srv_virgl_find_locked(p[0]);
        if (!r) {
            pthread_mutex_unlock(&S.mu);
            free(data);
            return 0;
        }
        for (z = 0; z < p[9]; z++)
            for (y = 0; y < l[3]; y++) {
                u8 *src = r->pixels + (((u64)(p[6] + z) * r->height + p[5] + y) * r->width + p[4]) * r->bpp;
                u8 *line = data + (u64)z * l[5] + (u64)y * l[4];

                if (cmd == 5)
                    memcpy(src, line, l[2]);
                else
                    memcpy(line, src, l[2]);
            }
        if (cmd == 4 && S.rb_gate != 0) {
            int ticket = ++S.rb_arrived;

            --S.rb_gate;
            pthread_cond_broadcast(&rb_cv);
            while (S.rb_released < ticket)
                pthread_cond_wait(&rb_cv, &S.mu);
        }
        pthread_mutex_unlock(&S.mu);
        if (cmd == 4 && __atomic_load_n(&S.rb_delay_ms, __ATOMIC_ACQUIRE) != 0) {
            __atomic_add_fetch(&S.rb_active, 1, __ATOMIC_RELEASE);
            usleep((useconds_t)__atomic_load_n(&S.rb_delay_ms, __ATOMIC_ACQUIRE) * 1000u);
            __atomic_sub_fetch(&S.rb_active, 1, __ATOMIC_RELEASE);
        }
        if (c->transfer_status_enabled) {
            u32 success = 0;
            status = (u32)srv_send_all(c->fd, &success, sizeof(success));
        }
        if (cmd == 4 && status == 0)
            status = (u32)srv_send_all(c->fd, data, p[10]);
        free(data);
        return status == 0;
    }
    return 0;
}
