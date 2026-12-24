/*
 * dev_blk_cache.inc - what the file backend (dev_blk_file.c, which includes this) puts between the guest's requests and Sony's filesystem, shared by every disk:
 *
 *  - the block cache: 64 KiB blocks of the part files, hashed, least recently used.  Sub-block reads are served from it (one host read of the whole block, which costs what
 *    4 KiB costs), a second read of a block that is being read waits for the first, partial writes assemble in it, and no payload is copied under its lock.
 *  - the gate: at most BLKC_READ_BLOCKS 64 KiB blocks of host reads in flight over all disks (read-backs, error probes and the blocks Sony reads ahead included), at most
 *    BLKC_WRITE_CALLS host writes, and at most one read that needs a block map Sony does not hold.  All three shrink while the console's pool fills with wired pages.
 */

#ifdef LKL_DEV_TEST
unsigned dev_blk_file_test_cache_blocks;        /* host tests: the cache's size (0 = as shipped) */
#endif

#define BLKC_BYTES (64u << 20)          /* donated memory */
#define BLKC_BYTES_HEAP (8u << 20)      /* no donated memory: the cache is host kernel heap */
#define BLKC_HASH 2048u

struct blkc_slot {
    struct blkc_slot *hnext;
    struct blkc_slot *prev, *next;      /* LRU list, most recently used first */
    const void *owner;                  /* the disk's file_ctx */
    u64 block;                          /* block index inside the part file */
    u32 part;
    u32 refs;                           /* readers copying out of data */
    u32 seq, waiters;                   /* seq: bumped and woken when `loading` or `pinned` ends */
    u8 hashed;                          /* findable; a slot dropped while in use stays unhashed until it is free */
    u8 loading;                         /* data is being read or assembled */
    u8 pinned;                          /* a host write call is assembling or writing it */
    u8 *data;
};

static struct {
    void *lock;                         /* a few instructions at a time: never a copy, a wait or a host call */
    u32 users, n;                       /* disks using the cache / slots */
    struct blkc_slot *slot;
    u8 *data;
    struct blkc_slot *head, *tail;
    u32 free_seq, free_waiters;         /* a writer that found every slot busy */
    struct blkc_slot *hash[BLKC_HASH];
} blkc;

/* ---- cache ------------------------------------------------------------------------------------------------------------------------------------------------ */

static u32
blkc_bucket(const void *owner, u32 part, u64 block)
{
    u64 h = ((u64)(unsigned long)owner >> 6) ^ ((u64)part << 40) ^ block;

    return (u32)((h * 0x9e3779b97f4a7c15ull) >> 40) % BLKC_HASH;
}

static void
blkc_lru_unlink(struct blkc_slot *s)
{
    if (s->prev != NULL)
        s->prev->next = s->next;
    else
        blkc.head = s->next;
    if (s->next != NULL)
        s->next->prev = s->prev;
    else
        blkc.tail = s->prev;
}

static void
blkc_lru_front(struct blkc_slot *s)
{
    if (blkc.head == s)
        return;
    blkc_lru_unlink(s);
    s->prev = NULL;
    s->next = blkc.head;
    if (blkc.head != NULL)
        blkc.head->prev = s;
    blkc.head = s;
    if (blkc.tail == NULL)
        blkc.tail = s;
}

static void
blkc_lru_back(struct blkc_slot *s)
{
    if (blkc.tail == s)
        return;
    blkc_lru_unlink(s);
    s->next = NULL;
    s->prev = blkc.tail;
    if (blkc.tail != NULL)
        blkc.tail->next = s;
    blkc.tail = s;
    if (blkc.head == NULL)
        blkc.head = s;
}

static struct blkc_slot *
blkc_find(const void *owner, u32 part, u64 block)
{
    for (struct blkc_slot *s = blkc.hash[blkc_bucket(owner, part, block)]; s != NULL; s = s->hnext)
        if (s->owner == owner && s->part == part && s->block == block)
            return s;
    return NULL;
}

/* Make the slot unfindable and next to be reused (its current users keep their data). */
static void
blkc_drop(struct blkc_slot *s)
{
    struct blkc_slot **pp;

    if (!s->hashed)
        return;
    for (pp = &blkc.hash[blkc_bucket(s->owner, s->part, s->block)]; *pp != s; pp = &(*pp)->hnext)
        ;
    *pp = s->hnext;
    s->hashed = 0;
    blkc_lru_back(s);
}

/* The least recently used idle slot, keyed for (owner, part, block); NULL if every slot is in use. */
static struct blkc_slot *
blkc_claim(const void *owner, u32 part, u64 block)
{
    struct blkc_slot *s;
    u32 b;

    for (s = blkc.tail; s != NULL && (s->refs != 0 || s->loading || s->pinned); s = s->prev)
        ;
    if (s == NULL)
        return NULL;
    blkc_drop(s);
    s->owner = owner;
    s->part = part;
    s->block = block;
    b = blkc_bucket(owner, part, block);
    s->hnext = blkc.hash[b];
    blkc.hash[b] = s;
    s->hashed = 1;
    blkc_lru_front(s);
    return s;
}

/* Under the lock; returns with it held again. */
static void
blkc_wait(u32 *seq, u32 *waiters)
{
    const u32 seen = *seq;

    (*waiters)++;
    lkl_host_hlock_unlock(blkc.lock);
    (void)lkl_host_wait_ms_teardown(seq, seen, 100);
    lkl_host_hlock_lock(blkc.lock);
    (*waiters)--;
}

/* Unlock, then wake whoever waits for this slot's state or for a free slot. */
static void
blkc_unlock_wake(struct blkc_slot *s)
{
    u32 *a = NULL, *b = NULL;

    if (s->waiters != 0) {
        s->seq++;
        a = &s->seq;
    }
    if (blkc.free_waiters != 0 && s->refs == 0 && !s->loading && !s->pinned) {
        blkc.free_seq++;
        b = &blkc.free_seq;
    }
    lkl_host_hlock_unlock(blkc.lock);
    if (a != NULL)
        lkl_host_wake(a);
    if (b != NULL)
        lkl_host_wake(b);
}

static void
blkc_unref(struct blkc_slot *s)
{
    lkl_host_hlock_lock(blkc.lock);
    s->refs--;
    blkc_unlock_wake(s);
}

/* Forget a block the host has just rewritten behind the cache. */
static void
blkc_forget(const void *owner, u32 part, u64 block)
{
    struct blkc_slot *s;

    lkl_host_hlock_lock(blkc.lock);
    s = blkc_find(owner, part, block);
    if (s != NULL)
        blkc_drop(s);
    lkl_host_hlock_unlock(blkc.lock);
}

static int
blkc_get(unsigned long cache_bytes)
{
    u32 n;

    if (blkc.users != 0) {
        blkc.users++;
        return 0;
    }
    blkc.lock = lkl_host_hlock_alloc();
    if (blkc.lock == NULL)
        return -1;
    n = (u32)(cache_bytes / DEV_BLK_BFS_BLOCK_BYTES);
#ifdef LKL_DEV_TEST
    if (dev_blk_file_test_cache_blocks != 0)
        n = dev_blk_file_test_cache_blocks;
#endif
    blkc.data = dev_blk_donated((unsigned long)n * DEV_BLK_BFS_BLOCK_BYTES);
    if (blkc.data == NULL) {
        n = BLKC_BYTES_HEAP / DEV_BLK_BFS_BLOCK_BYTES < n ? BLKC_BYTES_HEAP / DEV_BLK_BFS_BLOCK_BYTES : n;
        blkc.data = dev_alloc((unsigned long)n * DEV_BLK_BFS_BLOCK_BYTES);
    }
    blkc.slot = blkc.data != NULL ? dev_blk_alloc((unsigned long)n * sizeof(*blkc.slot)) : NULL;
    if (blkc.slot == NULL) {
        dev_blk_free(blkc.data);
        lkl_host_hlock_free(blkc.lock);
        blkc.lock = NULL;
        return -1;
    }
    blkc.n = n;
    blkc.users = 1;
    blkc.head = blkc.tail = NULL;
    dev_memset(blkc.hash, 0, sizeof(blkc.hash));
    for (u32 i = 0; i < n; i++) {
        struct blkc_slot *s = &blkc.slot[i];

        s->data = blkc.data + (unsigned long)i * DEV_BLK_BFS_BLOCK_BYTES;
        s->next = blkc.head;
        if (blkc.head != NULL)
            blkc.head->prev = s;
        blkc.head = s;
        if (blkc.tail == NULL)
            blkc.tail = s;
    }
    return 0;
}

/* A disk goes away: no request of it is left, so none of its slots is in use. */
static void
blkc_put(const void *owner)
{
    lkl_host_hlock_lock(blkc.lock);
    for (u32 i = 0; i < blkc.n; i++)
        if (blkc.slot[i].owner == owner)
            blkc_drop(&blkc.slot[i]);
    lkl_host_hlock_unlock(blkc.lock);
    if (--blkc.users != 0)
        return;
    lkl_host_hlock_free(blkc.lock);
    dev_blk_free(blkc.slot);
    dev_blk_free(blkc.data);
    blkc.lock = NULL;
    blkc.slot = NULL;
    blkc.data = NULL;
    blkc.n = 0;
}

/* ---- gate ------------------------------------------------------------------------------------------------------------------------------------------------- */

#define BLKC_READ_BLOCKS 6u
#define BLKC_WRITE_CALLS 2u
#define BLKC_CALL_BLOCKS 4u             /* the most one host read call asks for */
#define BLKC_AHEAD_BLOCKS 3u            /* BFS starts 2-4 more block reads behind a read that crosses a block or continues the file's last one, O_DIRECT or not */
#define BLKC_MAP_SHIFT 30u              /* BFS keeps two block maps per file, each covering 1 GiB; a read outside them loads one through a single buffer of the whole volume */
/* Wired pages of VM domain 0 (16 KiB; the domain has 2170 MiB).  Idle is about 450 MiB, a game about 1000; free pages swing widely in healthy sessions, wired ones do not. */
#define BLKC_WIRED_HIGH ((1400u << 20) >> 14)
#define BLKC_WIRED_FULL ((1650u << 20) >> 14)
#define BLKC_PASS_LIMIT 16u             /* urgent reads that may overtake one other waiter */

static u32
blkc_window(u64 off)
{
#if LKL_CORE_TEST
    return (u32)(off >> lkl_core_user_option("blk_bfs_map_shift", BLKC_MAP_SHIFT)) + 1;     /* the disk model's windows */
#else
    return (u32)(off >> BLKC_MAP_SHIFT) + 1;
#endif
}

__attribute__((weak)) unsigned int lkl_target_host_d0_wired(void) { return 0; }     /* ps5_hostbe.c; 0 = unknown */

struct blkc_ticket {
    struct blkc_ticket *next;
    struct file_part *part;
    u32 cost;                           /* blocks asked for, then blocks granted */
    u32 win;                            /* map window + 1 the read starts in */
    u32 passed;
    u8 urgent, miss;
    u32 granted;
};

static struct {
    void *lock;
    u32 users;
    u32 blocks, writes, miss_busy;
    u32 write_seq, write_waiters;
    struct blkc_ticket *q;
} gate;

#ifdef LKL_DEV_TEST
int dev_blk_file_test_no_cap;           /* host tests of the scheduler's own concurrency */
unsigned dev_blk_file_test_wired;       /* host tests: the wired pages the host reports */
#endif

static u32
blkc_level(void)
{
    u32 wired = lkl_target_host_d0_wired();

#ifdef LKL_DEV_TEST
    wired = dev_blk_file_test_wired;
#endif
    return wired >= BLKC_WIRED_FULL ? 2 : wired >= BLKC_WIRED_HIGH ? 1 : 0;
}

static u32
blkc_read_limit(u32 level)
{
#ifdef LKL_DEV_TEST
    if (dev_blk_file_test_no_cap)
        return 1u << 20;
#endif
    return level == 0 ? BLKC_READ_BLOCKS : level == 1 ? BLKC_READ_BLOCKS / 2 : 1;
}

static int
blkc_mapped(const struct file_part *p, u32 win)
{
    return p->win[0] == win || p->win[1] == win;
}

/* Sony holds the maps of the last two windows of a file, however they got there. */
static void
blkc_map_loaded(struct file_part *p, u32 win)
{
    if (p->win[0] == win)
        return;
    p->win[1] = p->win[0];
    p->win[0] = win;
}

/* Under gate.lock: grant what fits, in queue order.  A read that needs a map while another one is loading is stepped over (hits pass); the first read that does not fit
 * the block budget stops the walk (so a wide read is not starved by narrow ones).  The words to wake go to wake[]; returns their number. */
static u32
blkc_grant(u32 **wake, u32 max)
{
    const u32 limit = blkc_read_limit(blkc_level());
    struct blkc_ticket **pp = &gate.q, *t;
    u32 n = 0;

    while ((t = *pp) != NULL && n < max) {
        const int miss = !blkc_mapped(t->part, t->win);
        u32 cost = t->cost < limit ? t->cost : limit;

#ifdef LKL_DEV_TEST
        if (miss && gate.miss_busy && !dev_blk_file_test_no_cap) {
#else
        if (miss && gate.miss_busy) {
#endif
            pp = &t->next;
            continue;
        }
        if (gate.blocks != 0 && gate.blocks + cost > limit)
            break;
        *pp = t->next;
        gate.blocks += cost;
        gate.miss_busy += (u32)miss;
        t->cost = cost;
        t->miss = (u8)miss;
        wake[n++] = &t->granted;
        __atomic_store_n(&t->granted, 1, __ATOMIC_RELEASE);
    }
    return n;
}

#define BLKC_WAKE_BATCH 8u

static void
blkc_wake(u32 **wake, u32 n)
{
    for (u32 i = 0; i < n; i++)
        lkl_host_wake(wake[i]);
}

/* Wait until `blocks` 64 KiB blocks of `p` starting at part-file byte `off` may be read.  `urgent`: the guest waits for this very read. */
static void
blkc_read_begin(struct blkc_ticket *t, struct file_part *p, u64 off, u32 blocks, int urgent)
{
    u32 *wake[BLKC_WAKE_BATCH], n;
    struct blkc_ticket **pp;

    t->part = p;
    t->win = blkc_window(off);
    t->urgent = (u8)urgent;
    t->passed = 0;
    t->granted = 0;
    lkl_host_hlock_lock(gate.lock);
    t->cost = blocks + (blocks > 1 || off == p->ra_next ? BLKC_AHEAD_BLOCKS : 0);
    p->ra_next = (off / DEV_BLK_BFS_BLOCK_BYTES + blocks) * DEV_BLK_BFS_BLOCK_BYTES;
    for (pp = &gate.q; *pp != NULL; pp = &(*pp)->next)
        if (urgent && !(*pp)->urgent && (*pp)->passed < BLKC_PASS_LIMIT)
            break;
    t->next = *pp;
    *pp = t;
    if (t->next != NULL && urgent && !t->next->urgent)
        t->next->passed++;
    n = blkc_grant(wake, BLKC_WAKE_BATCH);
    lkl_host_hlock_unlock(gate.lock);
    blkc_wake(wake, n);
    while (__atomic_load_n(&t->granted, __ATOMIC_ACQUIRE) == 0)
        (void)lkl_host_wait_ms_teardown(&t->granted, 0, 100);
}

static void
blkc_read_end(struct blkc_ticket *t)
{
    u32 *wake[BLKC_WAKE_BATCH], n;

    lkl_host_hlock_lock(gate.lock);
    gate.blocks -= t->cost;
    gate.miss_busy -= t->miss;
    blkc_map_loaded(t->part, t->win);
    n = blkc_grant(wake, BLKC_WAKE_BATCH);
    lkl_host_hlock_unlock(gate.lock);
    blkc_wake(wake, n);
}

static void
blkc_write_begin(void)
{
    lkl_host_hlock_lock(gate.lock);
    for (;;) {
        u32 limit = blkc_level() == 0 ? BLKC_WRITE_CALLS : 1, seen;

#ifdef LKL_DEV_TEST
        if (dev_blk_file_test_no_cap)
            limit = 1u << 20;
#endif
        if (gate.writes < limit)
            break;
        seen = gate.write_seq;
        gate.write_waiters++;
        lkl_host_hlock_unlock(gate.lock);
        (void)lkl_host_wait_ms_teardown(&gate.write_seq, seen, 100);
        lkl_host_hlock_lock(gate.lock);
        gate.write_waiters--;
    }
    gate.writes++;
    lkl_host_hlock_unlock(gate.lock);
}

/* A write call loads the block map of what it writes, too. */
static void
blkc_write_end(struct file_part *p, u64 off)
{
    int wake;

    lkl_host_hlock_lock(gate.lock);
    blkc_map_loaded(p, blkc_window(off));
    gate.writes--;
    wake = gate.write_waiters != 0;
    if (wake)
        gate.write_seq++;
    lkl_host_hlock_unlock(gate.lock);
    if (wake)
        lkl_host_wake(&gate.write_seq);
}

static int
blkc_gate_get(void)
{
    if (gate.users == 0) {
        gate.lock = lkl_host_hlock_alloc();
        if (gate.lock == NULL)
            return -1;
        gate.blocks = gate.writes = gate.miss_busy = gate.write_waiters = 0;
        gate.q = NULL;
    }
    gate.users++;
    return 0;
}

static void
blkc_gate_put(void)
{
    if (--gate.users == 0) {
        lkl_host_hlock_free(gate.lock);
        gate.lock = NULL;
    }
}
