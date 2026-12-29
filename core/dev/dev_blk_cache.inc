/*
 * dev_blk_cache.inc - what the file backend (dev_blk_file.c, which includes this) puts between a disk's requests and Sony's filesystem.  Every disk has its own cache and
 * its own gate (struct blkc_cache, struct blkc_gate in its file_ctx), so no disk waits for another here:
 *
 *  - the block cache: 64 KiB blocks of the part files, hashed, least recently used.  Sub-block reads are served from it (one host read of the whole block, which costs what
 *    4 KiB costs), a second read of a block that is being read waits for the first, partial writes assemble in it, and no payload is copied under its lock.
 *  - the gate: every host call of the disk takes a ticket first.  At most BLKC_READ_BLOCKS 64 KiB blocks of reads are in flight (read-backs, error probes and the blocks
 *    Sony reads ahead included), at most BLKC_WRITE_BLOCKS blocks of writes and fsyncs, and at most BLKC_MAP_LOADS calls that load a block map Sony does not hold.  A call still
 *    running after BLKC_AGE_NS gives its share back (at most BLKC_SLOW_CALLS of them at once), so a few stuck calls never stop the rest.  innerhostfs has a gate of its
 *    own (lkl_blk_gate.h).
 *
 * Two limits are Sony's and hold over all gates: the free pages of the pool host I/O takes its buffers from (blkc_pool_short), and map loads while Sony's list of files
 * with maps is full (blkc_map_turn_take).
 */

#ifdef LKL_DEV_TEST
unsigned dev_blk_file_test_cache_blocks;        /* host tests: the cache's size (0 = as shipped) */
unsigned dev_blk_file_test_maps_bytes;          /* host tests: the most the copies of block maps take (0 = as shipped) */
#endif

/* Per disk.  Linux keeps what is read again; this holds the blocks that requests in flight share: 64 of them, of which the disk's eight writing calls pin at most 32
 * (BLKC_WRITE_CALL_BLOCKS each) and its reads two each. */
#define BLKC_BYTES (4u << 20)

struct blkc_slot {
    struct blkc_slot *hnext;
    struct blkc_slot *prev, *next;      /* LRU list, most recently used first */
    u64 block;                          /* block index inside the part file */
    u32 part;
    u32 refs;                           /* readers copying out of data */
    u32 seq, waiters;                   /* seq: bumped and woken when `loading` or `pinned` ends */
    u8 hashed;                          /* findable; a slot dropped while in use stays unhashed until it is free */
    u8 loading;                         /* data is being read or assembled */
    u8 pinned;                          /* a host write call is assembling or writing it */
    u8 hurry;                           /* the urgency of a read that waits for this block: its read-back gets it too */
    u8 *data;
};

/* ---- cache ------------------------------------------------------------------------------------------------------------------------------------------------ */

static u32
blkc_bucket(u32 part, u64 block)
{
    const u64 h = (u64)part << 40 ^ block;

    return (u32)((h * 0x9e3779b97f4a7c15ull) >> 40) % BLKC_HASH;
}

static void
blkc_lru_unlink(struct blkc_cache *k, struct blkc_slot *s)
{
    if (s->prev != NULL)
        s->prev->next = s->next;
    else
        k->head = s->next;
    if (s->next != NULL)
        s->next->prev = s->prev;
    else
        k->tail = s->prev;
}

static void
blkc_lru_front(struct blkc_cache *k, struct blkc_slot *s)
{
    if (k->head == s)
        return;
    blkc_lru_unlink(k, s);
    s->prev = NULL;
    s->next = k->head;
    if (k->head != NULL)
        k->head->prev = s;
    k->head = s;
    if (k->tail == NULL)
        k->tail = s;
}

static void
blkc_lru_back(struct blkc_cache *k, struct blkc_slot *s)
{
    if (k->tail == s)
        return;
    blkc_lru_unlink(k, s);
    s->next = NULL;
    s->prev = k->tail;
    if (k->tail != NULL)
        k->tail->next = s;
    k->tail = s;
    if (k->head == NULL)
        k->head = s;
}

static struct blkc_slot *
blkc_find(struct blkc_cache *k, u32 part, u64 block)
{
    for (struct blkc_slot *s = k->hash[blkc_bucket(part, block)]; s != NULL; s = s->hnext)
        if (s->part == part && s->block == block)
            return s;
    return NULL;
}

/* Make the slot unfindable and next to be reused (its current users keep their data). */
static void
blkc_drop(struct blkc_cache *k, struct blkc_slot *s)
{
    struct blkc_slot **pp;

    if (!s->hashed)
        return;
    for (pp = &k->hash[blkc_bucket(s->part, s->block)]; *pp != s; pp = &(*pp)->hnext)
        ;
    *pp = s->hnext;
    s->hashed = 0;
    blkc_lru_back(k, s);
}

/* The least recently used idle slot, keyed for (part, block); NULL if every slot is in use. */
static struct blkc_slot *
blkc_claim(struct blkc_cache *k, u32 part, u64 block)
{
    struct blkc_slot *s;
    u32 b;

    for (s = k->tail; s != NULL && (s->refs != 0 || s->loading || s->pinned); s = s->prev)
        ;
    if (s == NULL)
        return NULL;
    blkc_drop(k, s);
    s->part = part;
    s->block = block;
    s->hurry = 0;
    b = blkc_bucket(part, block);
    s->hnext = k->hash[b];
    k->hash[b] = s;
    s->hashed = 1;
    blkc_lru_front(k, s);
    return s;
}

/* Under the lock; returns with it held again. */
static void
blkc_wait(struct blkc_cache *k, u32 *seq, u32 *waiters)
{
    const u32 seen = *seq;

    (*waiters)++;
    lkl_host_hlock_unlock(k->lock);
    (void)lkl_host_wait_ms_teardown(seq, seen, 100);
    lkl_host_hlock_lock(k->lock);
    (*waiters)--;
}

/* Unlock, then wake whoever waits for this slot's state or for a free slot. */
static void
blkc_unlock_wake(struct blkc_cache *k, struct blkc_slot *s)
{
    u32 *a = NULL, *b = NULL;

    if (s->waiters != 0) {
        s->seq++;
        a = &s->seq;
    }
    if (k->free_waiters != 0 && s->refs == 0 && !s->loading && !s->pinned) {
        k->free_seq++;
        b = &k->free_seq;
    }
    lkl_host_hlock_unlock(k->lock);
    if (a != NULL)
        lkl_host_wake(a);
    if (b != NULL)
        lkl_host_wake(b);
}

static void
blkc_unref(struct blkc_cache *k, struct blkc_slot *s)
{
    lkl_host_hlock_lock(k->lock);
    s->refs--;
    blkc_unlock_wake(k, s);
}

/* Forget a block the host has just rewritten behind the cache. */
static void
blkc_forget(struct blkc_cache *k, u32 part, u64 block)
{
    struct blkc_slot *s;

    lkl_host_hlock_lock(k->lock);
    s = blkc_find(k, part, block);
    if (s != NULL)
        blkc_drop(k, s);
    lkl_host_hlock_unlock(k->lock);
}

/* `k` is zeroed; blkc_cache_fini frees what a failed init leaves. */
static int
blkc_cache_init(struct blkc_cache *k, unsigned long cache_bytes)
{
    u32 n = (u32)(cache_bytes / DEV_BLK_BFS_BLOCK_BYTES);

    k->lock = lkl_host_hlock_alloc();
    if (k->lock == NULL)
        return -1;
#ifdef LKL_DEV_TEST
    if (dev_blk_file_test_cache_blocks != 0)
        n = dev_blk_file_test_cache_blocks;
#endif
    k->data = dev_blk_alloc((unsigned long)n * DEV_BLK_BFS_BLOCK_BYTES);
    k->slot = k->data != NULL ? dev_blk_alloc((unsigned long)n * sizeof(*k->slot)) : NULL;
    if (k->slot == NULL)
        return -1;
    for (u32 i = 0; i < n; i++) {
        struct blkc_slot *s = &k->slot[i];

        s->data = k->data + (unsigned long)i * DEV_BLK_BFS_BLOCK_BYTES;
        s->next = k->head;
        if (k->head != NULL)
            k->head->prev = s;
        k->head = s;
        if (k->tail == NULL)
            k->tail = s;
    }
    return 0;
}

/* The disk goes away: no request of it is left. */
static void
blkc_cache_fini(struct blkc_cache *k)
{
    if (k->lock != NULL)
        lkl_host_hlock_free(k->lock);
    dev_blk_free(k->slot);
    dev_blk_free(k->data);
}

/* ---- gate ------------------------------------------------------------------------------------------------------------------------------------------------- */

/* The budgets are per gate. */
#define BLKC_READ_BLOCKS 24u            /* eight reads of up to three blocks each: as many as a disk's workers have in the host (BLK_READ_MISS_MAX) */
#define BLKC_AHEAD_BLOCKS 3u            /* BFS starts 2-4 more block reads behind a read that crosses a block or continues the file's last one, O_DIRECT or not */
#define BLKC_BUSY_BLOCKS 3u             /* this many blocks of reads under way keep the disk busy: from here on what Sony reads ahead for nothing costs other reads */
#define BLKC_CALL_BLOCKS 8u             /* the most one host read call asks for */
#define BLKC_WRITE_BLOCKS 16u
#define BLKC_AGE_NS 50000000ull
#define BLKC_AGE_MS 50u
#define BLKC_SLOW_CALLS 8u              /* calls that may have given their share back at once */
#define BLKC_MAP_SHIFT 30u              /* BFS keeps one block map per file, covering 1 GiB; a call outside it loads another through a single buffer of the whole volume */
#define BLKC_MAP_LOADS 2u               /* calls of a gate that load a map: the second waits for that buffer in BFS, and has it the moment the first is done with it */
#define BLKC_BLOCK_PAGES 4u             /* the host's pages in a block */
#define BLKC_MAP_ROOM 16u               /* free places in Sony's list of files with maps while loads run at once: more than those of all gates (disks, innerhostfs) */
#define BLKC_PASS_LIMIT 16u             /* urgent reads that may overtake one other waiter */

static u32
blkc_map_shift(void)
{
#if LKL_CORE_TEST
    return (u32)lkl_core_user_option("blk_bfs_map_shift", BLKC_MAP_SHIFT);      /* the disk model's windows */
#else
    return BLKC_MAP_SHIFT;
#endif
}

static u32
blkc_window(u64 off)
{
    return (u32)(off >> blkc_map_shift()) + 1;
}

#if !LKL_TARGET_HOST_D0
__attribute__((weak)) int lkl_target_host_d0(unsigned int v[4]) { (void)v; return 0; }     /* ps5_hostbe.c; 0 = unknown */
#else
extern int lkl_target_host_d0(unsigned int v[4]);
#endif

struct blkc_ticket {
    struct blkc_ticket *next;           /* the wait queue, then the running list */
    struct blkc_gate *gate;
    struct file_part *part;             /* the file read or whose map is loaded; NULL: unknown (innerhostfs, probes) or a data write */
    u64 t0;                             /* queued, then granted / started */
    u64 block;                          /* reads: first block of the part (blkc_boost) */
    u32 cost;                           /* blocks */
    u32 win;                            /* map window + 1 */
    u32 granted;
    u8 write;
    u8 urgent, passed;                  /* urgent: 1 = the guest waits for it, 2 = one of its realtime threads does */
    u8 miss;                            /* loads a map: one of the gate's BLKC_MAP_LOADS */
    u8 turn;                            /* holds blkc_map_turn */
    u8 map;                             /* a write's map load (no blocks) */
    u8 aged;                            /* ran past BLKC_AGE_NS: its share is given back */
};
_Static_assert(sizeof(struct blkc_ticket) <= sizeof(struct dev_blk_wtoken), "dev_blk_wtoken too small");

static u32 blkc_charged;                /* atomic: blocks of reads and writes in flight, all gates (blkc_pool_short) */
static u32 blkc_map_turn;               /* 0 = free, 1 = taken, 2 = taken and waited for (blkc_map_turn_take) */

#ifdef LKL_DEV_TEST
int dev_blk_file_test_no_cap;           /* host tests of the scheduler's own concurrency */
unsigned dev_blk_file_test_read_blocks, dev_blk_file_test_write_blocks;     /* host tests: the read and the write budget (0 = as shipped) */
#endif

static void
blkc_charge(const struct blkc_ticket *t)
{
    struct blkc_gate *g = t->gate;

    if (t->write)
        g->wblocks += t->cost;
    else
        g->blocks += t->cost;
    g->maps += t->miss;
    (void)__atomic_fetch_add(&blkc_charged, t->cost, __ATOMIC_SEQ_CST);
}

static void
blkc_uncharge(const struct blkc_ticket *t)
{
    struct blkc_gate *g = t->gate;

    if (t->write)
        g->wblocks -= t->cost;
    else
        g->blocks -= t->cost;
    g->maps -= t->miss;
    (void)__atomic_fetch_sub(&blkc_charged, t->cost, __ATOMIC_SEQ_CST);
}

/* Too few free pages above the host's reserve for a full budget of this gate and what the others have in flight: a new call would sleep in Sony's vm_wait until far more
 * are free. */
static int
blkc_pool_short(const struct blkc_gate *g)
{
    unsigned int v[4];
    u32 others;

    if (!lkl_target_host_d0(v))
        return 0;
    others = __atomic_load_n(&blkc_charged, __ATOMIC_SEQ_CST) - g->blocks - g->wblocks;
    return v[0] + v[1] <= v[2] + BLKC_BLOCK_PAGES * (BLKC_READ_BLOCKS + BLKC_WRITE_BLOCKS + others);
}

/* Once Sony's list of files with block maps is full, a map load drops the maps of the file used longest ago: with the volume's one map buffer in hand it waits for that
 * file's lock.  If that file is loading a map itself, it holds the lock and waits for the buffer, for good.  So while the list is (nearly) full, the core's gates load maps
 * one at a time; with room in it nothing is dropped and no gate waits here.  A turn that lasts longer than BLKC_AGE_NS no longer keeps the others, like any stuck call. */
static void
blkc_map_turn_take(struct blkc_ticket *t)
{
    const volatile int *list = lkl_target_bfs_map_list();
    u64 until;
    u32 seen = 0;

    if (list != NULL && list[0] + (int)BLKC_MAP_ROOM <= list[1])
        return;
    until = lkl_mw_now() + BLKC_AGE_NS;
    if (!__atomic_compare_exchange_n(&blkc_map_turn, &seen, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        while (__atomic_exchange_n(&blkc_map_turn, 2, __ATOMIC_SEQ_CST) != 0) {
            const u64 now = lkl_mw_now();

            if (now >= until)
                return;
            (void)lkl_host_wait_ms_teardown(&blkc_map_turn, 2, (u32)((until - now) / 1000000u) + 1);
        }
    t->turn = 1;
}

static void
blkc_map_turn_put(struct blkc_ticket *t)
{
    if (!t->turn)
        return;
    t->turn = 0;
    if (__atomic_exchange_n(&blkc_map_turn, 0, __ATOMIC_SEQ_CST) == 2)
        lkl_host_wake(&blkc_map_turn);
}

static void
blkc_start(struct blkc_ticket *t, u64 now)
{
    struct blkc_gate *g = t->gate;

    if (t->miss && t->part != NULL)
        t->part->loading = 1;
    t->t0 = now;
    blkc_charge(t);
    t->next = g->run;
    g->run = t;
}

/* Under g->lock: age the running calls, then grant what fits, in queue order.  Writes: the first that does not fit holds back the others.  Reads: a read
 * whose file is being written or synced (Sony's file lock), or whose file loads a map, or that needs a map while BLKC_MAP_LOADS calls load one, is stepped over (g->bfs); the first read that does not fit
 * the block budget holds back the ones behind it, except, up to BLKC_PASS_LIMIT times, urgent one-block reads.  A realtime thread's read (the
 * scheduler lets BLK_READ_MISS_RT of a disk in) does not wait for the budget.  The words to wake go to wake[]; returns their number. */
static u32
blkc_grant(struct blkc_gate *g, u32 **wake, u32 max)
{
    const u64 now = lkl_mw_now();
    struct blkc_ticket **pp, *t, *head = NULL;
    u32 n = 0, rlimit = BLKC_READ_BLOCKS, wlimit = BLKC_WRITE_BLOCKS;

    for (t = g->run; t != NULL; t = t->next)
        if (!t->aged && g->slow < BLKC_SLOW_CALLS && now - t->t0 >= BLKC_AGE_NS) {
            blkc_uncharge(t);
            t->aged = 1;
            g->slow++;
        }
    if (blkc_pool_short(g))
        return 0;
#ifdef LKL_DEV_TEST
    if (dev_blk_file_test_read_blocks != 0)
        rlimit = dev_blk_file_test_read_blocks;
    if (dev_blk_file_test_write_blocks != 0)
        wlimit = dev_blk_file_test_write_blocks;
    if (dev_blk_file_test_no_cap)
        rlimit = wlimit = 1u << 20;
#endif
    while ((t = g->wq) != NULL && n < max && g->wblocks + t->cost <= wlimit) {
        g->wq = t->next;
        blkc_start(t, now);
        wake[n++] = &t->granted;
        __atomic_store_n(&t->granted, 1, __ATOMIC_RELEASE);
    }
    for (pp = &g->rq; (t = *pp) != NULL && n < max;) {
        int miss = g->bfs && (t->part == NULL || t->part->win != t->win);
        int busy = g->bfs && t->part != NULL && (t->part->loading || (!t->map && t->part->wbusy != 0 && now - t->t0 < BLKC_AGE_NS));
        int fits;

#ifdef LKL_DEV_TEST
        if (dev_blk_file_test_no_cap)
            busy = 0;
        if (busy || (miss && g->maps >= BLKC_MAP_LOADS && !dev_blk_file_test_no_cap)) {
#else
        if (busy || (miss && g->maps >= BLKC_MAP_LOADS)) {
#endif
            pp = &t->next;
            continue;
        }
        fits = t->map || t->urgent == 2 || g->blocks == 0 ||
               (g->blocks + t->cost <= rlimit && (head == NULL || (t->urgent && t->cost == 1 && head->passed < BLKC_PASS_LIMIT)));
        if (!fits) {
            if (head == NULL)
                head = t;
            pp = &t->next;
            continue;
        }
        if (head != NULL && !t->map)
            head->passed++;
        *pp = t->next;
        t->miss = (u8)miss;
        blkc_start(t, now);
        wake[n++] = &t->granted;
        __atomic_store_n(&t->granted, 1, __ATOMIC_RELEASE);
    }
    return n;
}

/* ---- copies of Sony's block maps ------------------------------------------------------------------------------------------------------------------------------
 *
 * BFS maps each GiB of a file by a 64 KiB block of 16,384 block numbers and holds one such map per file (the second place a file has is for the upper level of files over
 * 32 GiB).  A game's data lies all over a disk's part files, so a third of its reads need another map than the file's last read did, and loading it takes a read of its own
 * before the data's, 0.7 ms.  The core copies a map after the call that made BFS load it, packs it, and gives it back to BFS before the next call that needs it.
 *
 * A copy is right as long as BFS allocates no block in its GiB, and only the core writes the part files.  So before a write call that may allocate, the copies of what it
 * writes are dropped, and until it has returned no map of the file is copied or given back (blkc_fill_begin).  BFS moves no block of a file that isn't written, and writes its
 * own map back inside the call that changed it. */
#define BLKC_MAPS_BYTES (6u << 20)      /* the most a disk's copies take; the ones used longest ago make room */
#define BLKC_MAPS_LEAST (128u << 10)
__attribute__((weak)) unsigned long lkl_host_devbuf_left(void) { return 0; }    /* host_mem.c */
struct blkc_chunk {
    u32 next;                           /* index + 1 */
    u8 b[1020];
};
struct blkc_map {
    struct blkc_map *prev, *next;
    u32 chunk, chunks;                  /* index + 1 of the first, 0 = no copy; their number */
    int at;                             /* where the map lies on the disk */
};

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

/* The next four under gate.lock. */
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

/* Under gate.lock, which it returns with: wait for the one who has the scratch map, some 50 us. */
static void
blkc_copy_wait(struct blkc_gate *g)
{
    struct blkc_maps *m = g->copies;
    const u32 seen = m->seq;

    m->waiters++;
    lkl_host_hlock_unlock(g->lock);
    (void)lkl_host_wait_ms_teardown(&m->seq, seen, BLKC_AGE_MS);
    lkl_host_hlock_lock(g->lock);
    m->waiters--;
}

/* Lock, then take the scratch map for the file; 0 = blocks of it are being allocated (still locked, not taken). */
static int
blkc_copy_take(struct blkc_gate *g, struct file_part *p)
{
    struct blkc_maps *m = g->copies;

    lkl_host_hlock_lock(g->lock);
    while (m->busy != NULL)
        blkc_copy_wait(g);
    if (p->filling != 0)
        return 0;
    m->busy = p;
    return 1;
}

/* The scratch map is free again: unlock, then wake who waits for it. */
static void
blkc_copy_done(struct blkc_gate *g)
{
    struct blkc_maps *m = g->copies;
    const int wake = m->waiters != 0;

    m->busy = NULL;
    if (wake)
        m->seq++;
    lkl_host_hlock_unlock(g->lock);
    if (wake)
        lkl_host_wake(&m->seq);
}

/* The first copy.  The copies live in what the devices left of the memory set aside for them, so they cost nobody any; an eighth stays for the next disk. */
static void
blkc_maps_room(struct blkc_maps *m)
{
    const u32 map_bytes = 4u << (blkc_map_shift() - 16);
    const u64 want = (u64)m->nmap * (map_bytes + map_bytes / 2 + sizeof(*m->chunk));    /* a map without any run takes at most 6 bytes a block */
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

/* The call that made BFS load a map is over: copy the map.  The ticket still holds the file's `loading`. */
static void
blkc_map_copy(struct blkc_ticket *t)
{
    struct blkc_gate *g = t->gate;
    struct blkc_maps *m = g->copies;
    struct blkc_pack k = { .chunk = NULL };
    struct blkc_map *x;
    const u32 n = 1u << (blkc_map_shift() - 16);
    u32 need, first = 0;
    int at = 0;

    if (t->part == NULL || t->part->maps == NULL)
        return;
    x = &t->part->maps[t->win - 1];
    if (!blkc_copy_take(g, t->part)) {
        lkl_host_hlock_unlock(g->lock);
        return;
    }
    if (x->chunk != 0 || (m->ready && m->nchunk == 0)) {
        blkc_copy_done(g);
        return;
    }
    lkl_host_hlock_unlock(g->lock);
    if (!m->ready)
        blkc_maps_room(m);
    if (file_map_get(t->part, (u64)(t->win - 1) * n, m->scratch, &at) && at > 0) {
        blkc_map_pack(&k, m->scratch, n);
        need = (k.bytes + sizeof(m->chunk->b) - 1) / sizeof(m->chunk->b);
        lkl_host_hlock_lock(g->lock);
        while (m->nfree < need && m->tail != NULL)
            blkc_copy_drop(m, m->tail);
        if (m->nfree >= need) {
            u32 last = first = m->free;

            for (u32 i = 1; i < need; i++)
                last = m->chunk[last - 1].next;
            m->free = m->chunk[last - 1].next;
            m->chunk[last - 1].next = 0;
            m->nfree -= need;
        }
        lkl_host_hlock_unlock(g->lock);
        if (first != 0) {
            k = (struct blkc_pack){ .chunk = m->chunk, .cur = first };
            blkc_map_pack(&k, m->scratch, n);
        }
    }
    lkl_host_hlock_lock(g->lock);
    if (first != 0) {
        x->chunk = first;
        x->chunks = need;
        x->at = at;
        blkc_copy_front(m, x);
    }
    blkc_copy_done(g);
}

/* The granted call needs a map BFS doesn't hold: give BFS the copy, if there is one.  Returns 1 if BFS holds the map now. */
static int
blkc_map_restore(struct blkc_ticket *t)
{
    struct blkc_gate *g = t->gate;
    struct blkc_maps *m = g->copies;
    struct blkc_pack k;
    struct blkc_map *x;
    const u32 n = 1u << (blkc_map_shift() - 16);
    const u64 base = (u64)(t->win - 1) * n;
    int at;

    if (t->part == NULL || t->part->maps == NULL)
        return 0;
    x = &t->part->maps[t->win - 1];
    if (!blkc_copy_take(g, t->part)) {
        lkl_host_hlock_unlock(g->lock);
        return 0;
    }
    if (x->chunk == 0) {
        blkc_copy_done(g);
        return 0;
    }                                   /* the copy stays while it is read: only this file's writes and blkc_map_copy drop any */
    blkc_copy_unlink(m, x);
    blkc_copy_front(m, x);
    k = (struct blkc_pack){ .chunk = m->chunk, .cur = x->chunk };
    lkl_host_hlock_unlock(g->lock);
    if (!file_map_get(t->part, base, NULL, &at)) {
        blkc_map_unpack(&k, m->scratch, n);
        file_map_put(t->part, base, m->scratch, x->at);
    }
    lkl_host_hlock_lock(g->lock);
    blkc_copy_done(g);
    return 1;
}

/* A write call that may allocate blocks in [off, off + len) of the file begins. */
static void
blkc_fill_begin(struct blkc_gate *g, struct file_part *p, u64 off, u64 len)
{
    struct blkc_maps *m = g->copies;

    if (p->maps == NULL)
        return;
    lkl_host_hlock_lock(g->lock);
    while (m->busy == p)
        blkc_copy_wait(g);
    p->filling++;
    for (u32 w = blkc_window(off); w <= blkc_window(off + len - 1); w++)
        blkc_copy_drop(m, &p->maps[w - 1]);
    lkl_host_hlock_unlock(g->lock);
}

static void
blkc_fill_end(struct blkc_gate *g, struct file_part *p)
{
    if (p->maps == NULL)
        return;
    lkl_host_hlock_lock(g->lock);
    p->filling--;
    lkl_host_hlock_unlock(g->lock);
}

/* The files are open.  Without memory for copies BFS loads its maps as before. */
static void
blkc_maps_init(struct file_ctx *c)
{
    struct blkc_maps *m = &c->copies;

    m->nmap = 0;
    for (u32 i = 0; i < c->nparts; i++)
        if (c->part[i].bfs != NULL && blkc_window(c->part[i].size - 1) > 1)
            m->nmap += blkc_window(c->part[i].size - 1);
    if (m->nmap == 0)
        return;
    m->map = dev_blk_alloc((unsigned long)m->nmap * sizeof(*m->map));
    m->scratch = dev_blk_alloc(4ul << (blkc_map_shift() - 16));
    if (m->map == NULL || m->scratch == NULL)
        return;
    c->gate.copies = m;
    for (u32 i = 0, at = 0; i < c->nparts; i++)
        if (c->part[i].bfs != NULL && blkc_window(c->part[i].size - 1) > 1) {
            c->part[i].maps = &m->map[at];
            at += blkc_window(c->part[i].size - 1);
        }
}

static void
blkc_maps_fini(struct blkc_maps *m)
{
    dev_blk_free(m->map);
    dev_blk_free(m->scratch);
    dev_blk_free(m->chunk);
}

#define BLKC_WAKE_BATCH 8u

/* Called with g->lock held: grant what fits, unlock, wake. */
static void
blkc_unlock_grant(struct blkc_gate *g)
{
    for (;;) {
        u32 *wake[BLKC_WAKE_BATCH];
        const u32 n = blkc_grant(g, wake, BLKC_WAKE_BATCH);

        lkl_host_hlock_unlock(g->lock);
        for (u32 i = 0; i < n; i++)
            lkl_host_wake(wake[i]);
        if (n < BLKC_WAKE_BATCH)
            return;
        lkl_host_hlock_lock(g->lock);
    }
}

/* Under g->lock: more urgent tickets go ahead of the others, but each of those only BLKC_PASS_LIMIT times. */
static void
blkc_queue(struct blkc_ticket **q, struct blkc_ticket *t)
{
    struct blkc_ticket **pp;

    for (pp = q; *pp != NULL; pp = &(*pp)->next)
        if (t->urgent > (*pp)->urgent && (*pp)->passed < BLKC_PASS_LIMIT)
            break;
    t->next = *pp;
    *pp = t;
    if (t->next != NULL && t->urgent > t->next->urgent)
        t->next->passed++;
}

/* Called with g->lock held and the ticket queued; returns with it granted and the lock released.  A waiter re-runs the grant every BLKC_AGE_MS: nothing else does
 * while the running calls are stuck. */
static void
blkc_wait_grant(struct blkc_ticket *t)
{
    struct blkc_gate *g = t->gate;

    blkc_unlock_grant(g);
    while (__atomic_load_n(&t->granted, __ATOMIC_ACQUIRE) == 0) {
        (void)lkl_host_wait_ms_teardown(&t->granted, 0, BLKC_AGE_MS);
        if (__atomic_load_n(&t->granted, __ATOMIC_ACQUIRE) == 0) {
            lkl_host_hlock_lock(g->lock);
            blkc_unlock_grant(g);
        }
    }
    if (t->miss) {
        blkc_map_turn_take(t);
        if (blkc_map_restore(t)) {              /* the slot for the next load: this call is one like any other now */
            blkc_map_turn_put(t);
            lkl_host_hlock_lock(g->lock);
            if (!t->aged)
                g->maps--;
            t->miss = 0;
            t->part->loading = 0;
            t->part->win = t->win;
            blkc_unlock_grant(g);
        }
    }
}

static void
blkc_ticket_init(struct blkc_ticket *t, struct blkc_gate *g, struct file_part *part)
{
    dev_memset(t, 0, sizeof(*t));
    t->gate = g;
    t->part = part;
}

/* Wait until `blocks` 64 KiB blocks of `p` (NULL: an unknown file) starting at part-file byte `off` may be read.  `urgent`: the guest waits for this very read.  The
 * blocks Sony reads ahead are charged once per sequential stream of the part. */
static void
blkc_read_begin(struct blkc_ticket *t, struct blkc_gate *g, struct file_part *p, u64 off, u32 blocks, int urgent)
{
    blkc_ticket_init(t, g, p);
    t->urgent = (u8)urgent;
    t->block = off / DEV_BLK_BFS_BLOCK_BYTES;
    t->win = blkc_window(off);
    lkl_host_hlock_lock(g->lock);
    t->cost = blocks;
    if (p != NULL && g->bfs) {
        const int seq = off == p->ra_next;

        if ((seq || blocks > 1) && !(seq && p->ra_on))
            t->cost += BLKC_AHEAD_BLOCKS;
        p->ra_on = (u8)(seq || blocks > 1);
        p->ra_next = (off / DEV_BLK_BFS_BLOCK_BYTES + blocks) * DEV_BLK_BFS_BLOCK_BYTES;
    }
    if (t->cost > BLKC_READ_BLOCKS)
        t->cost = BLKC_READ_BLOCKS;
    t->t0 = lkl_mw_now();
    blkc_queue(&g->rq, t);
    blkc_wait_grant(t);
}

/* A write call loads the block map of what it writes, too: it counts as a map load when Sony does not hold the map. */
static void
blkc_map_begin(struct blkc_ticket *t, struct blkc_gate *g, struct file_part *p, u64 off)
{
    blkc_ticket_init(t, g, p);
    t->map = 1;
    t->win = blkc_window(off);
    lkl_host_hlock_lock(g->lock);
    t->t0 = lkl_mw_now();
    blkc_queue(&g->rq, t);
    blkc_wait_grant(t);
}

static void
blkc_write_init(struct blkc_ticket *t, struct blkc_gate *g, int urgent, u32 blocks)
{
    blkc_ticket_init(t, g, NULL);
    t->write = 1;
    t->urgent = (u8)urgent;
    t->cost = blocks;
}

static void
blkc_write_begin(struct blkc_ticket *t, struct blkc_gate *g, int urgent, u32 blocks)
{
    blkc_write_init(t, g, urgent, blocks);
    lkl_host_hlock_lock(g->lock);
    t->t0 = lkl_mw_now();
    blkc_queue(&g->wq, t);
    blkc_wait_grant(t);
}

/* A write token without waiting: only when no one waits for one and it fits now. */
static int
blkc_write_try(struct blkc_ticket *t, struct blkc_gate *g, int urgent, u32 blocks)
{
    u32 *wake[1], n;
    int granted;

    blkc_write_init(t, g, urgent, blocks);
    lkl_host_hlock_lock(g->lock);
    if (g->wq != NULL) {
        lkl_host_hlock_unlock(g->lock);
        return 0;
    }
    t->t0 = lkl_mw_now();
    g->wq = t;
    n = blkc_grant(g, wake, 1);             /* writes go first and no other waits: this grants us, or a read whose turn it is */
    granted = t->granted != 0;
    if (!granted)
        g->wq = NULL;
    lkl_host_hlock_unlock(g->lock);
    if (!granted && n != 0)
        lkl_host_wake(wake[0]);
    return granted;
}

/* The granted write token starts a host call of `blocks` blocks: the age clock starts over.  `last`: no further call follows on it, so it can shrink to this one. */
static void
blkc_write_call(struct blkc_ticket *t, u32 blocks, int last)
{
    struct blkc_gate *g = t->gate;

    lkl_host_hlock_lock(g->lock);
    if (t->aged) {
        t->aged = 0;
        g->slow--;
    } else {
        blkc_uncharge(t);
    }
    if (last && blocks < t->cost)
        t->cost = blocks;
    blkc_charge(t);
    t->t0 = lkl_mw_now();
    blkc_unlock_grant(g);
}

static void
blkc_end(struct blkc_ticket *t)
{
    struct blkc_gate *g = t->gate;
    struct blkc_ticket **pp;

    if (!t->granted)
        return;
    blkc_map_turn_put(t);
    if (t->miss)
        blkc_map_copy(t);
    lkl_host_hlock_lock(g->lock);
    for (pp = &g->run; *pp != t; pp = &(*pp)->next)
        ;
    *pp = t->next;
    if (t->aged)
        g->slow--;
    else
        blkc_uncharge(t);
    if (t->part != NULL && t->miss) {
        t->part->loading = 0;
        t->part->win = t->win;
    }
    t->granted = 0;
    blkc_unlock_grant(g);
}

/* A write or an fsync of the file starts (+1) or ended (-1): reads of it wait at the gate, not in Sony's file lock. */
static void
blkc_part_busy(struct blkc_gate *g, struct file_part *p, int d)
{
    lkl_host_hlock_lock(g->lock);
    p->wbusy += (u32)d;
    if (d < 0 && p->wbusy == 0)
        blkc_unlock_grant(g);
    else
        lkl_host_hlock_unlock(g->lock);
}

/* An urgent read waits for the block being read: that read becomes as urgent, in the place its age gives it among those. */
static void
blkc_boost(struct blkc_gate *g, const struct file_part *p, u64 block, int urgent)
{
    struct blkc_ticket **pp, *t;

    lkl_host_hlock_lock(g->lock);
    for (pp = &g->rq; (t = *pp) != NULL; pp = &t->next)
        if (t->part == p && t->block == block && t->urgent < urgent && !t->map) {
            *pp = t->next;
            t->urgent = (u8)urgent;
            for (pp = &g->rq; *pp != NULL && ((*pp)->urgent > urgent || ((*pp)->urgent == urgent && (*pp)->t0 <= t->t0)); pp = &(*pp)->next)
                ;
            t->next = *pp;
            *pp = t;
            break;
        }
    blkc_unlock_grant(g);
}

/* `g` is zeroed. */
static int
blkc_gate_init(struct blkc_gate *g)
{
    void *lock = lkl_host_hlock_alloc();

    if (lock == NULL)
        return -1;
    g->bfs = dev_ki->bfs_fbc_sync != NULL;
#if LKL_CORE_TEST
    g->bfs |= lkl_core_user_option("blk_bfs", 0) != 0;    /* the disk model has them too */
#endif
    __atomic_store_n(&g->lock, lock, __ATOMIC_SEQ_CST);
    return 0;
}

/* ---- the gate for other host file I/O (lkl_blk_gate.h) ------------------------------------------------------------------------------------------------------ */

static struct {
    struct blkc_gate gate;              /* gate.lock is NULL while no disk exists */
    u32 calls;                          /* atomic: the calls using it */
} blkc_hostfs;
static u32 blkc_disks;

/* A disk is added: the first one opens innerhostfs's gate and raises Sony's limit on files with maps. */
static int
blkc_disk_get(void)
{
    if (blkc_disks == 0) {
        dev_memset(&blkc_hostfs.gate, 0, sizeof(blkc_hostfs.gate));     /* nothing a killed core left counts */
        blkc_charged = blkc_map_turn = 0;
        if (blkc_gate_init(&blkc_hostfs.gate) != 0)
            return -1;
        file_bfs_map_limit(1);
    }
    blkc_disks++;
    return 0;
}

static void
blkc_disk_put(void)
{
    void *lock;
    u32 seen;

    if (--blkc_disks != 0)
        return;
    file_bfs_map_limit(0);
    lock = blkc_hostfs.gate.lock;
    __atomic_store_n(&blkc_hostfs.gate.lock, NULL, __ATOMIC_SEQ_CST);
    while ((seen = __atomic_load_n(&blkc_hostfs.calls, __ATOMIC_SEQ_CST)) != 0)
        (void)lkl_host_wait_ms_teardown(&blkc_hostfs.calls, seen, BLKC_AGE_MS);
    lkl_host_hlock_free(lock);
}

struct blkc_ext {
    struct blkc_ticket data, map;
    u32 on;
};
_Static_assert(sizeof(struct blkc_ext) <= sizeof(struct lkl_blk_gate_io), "lkl_blk_gate_io too small");

static void
blkc_ext_release(void)
{
    if (__atomic_sub_fetch(&blkc_hostfs.calls, 1, __ATOMIC_SEQ_CST) == 0 && __atomic_load_n(&blkc_hostfs.gate.lock, __ATOMIC_SEQ_CST) == NULL)
        lkl_host_wake(&blkc_hostfs.calls);
}

void
lkl_blk_gate_io_begin(struct lkl_blk_gate_io *io, unsigned long long off, unsigned long len, int write)
{
    struct blkc_ext *x = (struct blkc_ext *)(void *)io;
    const u32 blocks = len == 0 ? 1 : (u32)((off + len - 1) / DEV_BLK_BFS_BLOCK_BYTES - off / DEV_BLK_BFS_BLOCK_BYTES + 1);

    dev_memset(x, 0, sizeof(*x));
    (void)__atomic_add_fetch(&blkc_hostfs.calls, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&blkc_hostfs.gate.lock, __ATOMIC_SEQ_CST) == NULL) {
        blkc_ext_release();
        return;
    }
    x->on = 1;
    if (write) {
        blkc_write_begin(&x->data, &blkc_hostfs.gate, 1, blocks < BLKC_WRITE_CALL_BLOCKS ? blocks : BLKC_WRITE_CALL_BLOCKS);
        blkc_map_begin(&x->map, &blkc_hostfs.gate, NULL, off);
    } else {
        blkc_read_begin(&x->data, &blkc_hostfs.gate, NULL, off, blocks, 1);
    }
}

void
lkl_blk_gate_io_end(struct lkl_blk_gate_io *io)
{
    struct blkc_ext *x = (struct blkc_ext *)(void *)io;

    if (!x->on)
        return;
    blkc_end(&x->map);
    blkc_end(&x->data);
    x->on = 0;
    blkc_ext_release();
}
