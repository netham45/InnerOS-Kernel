/*
 * dev_blk_maps.inc - copies of Sony's block maps, included by dev_blk_cache.inc and by tests/ps5_bfs_maps_host.c, which runs it on Sony's own code.
 *
 * BFS maps each GiB of a file by a 64 KiB block of 16,384 block numbers and holds one such map per file (the second place a file has is for the upper level of files over
 * 32 GiB).  A game's data lies all over a disk's part files, so a third of its reads need another map than the file's last read did, and loading it takes a read of its own
 * before the data's, 0.7 ms.  The core keeps packed copies and gives one back to BFS before the call that needs it.
 *
 * A stale copy would send reads and writes to blocks that belong to other files by now, so a copy is used only if BFS itself shows that nothing in the file's layout has
 * changed since it was taken, whoever could have changed it.  BFS changes a map only in the place where it holds it: it loads the map, puts the changed one there with its
 * store function, or drops it (allocation, truncation, growth, install and copy requests alike).  So the core leaves BLKC_MAP_SEEN in the `changes` of the map BFS holds.
 * Every store and every drop since then destroys the mark, and then all copies of the file are dropped before one is used.  The look, and what follows from it, happen under
 * the file's lock as a read takes it and under the lock of its maps, and changes of the layout need the file's lock for themselves alone.  A disk file that is replaced,
 * deleted or closed is another file: the copies belong to the open one and go with it.
 */
#define BLKC_MAP_SEEN 0x5eed0000u       /* BFS counts up from 0, by 1 for each change of the same map while it holds it */
#define BLKC_MAPS_BYTES (6u << 20)      /* the most a disk's copies take; the ones used longest ago make room */
#define BLKC_MAPS_LEAST (128u << 10)
#ifndef BLKC_MAP_BLOCKS
#define BLKC_MAP_BLOCKS 16384u
#endif

/* A packed map: runs of block numbers that each go up by one, or are all the same (nothing allocated).  A run is its length - 1 and its kind, then how far its first number is
 * from the last one of the run before. */
struct blkc_pack {
    struct blkc_chunk *chunk;           /* NULL: only count */
    u32 cur, at, bytes;                 /* index + 1 and place in it */
};

static void
blkc_pack_num(struct blkc_pack *p, u32 v)
{
    for (;;) {
        const u8 b = (u8)(v < 128 ? v : v | 128);

        p->bytes++;
        if (p->chunk != NULL) {
            if (p->at == sizeof(p->chunk->b)) {
                p->cur = p->chunk[p->cur - 1].next;
                p->at = 0;
            }
            p->chunk[p->cur - 1].b[p->at++] = b;
        }
        if (v < 128)
            return;
        v >>= 7;
    }
}

static u32
blkc_unpack_num(struct blkc_pack *p)
{
    u32 v = 0;

    for (u32 shift = 0;; shift += 7) {
        u8 b;

        if (p->at == sizeof(p->chunk->b)) {
            p->cur = p->chunk[p->cur - 1].next;
            p->at = 0;
        }
        b = p->chunk[p->cur - 1].b[p->at++];
        v |= (u32)(b & 127) << shift;
        if (b < 128)
            return v;
    }
}

static void
blkc_map_pack(struct blkc_pack *p, const u32 *map, u32 n)
{
    u32 last = 0;

    for (u32 i = 0; i < n;) {
        const u32 step = i + 1 < n && map[i + 1] == map[i] ? 0 : 1, d = map[i] - last;
        u32 e = i + 1;

        while (e < n && map[e] == map[e - 1] + step)
            e++;
        blkc_pack_num(p, (e - i - 1) << 1 | step);
        blkc_pack_num(p, d << 1 ^ (0u - (d >> 31)));
        last = map[e - 1];
        i = e;
    }
}

static void
blkc_map_unpack(struct blkc_pack *p, u32 *map, u32 n)
{
    u32 v = 0;

    for (u32 i = 0; i < n;) {
        const u32 run = blkc_unpack_num(p), d = blkc_unpack_num(p), step = run & 1, e = i + (run >> 1) + 1;

        v += d >> 1 ^ (0u - (d & 1));
        for (map[i++] = v; i < e; i++)
            map[i] = v += step;
    }
}

/* Take the disk's copies for this thread, and give them up again: some 50 us, never across a host call. */
static void
blkc_maps_take(struct blkc_maps *m)
{
    lkl_host_hlock_lock(m->lock);
    while (m->busy) {
        const u32 seen = m->seq;

        m->waiters++;
        lkl_host_hlock_unlock(m->lock);
        (void)lkl_host_wait_ms_teardown(&m->seq, seen, 50);
        lkl_host_hlock_lock(m->lock);
        m->waiters--;
    }
    m->busy = 1;
    lkl_host_hlock_unlock(m->lock);
}

static void
blkc_maps_give(struct blkc_maps *m)
{
    int wake;

    lkl_host_hlock_lock(m->lock);
    m->busy = 0;
    wake = m->waiters != 0;
    if (wake)
        m->seq++;
    lkl_host_hlock_unlock(m->lock);
    if (wake)
        lkl_host_wake(&m->seq);
}

/* The rest up to blkc_map_switch() by the thread that has the copies. */
static void
blkc_copy_unlink(struct blkc_maps *m, struct blkc_map *x)
{
    *(x->prev != NULL ? &x->prev->next : &m->head) = x->next;
    *(x->next != NULL ? &x->next->prev : &m->tail) = x->prev;
}

static void
blkc_copy_front(struct blkc_maps *m, struct blkc_map *x)
{
    x->prev = NULL;
    x->next = m->head;
    *(m->head != NULL ? &m->head->prev : &m->tail) = x;
    m->head = x;
}

static void
blkc_copy_drop(struct blkc_maps *m, struct blkc_map *x)
{
    u32 last = x->chunk;

    if (last == 0)
        return;
    blkc_copy_unlink(m, x);
    while (m->chunk[last - 1].next != 0)
        last = m->chunk[last - 1].next;
    m->chunk[last - 1].next = m->free;
    m->free = x->chunk;
    m->nfree += x->chunks;
    x->chunk = 0;
}

/* The first copy.  The copies live in what the devices left of the memory set aside for them, so they cost nobody any; an eighth stays for the next disk. */
static void
blkc_maps_room(struct blkc_maps *m)
{
    const u64 want = (u64)m->nmap * (BLKC_MAP_BLOCKS * 6 + sizeof(*m->chunk));      /* a map without any run takes at most 6 bytes a block */
    u64 bytes = lkl_host_devbuf_left();

    bytes -= bytes / 8;
#if LKL_CORE_TEST
    if (bytes == 0)
        bytes = BLKC_MAPS_BYTES;        /* test hosts have the disk model's maps, but not that memory */
#endif
    if (bytes > BLKC_MAPS_BYTES)
        bytes = BLKC_MAPS_BYTES;
    if (bytes > want)
        bytes = want;
    else if (bytes < BLKC_MAPS_LEAST)
        bytes = 0;
#ifdef LKL_DEV_TEST
    if (dev_blk_file_test_maps_bytes != 0)
        bytes = dev_blk_file_test_maps_bytes;
#endif
    m->ready = 1;
    if (bytes == 0 || (m->chunk = dev_blk_alloc((unsigned long)bytes)) == NULL)
        return;
    m->nchunk = m->nfree = (u32)(bytes / sizeof(*m->chunk));
    for (u32 i = 0; i < m->nchunk; i++)
        m->chunk[i].next = i + 1 < m->nchunk ? i + 2 : 0;
    m->free = 1;
}

/* Copy the map BFS holds.  A map without any block isn't worth one: BFS gives its place on the disk back without touching the map it holds. */
static void
blkc_copy_make(struct blkc_maps *m, struct blkc_map *x, const struct bfs_map *held)
{
    struct blkc_pack k = { .chunk = NULL };
    u32 need, last, i = 0;

    while (i < BLKC_MAP_BLOCKS && (int)held->number[i] <= 0)
        i++;
    if (i == BLKC_MAP_BLOCKS)
        return;
    if (!m->ready)
        blkc_maps_room(m);
    blkc_map_pack(&k, held->number, BLKC_MAP_BLOCKS);
    need = (k.bytes + sizeof(m->chunk->b) - 1) / sizeof(m->chunk->b);
    if (need > m->nchunk)
        return;
    while (m->nfree < need)
        blkc_copy_drop(m, m->tail);
    x->chunk = last = m->free;
    for (i = 1; i < need; i++)
        last = m->chunk[last - 1].next;
    m->free = m->chunk[last - 1].next;
    m->chunk[last - 1].next = 0;
    m->nfree -= need;
    x->chunks = need;
    x->at = held->at;
    k = (struct blkc_pack){ .chunk = m->chunk, .cur = x->chunk };
    blkc_map_pack(&k, held->number, BLKC_MAP_BLOCKS);
    blkc_copy_front(m, x);
}

/* Make BFS hold map `want` of the file, from its copy if there is one.  Returns 1 if it holds it now; 0 = the call that needs the map must have BFS load it. */
static int
blkc_map_switch(struct blkc_maps *m, struct blkc_filemaps *f, u32 want)
{
    const u64 first = (u64)want * BLKC_MAP_BLOCKS;
    struct bfs_map *held = file_maps_lock(f->bfs);
    int seen, ok;

    if (held == NULL)
        return 0;
    seen = held->number != NULL && held->changes == BLKC_MAP_SEEN;
    ok = held->number != NULL && held->first == first;
    if (!seen || !ok) {
        blkc_maps_take(m);
        for (u32 i = 0; !seen && i < f->n; i++)
            blkc_copy_drop(m, &f->map[i]);
        if (!ok && held->number != NULL && held->at > 0 && held->first / BLKC_MAP_BLOCKS < f->n && f->map[held->first / BLKC_MAP_BLOCKS].chunk == 0)
            blkc_copy_make(m, &f->map[held->first / BLKC_MAP_BLOCKS], held);
        if (!ok && f->map[want].chunk != 0) {
            struct blkc_pack k = { .chunk = m->chunk, .cur = f->map[want].chunk };

            blkc_copy_unlink(m, &f->map[want]);
            blkc_copy_front(m, &f->map[want]);
            blkc_map_unpack(&k, m->scratch, BLKC_MAP_BLOCKS);
            file_maps_store(held, first, m->scratch, f->map[want].at);
            ok = 1;
        }
        blkc_maps_give(m);
        if (!ok) {
            file_maps_load(held, first);
            ok = held->number != NULL && held->first == first;
        }
    }
    if (held->number != NULL) {         /* BFS writes the map when the two counters differ: that stays as it is */
        held->written = held->changes == held->written ? BLKC_MAP_SEEN : BLKC_MAP_SEEN - 1;
        held->changes = BLKC_MAP_SEEN;
    }
    file_maps_unlock(f->bfs, held);
    return ok;
}
