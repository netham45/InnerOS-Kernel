/*
 * dev_blk_cache.inc - what the file backend (dev_blk_file.c, which includes this) puts between the guest's requests and Sony's filesystem, shared by every disk:
 *
 *  - the block cache: 64 KiB blocks of the part files, hashed, least recently used.  Sub-block reads are served from it (one host read of the whole block, which costs what
 *    4 KiB costs), a second read of a block that is being read waits for the first, partial writes assemble in it, and no payload is copied under its lock.
 *  - the gate: every host call of every disk (and innerhostfs, lkl_blk_gate.h) takes a ticket first.  At most BLKC_READ_BLOCKS 64 KiB blocks of reads are in flight
 *    (read-backs, error probes and the blocks Sony reads ahead included), at most BLKC_WRITE_BLOCKS blocks of writes and fsyncs, and at most one call that loads a block
 *    map Sony does not hold; each disk always gets one read, and swap and non-swap writes keep BLKC_WRITE_RESERVE blocks each.  A call still running after BLKC_AGE_NS
 *    gives its share back (at most BLKC_SLOW_CALLS of them at once), so a few stuck calls never stop the rest.
 */

#ifdef LKL_DEV_TEST
unsigned dev_blk_file_test_cache_blocks;        /* host tests: the cache's size (0 = as shipped) */
#endif

/* Linux keeps what is read again; this holds the blocks that requests in flight share.  The load bench (core/dev/test/dev_blk_load_bench.inc) reads as fast with 4 MiB, but
 * there the eight writing calls of two disks could pin every block (BLKC_WRITE_CALL_BLOCKS each) and wait for one another. */
#define BLKC_BYTES (8u << 20)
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
    u8 hurry;                           /* the urgency of a read that waits for this block: its read-back gets it too */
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
    s->hurry = 0;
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
    blkc.data = dev_blk_alloc((unsigned long)n * DEV_BLK_BFS_BLOCK_BYTES);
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

#define BLKC_READ_BLOCKS 24u            /* eight reads of up to three blocks each: as many as a disk's workers have in the host (BLK_READ_MISS_MAX) */
#define BLKC_AHEAD_BLOCKS 3u            /* BFS starts 2-4 more block reads behind a read that crosses a block or continues the file's last one, O_DIRECT or not */
#define BLKC_BUSY_BLOCKS 3u             /* this many blocks of reads under way keep the disk busy: from here on what Sony reads ahead for nothing costs other reads */
#define BLKC_CALL_BLOCKS 8u             /* the most one host read call asks for */
#define BLKC_WRITE_BLOCKS 24u
#define BLKC_WRITE_RESERVE 8u           /* blocks each of swap and non-swap writes can always use */
#define BLKC_AGE_NS 50000000ull
#define BLKC_AGE_MS 50u
#define BLKC_SLOW_CALLS 8u              /* calls that may have given their share back at once */
#define BLKC_MAP_SHIFT 30u              /* BFS keeps two block maps per file, each covering 1 GiB; a call outside them loads one through a single buffer of the whole volume */
/* Pages above the host's reserve below which no new call starts (it would sleep in Sony's vm_wait until far more are free): what a full budget takes, four a block. */
#define BLKC_D0_MARGIN (4u * (BLKC_READ_BLOCKS + BLKC_WRITE_BLOCKS))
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

#if !LKL_TARGET_HOST_D0
__attribute__((weak)) int lkl_target_host_d0(unsigned int v[4]) { (void)v; return 0; }     /* ps5_hostbe.c; 0 = unknown */
#else
extern int lkl_target_host_d0(unsigned int v[4]);
#endif

struct blkc_ticket {
    struct blkc_ticket *next;           /* the wait queue, then the running list */
    struct file_part *part;             /* the file read or whose map is loaded; NULL: unknown (innerhostfs, probes) or a data write */
    u32 *running;                       /* reads: the owner's count of charged reads */
    u64 t0;                             /* queued, then granted / started */
    u64 block;                          /* reads: first block of the part (blkc_boost) */
    u32 cost;                           /* blocks */
    u32 win;                            /* map window + 1 */
    u32 granted;
    u8 write, cls;                      /* a write ticket; its class (1 = swap) */
    u8 urgent, passed;                  /* urgent: 1 = the guest waits for it, 2 = one of its realtime threads does */
    u8 miss;                            /* holds the map slot */
    u8 map;                             /* a write's map load (no blocks) */
    u8 aged;                            /* ran past BLKC_AGE_NS: its share is given back */
};
_Static_assert(sizeof(struct blkc_ticket) <= sizeof(struct dev_blk_wtoken), "dev_blk_wtoken too small");

static struct {
    void *lock;                         /* allocated once; a few instructions at a time */
    u32 users, ext;                     /* disks / innerhostfs calls using the gate */
    u32 blocks, wblocks[2], maps, slow;
    u8 bfs;                             /* the files are on Sony's BFS: its block maps, its file lock and its reading ahead cost what is said here; elsewhere there are none */
    u32 ext_running;                    /* charged reads of innerhostfs */
    struct blkc_ticket *rq, *wq, *run;
} gate;

#ifdef LKL_DEV_TEST
int dev_blk_file_test_no_cap;           /* host tests of the scheduler's own concurrency */
unsigned dev_blk_file_test_read_blocks, dev_blk_file_test_write_blocks;     /* host tests: the read and the write budget (0 = as shipped) */
#endif

static void
blkc_charge(const struct blkc_ticket *t)
{
    if (t->write)
        gate.wblocks[t->cls] += t->cost;
    else if (!t->map) {
        gate.blocks += t->cost;
        (*t->running)++;
    }
    gate.maps += t->miss;
}

static void
blkc_uncharge(const struct blkc_ticket *t)
{
    if (t->write)
        gate.wblocks[t->cls] -= t->cost;
    else if (!t->map) {
        gate.blocks -= t->cost;
        (*t->running)--;
    }
    gate.maps -= t->miss;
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

static int
blkc_pool_short(void)
{
    unsigned int v[4];

    return lkl_target_host_d0(v) && v[0] + v[1] <= v[2] + BLKC_D0_MARGIN;
}

static void
blkc_start(struct blkc_ticket *t, u64 now)
{
    if (t->miss && t->part != NULL)
        t->part->loading = 1;
    t->t0 = now;
    blkc_charge(t);
    t->next = gate.run;
    gate.run = t;
}

/* Under gate.lock: age the running calls, then grant what fits, in queue order.  Writes: per class, the first that does not fit holds back its class.  Reads: a read
 * whose file is being written or synced (Sony's file lock), or whose file loads a map, or that needs the busy map slot, is stepped over (gate.bfs); the first read that does not fit
 * the block budget holds back the ones behind it, except a disk's only read and, up to BLKC_PASS_LIMIT times, urgent one-block reads.  A realtime thread's read (the
 * scheduler lets BLK_READ_MISS_RT of a disk in) does not wait for the budget.  The words to wake go to wake[]; returns their number. */
static u32
blkc_grant(u32 **wake, u32 max)
{
    const u64 now = lkl_mw_now();
    struct blkc_ticket **pp, *t, *head = NULL;
    u32 n = 0, rlimit = BLKC_READ_BLOCKS, wlimit = BLKC_WRITE_BLOCKS;
    u8 stop[2] = { 0, 0 };

    for (t = gate.run; t != NULL; t = t->next)
        if (!t->aged && gate.slow < BLKC_SLOW_CALLS && now - t->t0 >= BLKC_AGE_NS) {
            blkc_uncharge(t);
            t->aged = 1;
            gate.slow++;
        }
    if (blkc_pool_short())
        return 0;
#ifdef LKL_DEV_TEST
    if (dev_blk_file_test_read_blocks != 0)
        rlimit = dev_blk_file_test_read_blocks;
    if (dev_blk_file_test_write_blocks != 0)
        wlimit = dev_blk_file_test_write_blocks;
    if (dev_blk_file_test_no_cap)
        rlimit = wlimit = 1u << 20;
#endif
    for (pp = &gate.wq; (t = *pp) != NULL && n < max;) {
        const u32 other = gate.wblocks[!t->cls] > BLKC_WRITE_RESERVE ? gate.wblocks[!t->cls] : BLKC_WRITE_RESERVE;

        if (stop[t->cls] || gate.wblocks[t->cls] + t->cost + other > wlimit) {
            stop[t->cls] = 1;
            pp = &t->next;
            continue;
        }
        *pp = t->next;
        blkc_start(t, now);
        wake[n++] = &t->granted;
        __atomic_store_n(&t->granted, 1, __ATOMIC_RELEASE);
    }
    for (pp = &gate.rq; (t = *pp) != NULL && n < max;) {
        int miss = gate.bfs && (t->part == NULL || !blkc_mapped(t->part, t->win));
        int busy = gate.bfs && t->part != NULL && (t->part->loading || (!t->map && t->part->wbusy != 0 && now - t->t0 < BLKC_AGE_NS));
        int fits;

#ifdef LKL_DEV_TEST
        if (dev_blk_file_test_no_cap)
            busy = 0;
        if (busy || (miss && gate.maps != 0 && !dev_blk_file_test_no_cap)) {
#else
        if (busy || (miss && gate.maps != 0)) {
#endif
            pp = &t->next;
            continue;
        }
        fits = t->map || t->urgent == 2 || *t->running == 0 ||
               (gate.blocks + t->cost <= rlimit && (head == NULL || (t->urgent && t->cost == 1 && head->passed < BLKC_PASS_LIMIT)));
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

#define BLKC_WAKE_BATCH 8u

/* Called with gate.lock held: grant what fits, unlock, wake. */
static void
blkc_unlock_grant(void)
{
    for (;;) {
        u32 *wake[BLKC_WAKE_BATCH];
        const u32 n = blkc_grant(wake, BLKC_WAKE_BATCH);

        lkl_host_hlock_unlock(gate.lock);
        for (u32 i = 0; i < n; i++)
            lkl_host_wake(wake[i]);
        if (n < BLKC_WAKE_BATCH)
            return;
        lkl_host_hlock_lock(gate.lock);
    }
}

/* Under gate.lock: more urgent tickets go ahead of the others, but each of those only BLKC_PASS_LIMIT times. */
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

/* Called with gate.lock held and the ticket queued; returns with it granted and the lock released.  A waiter re-runs the grant every BLKC_AGE_MS: nothing else does
 * while the running calls are stuck. */
static void
blkc_wait_grant(struct blkc_ticket *t)
{
    blkc_unlock_grant();
    while (__atomic_load_n(&t->granted, __ATOMIC_ACQUIRE) == 0) {
        (void)lkl_host_wait_ms_teardown(&t->granted, 0, BLKC_AGE_MS);
        if (__atomic_load_n(&t->granted, __ATOMIC_ACQUIRE) == 0) {
            lkl_host_hlock_lock(gate.lock);
            blkc_unlock_grant();
        }
    }
}

static void
blkc_ticket_init(struct blkc_ticket *t, struct file_part *part, u32 *running)
{
    dev_memset(t, 0, sizeof(*t));
    t->part = part;
    t->running = running;
}

/* Wait until `blocks` 64 KiB blocks of `p` (NULL: an unknown file) starting at part-file byte `off` may be read.  `urgent`: the guest waits for this very read.  The
 * blocks Sony reads ahead are charged once per sequential stream of the part. */
static void
blkc_read_begin(struct blkc_ticket *t, struct file_part *p, u32 *running, u64 off, u32 blocks, int urgent)
{
    blkc_ticket_init(t, p, running);
    t->urgent = (u8)urgent;
    t->block = off / DEV_BLK_BFS_BLOCK_BYTES;
    t->win = blkc_window(off);
    lkl_host_hlock_lock(gate.lock);
    t->cost = blocks;
    if (p != NULL && gate.bfs) {
        const int seq = off == p->ra_next;

        if ((seq || blocks > 1) && !(seq && p->ra_on))
            t->cost += BLKC_AHEAD_BLOCKS;
        p->ra_on = (u8)(seq || blocks > 1);
        p->ra_next = (off / DEV_BLK_BFS_BLOCK_BYTES + blocks) * DEV_BLK_BFS_BLOCK_BYTES;
    }
    if (t->cost > BLKC_READ_BLOCKS)
        t->cost = BLKC_READ_BLOCKS;
    t->t0 = lkl_mw_now();
    blkc_queue(&gate.rq, t);
    blkc_wait_grant(t);
}

/* A write call loads the block map of what it writes, too: it takes the map slot when Sony does not hold the map. */
static void
blkc_map_begin(struct blkc_ticket *t, struct file_part *p, u64 off)
{
    blkc_ticket_init(t, p, NULL);
    t->map = 1;
    t->win = blkc_window(off);
    lkl_host_hlock_lock(gate.lock);
    t->t0 = lkl_mw_now();
    blkc_queue(&gate.rq, t);
    blkc_wait_grant(t);
}

static void
blkc_write_init(struct blkc_ticket *t, int cls, int urgent, u32 blocks)
{
    blkc_ticket_init(t, NULL, NULL);
    t->write = 1;
    t->cls = (u8)cls;
    t->urgent = (u8)urgent;
    t->cost = blocks;
}

static void
blkc_write_begin(struct blkc_ticket *t, int cls, int urgent, u32 blocks)
{
    blkc_write_init(t, cls, urgent, blocks);
    lkl_host_hlock_lock(gate.lock);
    t->t0 = lkl_mw_now();
    blkc_queue(&gate.wq, t);
    blkc_wait_grant(t);
}

/* A write token without waiting: only when no one of the class waits and it fits now. */
static int
blkc_write_try(struct blkc_ticket *t, int cls, int urgent, u32 blocks)
{
    u32 *wake[1];
    struct blkc_ticket *q;

    blkc_write_init(t, cls, urgent, blocks);
    lkl_host_hlock_lock(gate.lock);
    for (q = gate.wq; q != NULL && q->cls != t->cls; q = q->next)
        ;
    if (q != NULL) {
        lkl_host_hlock_unlock(gate.lock);
        return 0;
    }
    t->t0 = lkl_mw_now();
    blkc_queue(&gate.wq, t);
    (void)blkc_grant(wake, 1);              /* no one else of the class waits: this grants us or nothing */
    if (t->granted == 0) {
        struct blkc_ticket **pp = &gate.wq;

        while (*pp != t)
            pp = &(*pp)->next;
        *pp = t->next;
        lkl_host_hlock_unlock(gate.lock);
        return 0;
    }
    lkl_host_hlock_unlock(gate.lock);
    return 1;
}

/* The granted write token starts a host call of `blocks` blocks: the age clock starts over.  `last`: no further call follows on it, so it can shrink to this one. */
static void
blkc_write_call(struct blkc_ticket *t, u32 blocks, int last)
{
    lkl_host_hlock_lock(gate.lock);
    if (t->aged) {
        t->aged = 0;
        gate.slow--;
    } else {
        blkc_uncharge(t);
    }
    if (last && blocks < t->cost)
        t->cost = blocks;
    blkc_charge(t);
    t->t0 = lkl_mw_now();
    blkc_unlock_grant();
}

static void
blkc_end(struct blkc_ticket *t)
{
    struct blkc_ticket **pp;

    if (!t->granted)
        return;
    lkl_host_hlock_lock(gate.lock);
    for (pp = &gate.run; *pp != t; pp = &(*pp)->next)
        ;
    *pp = t->next;
    if (t->aged)
        gate.slow--;
    else
        blkc_uncharge(t);
    if (t->part != NULL && !t->write) {
        if (t->miss)
            t->part->loading = 0;
        blkc_map_loaded(t->part, t->win);
    }
    t->granted = 0;
    blkc_unlock_grant();
}

/* A write or an fsync of the file starts (+1) or ended (-1): reads of it wait at the gate, not in Sony's file lock. */
static void
blkc_part_busy(struct file_part *p, int d)
{
    lkl_host_hlock_lock(gate.lock);
    p->wbusy += (u32)d;
    if (d < 0 && p->wbusy == 0)
        blkc_unlock_grant();
    else
        lkl_host_hlock_unlock(gate.lock);
}

/* An urgent read waits for the block being read: that read becomes as urgent, in the place its age gives it among those. */
static void
blkc_boost(const struct file_part *p, u64 block, int urgent)
{
    struct blkc_ticket **pp, *t;

    lkl_host_hlock_lock(gate.lock);
    for (pp = &gate.rq; (t = *pp) != NULL; pp = &t->next)
        if (t->part == p && t->block == block && t->urgent < urgent && !t->map) {
            *pp = t->next;
            t->urgent = (u8)urgent;
            for (pp = &gate.rq; *pp != NULL && ((*pp)->urgent > urgent || ((*pp)->urgent == urgent && (*pp)->t0 <= t->t0)); pp = &(*pp)->next)
                ;
            t->next = *pp;
            *pp = t;
            break;
        }
    blkc_unlock_grant();
}

static int
blkc_gate_get(void)
{
    if (gate.users == 0) {
        void *lock = lkl_host_hlock_alloc();

        if (lock == NULL)
            return -1;
        gate.blocks = gate.wblocks[0] = gate.wblocks[1] = gate.maps = gate.slow = gate.ext_running = 0;
        gate.rq = gate.wq = gate.run = NULL;
        gate.bfs = dev_ki->bfs_fbc_sync != NULL;
#if LKL_CORE_TEST
        gate.bfs |= lkl_core_user_option("blk_bfs", 0) != 0;    /* the disk model has them too */
#endif
        __atomic_store_n(&gate.lock, lock, __ATOMIC_SEQ_CST);
    }
    gate.users++;
    return 0;
}

static void
blkc_gate_put(void)
{
    void *lock;
    u32 seen;

    if (--gate.users != 0)
        return;
    lock = gate.lock;
    __atomic_store_n(&gate.lock, NULL, __ATOMIC_SEQ_CST);
    while ((seen = __atomic_load_n(&gate.ext, __ATOMIC_SEQ_CST)) != 0)
        (void)lkl_host_wait_ms_teardown(&gate.ext, seen, BLKC_AGE_MS);
    lkl_host_hlock_free(lock);
}

/* ---- the gate for other host file I/O (lkl_blk_gate.h) ------------------------------------------------------------------------------------------------------ */

struct blkc_ext {
    struct blkc_ticket data, map;
    u32 on;
};
_Static_assert(sizeof(struct blkc_ext) <= sizeof(struct lkl_blk_gate_io), "lkl_blk_gate_io too small");

static void
blkc_ext_release(void)
{
    if (__atomic_sub_fetch(&gate.ext, 1, __ATOMIC_SEQ_CST) == 0 && __atomic_load_n(&gate.lock, __ATOMIC_SEQ_CST) == NULL)
        lkl_host_wake(&gate.ext);
}

void
lkl_blk_gate_io_begin(struct lkl_blk_gate_io *io, unsigned long long off, unsigned long len, int write)
{
    struct blkc_ext *x = (struct blkc_ext *)(void *)io;
    const u32 blocks = len == 0 ? 1 : (u32)((off + len - 1) / DEV_BLK_BFS_BLOCK_BYTES - off / DEV_BLK_BFS_BLOCK_BYTES + 1);

    dev_memset(x, 0, sizeof(*x));
    (void)__atomic_add_fetch(&gate.ext, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gate.lock, __ATOMIC_SEQ_CST) == NULL) {
        blkc_ext_release();
        return;
    }
    x->on = 1;
    if (write) {
        blkc_write_begin(&x->data, 0, 1, blocks < BLKC_WRITE_CALL_BLOCKS ? blocks : BLKC_WRITE_CALL_BLOCKS);
        blkc_map_begin(&x->map, NULL, off);
    } else {
        blkc_read_begin(&x->data, NULL, &gate.ext_running, off, blocks, 1);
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
