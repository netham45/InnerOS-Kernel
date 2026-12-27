/* core_gpu_host_guest.inc - the mock server's guest-memory side (docs/PS5_GPU_GUEST_MEMORY.md): VT_PARAM_GUEST_GPU, SET_LIMITS, SIZE_3D, CREATE_GLOBAL_STORAGE, RESOURCE_CREATE_BLOB_PAGES, POOL_GIVE / TAKE /
 * SUBSCRIBE, GUEST_PAGES_RELEASE and the Venus BACKING proof.  A piece of tests/core_gpu_host_server.inc (#included in place).
 * The wire runs carry PHYSICAL addresses on the FreeBSD-tier build (offsets into the guest's RAM with --donation, the PS5's): the test guest RAM's frames are pages of the mock page allocator (memfd offsets, tests/core_host_mock.h).  The mock maps a run
 * back to the test guest RAM through the frame table and checks every byte it is given against what the guest kernel wrote there. */

#define SRV_BLOBS 1024
#define SRV_POOL 4096
static struct {
    int missing;                                 /* GET_PARAM(0x10A7) answers [0, 0] */
    int venus_after_limits;                      /* the PS5's gpud: GET_CAPSET(4) is valid = 0 until SET_LIMITS */
    int limits_n;                                /* SET_LIMITS received */
    u64 heap, glvram;
    u64 size_bytes;                              /* SIZE_3D answer (0: width * height * 4 rounded to 64 KiB) */
    u32 size_align;
    int create_status;                           /* forced errno of the next BLOB_PAGES / CREATE_GLOBAL_STORAGE / POOL_GIVE / GUEST_PAGES_MOVE final chunk */
    int moves;                                   /* GUEST_PAGES_MOVE sets done */
    int proof_pending;                           /* Venus BACKING proofs answered PENDING this many more times (-1: for ever) */
    int proof_refuse;                            /* the next Venus BACKING proof answers REFUSED */
    u32 pool_wanted;
    int sub_conn;                                /* the POOL_SUBSCRIBE connection id + 1 */
    u64 pool[SRV_POOL];                              /* bytes of each given chunk */
    int pool_busy;                               /* POOL_TAKE answers EBUSY this many more times (-1: for ever) */
    u64 mapped;                                  /* guest bytes the mock maps now (storage, blobs, chunks) */
    int releases;                                /* GUEST_PAGES_RELEASE received */
    int release_stuck;                           /* GUEST_PAGES_RELEASE unmaps nothing (a server that never proves) */
    int hidden;                                  /* connections moved out of the numbering (srv_guest_hide) */
    u32 last_first;                              /* the first byte of the first run of the last completed request (what the guest wrote there) */
    struct { u32 id; u64 bytes; int gone; } blobs[SRV_BLOBS];   /* BLOB_PAGES resources the server knows (server-wide ids): mapped, or unmapped (gone) until GUEST_BLOB answered DONE once */
    u32 pages_hold;                              /* something keeps using the pages of this texture after its last reference went: PAGES stays PENDING */
    u32 held_id;                                 /* (it went; held_bytes are still mapped) */
    u64 held_bytes;
    int closing;                                 /* CONTEXT_CLOSING received */
    int pages_delay_ms;                          /* every BLOB_PAGES chunk is answered this late (the server mapping its pages): only that connection waits */
    int pages_delay_us;                          /* the same in microseconds */
    int tickets;                                 /* GET_PARAM(0x10AA) answers [1, 64] and BLOB_TICKET (0x12A) works; 0 = a server without tickets */
    int mem_delay_ms;                            /* every SIZE_3D, CREATE_GLOBAL_STORAGE chunk and POOL_GIVE chunk is answered this late (the renderer lock, the mapping) */
} G;
static u32 *g_pa2frame;                          /* frame index + 1 by physical page */
static u64 g_pa2frame_n;
static pthread_once_t g_pa2frame_once = PTHREAD_ONCE_INIT;

static void srv_pa2frame_build(void)
{
    unsigned long i;
    u64 top = 0;

    for (i = 0; i < lkl_ram_nframes; i++)
        if (lkl_ram_frame[i].pa / 4096u + 1u > top)
            top = lkl_ram_frame[i].pa / 4096u + 1u;
    g_pa2frame = calloc(top ? top : 1, sizeof(*g_pa2frame));
    g_pa2frame_n = top;
    for (i = 0; i < lkl_ram_nframes; i++)
        g_pa2frame[lkl_ram_frame[i].pa / 4096u] = (u32)i + 1u;
}

/* The run [pa, pa + len) as an offset into the test guest RAM: it must lie in consecutive frames (any byte offset: CPU backing runs are byte granular); -1 otherwise. */
static long long srv_pa_off(u64 pa, u32 len)
{
    u64 first, k, last;

#if LKL_TARGET_RAM_DONATION
    (void)first; (void)k; (void)last;
    if (len == 0 || pa > lkl_host_ram_size() || len > lkl_host_ram_size() - pa)
        return -1;
    return (long long)pa;                        /* the PS5's wire: an offset into the guest's RAM (the server maps the donation there) */
#endif
    pthread_once(&g_pa2frame_once, srv_pa2frame_build);
    if (len == 0 || pa / 4096u >= g_pa2frame_n || g_pa2frame[pa / 4096u] == 0)
        return -1;
    first = g_pa2frame[pa / 4096u] - 1u;
    last = (pa + len - 1u) / 4096u - pa / 4096u;
    for (k = 1; k <= last; k++)
        if (pa / 4096u + k >= g_pa2frame_n || g_pa2frame[pa / 4096u + k] != first + k + 1u)
            return -1;
    return (long long)(first * 4096u + (pa & 4095u));
}

/* One chunk of a runs request [head (nhead words), total, start, k, runs]: 0 = valid and counted, else an errno.  Runs must be 16 KiB aligned guest RAM. */
static u32 srv_runs_chunk(struct srv_conn *c, const u32 *p, u32 n, u32 nhead, int *last)
{
    u32 total, start, k, i;

    if (n < nhead + 3u)
        return EINVAL;
    total = p[nhead];
    start = p[nhead + 1];
    k = p[nhead + 2];
    if (!total || !k || k > 128u || n != nhead + 3u + 3u * k || start + k > total || (start != 0 && start != c->pending_have)) {
        c->pending_have = 0;                      /* a failed chunk drops the partial set (gpud does the same); start 0 begins a fresh one */
        return EINVAL;
    }
    if (start == 0)
        c->pending_bytes = 0;
    for (i = 0; i < k; i++) {
        const u64 pa = p[nhead + 3 + 3 * i] | ((u64)p[nhead + 4 + 3 * i] << 32);
        const u32 len = p[nhead + 5 + 3 * i];
        const long long off = srv_pa_off(pa, len);

        if (off < 0) {
            c->pending_have = 0;
            return EINVAL;
        }
        if (start == 0 && i == 0)
            G.last_first = *(const u32 *)((const u8 *)lkl_host_ram_base() + off);
        c->pending_bytes += len;
    }
    c->pending_have = start + k;
    *last = c->pending_have == total;
    if (*last)
        c->pending_have = 0;
    return 0;
}

/* The mock's own G.mem_delay_ms before an answer (read under the lock, slept without it: only the asking connection waits). */
static void srv_mem_delay(void)
{
    int ms;

    pthread_mutex_lock(&S.mu);
    ms = G.mem_delay_ms;
    pthread_mutex_unlock(&S.mu);
    if (ms != 0)
        usleep((useconds_t)ms * 1000u);
}

static void srv_pool_want(u32 wanted)
{
    struct srv_conn *sc;

    pthread_mutex_lock(&S.mu);
    G.pool_wanted = wanted;
    sc = G.sub_conn ? srv_conn_by_id(G.sub_conn - 1) : NULL;
    if (sc != NULL && sc->alive)
        srv_reply(sc, 0x126, &wanted, 1);
    pthread_mutex_unlock(&S.mu);
}

static void srv_guest_reset(void)
{
    pthread_mutex_lock(&S.mu);
    memset(&G, 0, sizeof(G));
    pthread_mutex_unlock(&S.mu);
}

static void srv_guest_storage_gone_locked(u32 id, u64 bytes)
{
    if (bytes != 0 && id == G.pages_hold) {
        G.held_id = id;
        G.held_bytes = bytes;
        return;
    }
    G.mapped -= bytes;
}

/* A connection's resource goes (UNREF, the connection closes): a guest-page blob is unmapped with it. */
static void srv_guest_res_gone_locked(u32 id)
{
    for (u32 i = 0; i < SRV_BLOBS; i++)
        if (G.blobs[i].id == id && !G.blobs[i].gone) {
            G.mapped -= G.blobs[i].bytes;
            G.blobs[i].bytes = 0;
            G.blobs[i].gone = 1;
        }
}

static int srv_guest_blob_live_locked(u32 id)
{
    for (u32 i = 0; i < SRV_BLOBS; i++)
        if (G.blobs[i].id == id && !G.blobs[i].gone)
            return 1;
    return 0;
}

/* Another live connection still imports the guest-page blob `id` (fd -3): the owner's BACKING proof waits for it (gpud: every import, vrend aliases included). */
static int srv_guest_blob_imported_locked(u32 id)
{
    for (int k = 0; k < SRV_MAXCONN; k++)
        for (u32 i = 0; S.conns[k].used && S.conns[k].alive && i < SRV_MAXRES; i++)
            if (S.conns[k].res[i].used && S.conns[k].res[i].fd == -3 && S.conns[k].res[i].id == id)
                return 1;
    return 0;
}

/* The core's connection of server-global requests (SET_LIMITS, SIZE_3D, POOL_GIVE / TAKE, GUEST_PAGES_RELEASE) is moved out of the numbering the tests count contexts by (ids 1000 + k): its first
 * request after the handshake renumbers it and its log lines while it is still the newest connection. */
static void srv_guest_hide(struct srv_conn *c)
{
    int i, old = c->id;

    pthread_mutex_lock(&S.mu);
    if (old < 1000 && old == S.nconns - 1) {
        c->id = 1000 + G.hidden++;
        S.nconns--;
        for (i = 0; i < S.nlog; i++)
            if (S.log[i].conn == old)
                S.log[i].conn = c->id;
    }
    pthread_mutex_unlock(&S.mu);
}

/* GUEST_BLOB (6), PAGES (7) or LOST (8) of one id: 0 = unmapped, 1 = not yet, 2 = refused. */
static u32 srv_guest_pages_locked(u32 kind, u32 id)
{
    u32 k;

    if (kind == 8 && srv_virgl_find_locked(id) != NULL)
        return 1;                                /* LOST: some connection still has a reference */
    if (kind >= 7) {                             /* PAGES: a texture's pages, after its OWNER */
        if (G.held_id != 0 && G.pages_hold != G.held_id) {
            G.mapped -= G.held_bytes;
            G.held_id = 0;
        }
        return G.held_id == id;
    }
    for (k = 0; k < SRV_BLOBS && G.blobs[k].id != id; k++)
        ;
    if (k == SRV_BLOBS || G.proof_refuse) {
        G.proof_refuse = 0;
        return 2;                                /* unknown, already reported, or the unmap failed */
    }
    if (G.proof_pending != 0) {
        if (G.proof_pending > 0)
            G.proof_pending--;
        return 1;
    }
    if (!G.blobs[k].gone || srv_guest_blob_imported_locked(id))
        return 1;                                /* still mapped (its owner's UNREF did not come yet, or an import holds it) */
    G.blobs[k].id = 0;                           /* reported DONE once: forgotten */
    G.blobs[k].gone = 0;
    return 0;
}

/* -1: not a guest-memory command; else 1 = handled, 0 = invalid (the connection closes). */
static int srv_guest_dispatch(struct srv_conn *c, u32 cmd, const u32 *p, u32 n)
{
    u32 r[4] = { 0, 0, 0, 0 }, st = 0;
    int last = 0;

    if (cmd == 0x120 || cmd == 0x121 || cmd == 0x124 || cmd == 0x125 || cmd == 0x127 || cmd == 0x12B || (cmd == 0x110 && n == 4 && p[0] >= 6 && p[0] <= 8) ||
        (cmd == 0x129 && n >= 5 && p[2] >= 6 && p[2] <= 8))
        srv_guest_hide(c);

    switch (cmd) {
    case 0x120:                                  /* SET_LIMITS [heap lo, hi, gl lo, hi] -> [errno] */
        if (!c->version_ok || n != 4)
            return 0;
        pthread_mutex_lock(&S.mu);
        G.limits_n++;
        G.heap = p[0] | ((u64)p[1] << 32);
        G.glvram = p[2] | ((u64)p[3] << 32);
        pthread_mutex_unlock(&S.mu);
        srv_reply(c, cmd, r, 1);
        return 1;
    case 0x121: {                                /* SIZE_3D [11 words, id 0] -> [errno, bytes lo, hi, alignment] */
        u64 b;

        if (!c->version_ok || n != 11 || p[0] != 0)
            return 0;
        srv_mem_delay();
        pthread_mutex_lock(&S.mu);
        b = G.size_bytes ? G.size_bytes : (((u64)p[4] * p[5] * 4u + 65535u) & ~65535ull);
        r[1] = (u32)b;
        r[2] = (u32)(b >> 32);
        r[3] = G.size_align ? G.size_align : 65536u;
        pthread_mutex_unlock(&S.mu);
        srv_reply(c, cmd, r, 4);
        return 1;
    }
    case 0x122:                                  /* CREATE_GLOBAL_STORAGE [11 words, total, start, k, runs] -> [errno] per chunk */
        if (!S.virgl_mode || !c->ctx_inited || c->capset_id == 4)
            return 0;
        srv_mem_delay();
        pthread_mutex_lock(&S.mu);
        st = srv_runs_chunk(c, p, n, 11, &last);
        if (st == 0 && last && G.create_status != 0) {
            st = (u32)G.create_status;
            G.create_status = 0;
        }
        pthread_mutex_unlock(&S.mu);
        if (st != 0 || !last) {
            r[0] = st;
            srv_reply(c, cmd, r, 1);
            return 1;
        }
        c->reply_as = 0x122;
        last = srv_virgl_dispatch(c, 0x102, p, 11);     /* the resource, bound to the pages; its reply is the final chunk's */
        c->reply_as = 0;
        if (last != 1)
            return 0;
        pthread_mutex_lock(&S.mu);
        {
            struct srv_virgl_res *vr = srv_virgl_find_locked(p[0]);

            if (vr != NULL && vr->storage == 0) {
                vr->storage = c->pending_bytes;
                G.mapped += c->pending_bytes;
            }
        }
        pthread_mutex_unlock(&S.mu);
        return 1;
    case 0x12A:                                  /* BLOB_TICKET: a ticket (or 0) after the blob id -> [errno] / last [errno, id, n, first, units] */
    case 0x123: {                                /* BLOB_PAGES [type, flags, size lo/hi, blob_id lo/hi, total, start, k, runs] -> [errno] / last [errno, id] */
        const u32 lead = cmd == 0x12A ? 7 : 6;
        u32 out[5] = { 0 }, t;
        u64 size;
        int delay;

        if (!c->ctx_inited || c->capset_id != 4 || n < lead + 3 || p[0] != 2 || (cmd == 0x12A && !__atomic_load_n(&G.tickets, __ATOMIC_RELAXED)))
            return 0;
        pthread_mutex_lock(&S.mu);
        delay = G.pages_delay_ms * 1000 + G.pages_delay_us;
        pthread_mutex_unlock(&S.mu);
        if (delay != 0)
            usleep((useconds_t)delay);
        size = p[2] | ((u64)p[3] << 32);
        pthread_mutex_lock(&S.mu);
        st = srv_runs_chunk(c, p, n, lead, &last);
        if (st == 0 && last && lead == 7 && p[6] != 0) {        /* a ticket is good for one blob of the connection that got it */
            for (t = 0; t < c->ntickets && c->tickets[t] != p[6]; t++)
                ;
            if (t == c->ntickets)
                st = EINVAL;
            else
                c->tickets[t] = c->tickets[--c->ntickets];
        }
        if (st == 0 && last && c->pending_bytes < size)
            st = EINVAL;
        if (st == 0 && last && G.create_status != 0) {
            st = (u32)G.create_status;
            G.create_status = 0;
        }
        if (st == 0 && last) {
            u32 i, k;

            r[1] = lead == 7 && p[6] != 0 ? p[6] : ++g_global_res;
            for (i = 0; i < SRV_MAXRES && c->res[i].used; i++)
                ;
            for (k = 0; k < SRV_BLOBS && G.blobs[k].id != 0; k++)
                ;
            if (i == SRV_MAXRES || k == SRV_BLOBS) {
                st = ENOMEM;
            } else {
                c->res[i].used = 1;
                c->res[i].imported = 0;
                c->res[i].id = r[1];
                c->res[i].fd = -2;               /* a guest-page blob: no object, no vrend resource */
                c->res[i].size = size;
                G.blobs[k].id = r[1];
                G.blobs[k].gone = 0;
                G.blobs[k].bytes = c->pending_bytes;
                G.mapped += c->pending_bytes;
            }
        }
        if (st == 0 && last && lead == 7) {
            out[4] = c->ntickets == 0 && p[6] == 0 ? 4096 : p[6] != 0 ? (u32)((c->pending_bytes + 65535) / 65536) : 0;
            out[3] = g_global_res + 1;
            for (; c->ntickets < 64; out[2]++)
                c->tickets[c->ntickets++] = ++g_global_res;
        }
        pthread_mutex_unlock(&S.mu);
        out[0] = r[0] = st;
        out[1] = r[1];
        if (last && lead == 7)
            srv_reply(c, cmd, out, 5);
        else
            srv_reply(c, cmd, r, st == 0 && last ? 2 : 1);
        return 1;
    }
    case 0x124: {                                /* POOL_GIVE [index, total, start, k, runs] -> [errno] per chunk */
        if (!c->version_ok || n < 4 || p[0] >= SRV_POOL)
            return 0;
        srv_mem_delay();
        pthread_mutex_lock(&S.mu);
        st = G.pool[p[0]] != 0 ? EEXIST : srv_runs_chunk(c, p, n, 1, &last);
        if (st == 0 && last && G.create_status != 0) {
            st = (u32)G.create_status;
            G.create_status = 0;
        }
        if (st == 0 && last) {
            G.pool[p[0]] = c->pending_bytes;
            G.mapped += c->pending_bytes;
        }
        pthread_mutex_unlock(&S.mu);
        r[0] = st;
        srv_reply(c, cmd, r, 1);
        return 1;
    }
    case 0x12B: {                                /* GUEST_PAGES_MOVE [0, total, start, k, runs] -> [errno] per chunk */
        if (!c->version_ok || n < 4 || p[0] != 0)
            return 0;
        srv_mem_delay();
        pthread_mutex_lock(&S.mu);
        st = srv_runs_chunk(c, p, n, 1, &last);
        if (st == 0 && last && G.create_status != 0) {
            st = (u32)G.create_status;
            G.create_status = 0;
        }
        if (st == 0 && last)
            G.moves += c->pending_bytes % 2 == 0;
        pthread_mutex_unlock(&S.mu);
        r[0] = st;
        srv_reply(c, cmd, r, 1);
        return 1;
    }
    case 0x125: {                                /* POOL_TAKE [index or ANY, spare] -> [errno, index] */
        u32 at = p[0], given = 0;

        if (!c->version_ok || n != 2 || (at >= SRV_POOL && at != ~0u))
            return 0;
        pthread_mutex_lock(&S.mu);
        for (u32 i = 0; at == ~0u && i < SRV_POOL; i++)
            given += G.pool[i] != 0;
        for (u32 i = SRV_POOL; at == ~0u && given > p[1] && i-- > 0;)
            if (G.pool[i] != 0)
                at = i;                          /* every chunk is empty here: the last one, unless the server may keep them */
        if (at == ~0u)
            st = EBUSY;
        else if (G.pool[at] == 0)
            st = ENOENT;
        else if (G.pool_busy != 0) {
            st = EBUSY;
            if (G.pool_busy > 0)
                G.pool_busy--;
        } else {
            G.mapped -= G.pool[at];
            G.pool[at] = 0;
        }
        pthread_mutex_unlock(&S.mu);
        r[0] = st;
        r[1] = at;
        srv_reply(c, cmd, r, 2);
        return 1;
    }
    case 0x126:                                  /* POOL_SUBSCRIBE [] -> [wanted], then one unsolicited [wanted] per change */
        if (!c->version_ok || n != 0)
            return 0;
        pthread_mutex_lock(&S.mu);
        G.sub_conn = c->id + 1;
        r[0] = G.pool_wanted;
        srv_reply(c, cmd, r, 1);
        pthread_mutex_unlock(&S.mu);
        return 1;
    case 0x127:                                  /* GUEST_PAGES_RELEASE [] -> [errno, bytes lo, hi] */
        if (!c->version_ok || n != 0)
            return 0;
        pthread_mutex_lock(&S.mu);
        G.releases++;
        if (G.release_stuck == 0) {              /* gpud: every global storage resource and guest-page blob goes; the given pool chunks stay until POOL_TAKE */
            G.mapped = 0;
            for (u32 i = 0; i < SRV_POOL; i++)
                G.mapped += G.pool[i];
            for (u32 i = 0; i < SRV_BLOBS; i++)
                G.blobs[i].id = 0, G.blobs[i].bytes = 0, G.blobs[i].gone = 0;
            for (u32 i = 0; i < SRV_VIRGL_MAX; i++)
                srv_virgl_res[i].storage = 0;
        }
        r[1] = (u32)G.mapped;
        r[2] = (u32)(G.mapped >> 32);
        pthread_mutex_unlock(&S.mu);
        srv_reply(c, cmd, r, 3);
        return 1;
    case 0x110: {                                /* RESOURCE_RETIRE kinds GUEST_BLOB (6), PAGES (7) and LOST (8), any connection: every page of that Venus guest-page blob / texture unmapped? */
        u32 rep[5];

        if (n != 4 || p[0] < 6 || p[0] > 8)
            return -1;                           /* the other kinds: the connection's renderer (core_gpu_host_virgl_server.inc) */
        if (p[0] == 8 && !__atomic_load_n(&S.retire_lost, __ATOMIC_RELAXED))
            return 0;
        memcpy(rep + 1, p, 4 * sizeof(*p));
        pthread_mutex_lock(&S.mu);
        rep[0] = srv_guest_pages_locked(p[0], p[1]);
        pthread_mutex_unlock(&S.mu);
        srv_reply(c, cmd, rep, 5);
        return 1;
    }
    case 0x129: {                                /* RETIRE_LIST of those kinds */
        u32 rep[6] = { 0 };

        if (n < 5 || p[2] < 6 || p[2] > 8)
            return -1;
        if (!__atomic_load_n(&S.retire_lists, __ATOMIC_RELAXED) || (p[2] == 8 && !__atomic_load_n(&S.retire_lost, __ATOMIC_RELAXED)) || p[0] == 0 || p[0] > 64 || n != 3 + 3 * p[0])
            return 0;
        rep[0] = p[0];
        rep[1] = p[1];
        pthread_mutex_lock(&S.mu);
        for (u32 i = 0; i < p[0]; i++) {
            const u32 s = srv_guest_pages_locked(p[2], p[3 + 3 * i]);

            if (s != 1)
                rep[2 + s + i / 32] |= 1u << (i % 32);           /* s 0: done, 2: refused */
        }
        pthread_mutex_unlock(&S.mu);
        srv_reply(c, cmd, rep, 6);
        return 1;
    }
    case 0x128: {                                /* CONTEXT_CLOSING on a Venus connection, no reply: the context's devices go, its blobs' pages are unmapped */
        u32 i;

        if (c->capset_id != 4 || n != 0)
            return 0;
        pthread_mutex_lock(&S.mu);
        G.closing++;
        for (i = 0; i < SRV_MAXRES; i++)
            if (c->res[i].used && c->res[i].fd == -2)
                srv_guest_res_gone_locked(c->res[i].id);
        pthread_mutex_unlock(&S.mu);
        return 1;
    }
    default:
        return -1;
    }
}
