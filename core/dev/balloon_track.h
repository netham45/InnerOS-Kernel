/*
 * balloon_track.h - ownership of the virtio-balloon's pages (docs/PS5_GPU_BALLOON.md).  Header only, no libc, no lock: the caller serialises every call
 * (ps5_ram.c under its spin lock; the test owner of dev_balloon.c under its device mutex).
 *
 * The guest inflates 4 KiB pages.  A GPU loan is a 16 KiB group (four aligned 4 KiB frames, the SDK's direct-memory page), so the tracker keeps one record per group:
 *   inflated  one bit for each 4 KiB frame of the group the guest's balloon holds
 *   ready     all four bits set and the owner can lend the group: it is in the READY queue, oldest first
 *   lent      the group is on loan (the LOAN list); its four pages cannot be deflated until the matching PUT
 *   pos       the balloon's depth (4 KiB pages) when the group became complete
 *
 * Why `pos` and READY order.  Linux deflates the most recently inflated pages first (balloon_page_enqueue list_add at the head, balloon_page_list_dequeue from
 * the head).  The host cannot choose which pages a deflate names, and a deflate that names a lent page cannot complete until the loan is returned, which
 * blocks the driver's single balloon work item (it also inflates).  The READY queue therefore lends the OLDEST complete groups, and bt_floor() is the smallest
 * balloon size a shrink may be asked for without the guest reaching a lent page: the deepest lent group plus one driver batch of slack.
 */
#ifndef LKL_BALLOON_TRACK_H
#define LKL_BALLOON_TRACK_H

typedef unsigned long long bt_u64;
typedef unsigned int bt_u32;
typedef unsigned char bt_u8;

#define BT_GROUP_PAGES 4u
#define BT_BATCH_PAGES 256u         /* the stock driver inflates / deflates at most this many pages per queue buffer */
#define BT_BATCH_RUNS  512u         /* with F_RUNS (kernel/drivers/virtio/virtio_balloon.c): one 2 MiB block per request */
#define BT_E_BUSY   16
#define BT_E_EXIST  17
#define BT_E_INVAL  22
#define BT_E_NOTSUP 95

struct bt_group {
    bt_u32 epoch;
    bt_u8 inflated;
    bt_u8 lent;
    bt_u8 ready;
    bt_u8 pinned;                   /* an exported blob maps this lent group (a core registration): no PUT until it is released */
    bt_u32 next, prev;              /* READY queue while ready, LOAN list while lent (indices + 1; 0 = end) */
    bt_u32 pos;
};

struct bt {
    struct bt_group *g;             /* NULL: no authenticated backing, every operation but bt_floor is NOTSUP */
    bt_u64 groups;
    bt_u32 epoch;                   /* never recycled within this core */
    bt_u32 lent;
    bt_u32 loan_head;
    bt_u32 ready_head, ready_tail, ready_count;
    bt_u32 inflated_pages;          /* 4 KiB pages the guest's balloon holds (whole and partial groups) */
    bt_u32 lent_hi;                 /* deepest `pos` of any lent group, 0 when nothing is lent */
    bt_u32 draining;
};

static inline void bt_group_clear(struct bt_group *g)
{
    g->epoch = 0;
    g->inflated = g->lent = g->ready = g->pinned = 0;
    g->next = g->prev = 0;
    g->pos = 0;
}

/* Start on a fresh array (the caller cleared it with bt_group_clear).  The epoch counter survives. */
static inline void bt_start(struct bt *t, struct bt_group *g, bt_u64 groups)
{
    t->g = g;
    t->groups = g != 0 ? groups : 0;
    t->lent = t->loan_head = t->ready_head = t->ready_tail = t->ready_count = 0;
    t->inflated_pages = t->lent_hi = 0;
    t->draining = 0;
}

static inline void bt_stop(struct bt *t)
{
    t->g = 0;
    t->groups = 0;
    t->lent = t->loan_head = t->ready_head = t->ready_tail = t->ready_count = 0;
    t->inflated_pages = t->lent_hi = 0;
    t->draining = 1;
}

static inline int bt_page_check(const struct bt *t, bt_u64 frame, int inflate)
{
    const struct bt_group *g;
    bt_u8 mask;

    if (inflate != 0 && inflate != 1)
        return BT_E_INVAL;
    if (t->g == 0)
        return BT_E_NOTSUP;
    if (frame >= t->groups * BT_GROUP_PAGES)
        return BT_E_INVAL;
    g = &t->g[frame / BT_GROUP_PAGES];
    mask = (bt_u8)(1u << (frame & 3));
    if (inflate)
        return (g->inflated & mask) ? BT_E_EXIST : 0;
    if (!(g->inflated & mask))
        return BT_E_INVAL;
    return g->lent ? BT_E_BUSY : 0;
}

static inline void bt_ready_unlink(struct bt *t, bt_u64 at)
{
    struct bt_group *g = &t->g[at];

    if (g->prev != 0)
        t->g[g->prev - 1].next = g->next;
    else
        t->ready_head = g->next;
    if (g->next != 0)
        t->g[g->next - 1].prev = g->prev;
    else
        t->ready_tail = g->prev;
    g->next = g->prev = 0;
    g->ready = 0;
    t->ready_count--;
}

static inline void bt_ready_push_tail(struct bt *t, bt_u64 at)
{
    struct bt_group *g = &t->g[at];

    g->next = 0;
    g->prev = t->ready_tail;
    if (t->ready_tail != 0)
        t->g[t->ready_tail - 1].next = (bt_u32)at + 1;
    else
        t->ready_head = (bt_u32)at + 1;
    t->ready_tail = (bt_u32)at + 1;
    g->ready = 1;
    t->ready_count++;
}

static inline void bt_ready_push_head(struct bt *t, bt_u64 at)
{
    struct bt_group *g = &t->g[at];

    g->prev = 0;
    g->next = t->ready_head;
    if (t->ready_head != 0)
        t->g[t->ready_head - 1].prev = (bt_u32)at + 1;
    else
        t->ready_tail = (bt_u32)at + 1;
    t->ready_head = (bt_u32)at + 1;
    g->ready = 1;
    t->ready_count++;
}

/* Record one page.  `lendable`: when this page completes its group, the owner can lend it (the group is a whole SDK page).  Returns 0 or an errno value. */
static inline int bt_page(struct bt *t, bt_u64 frame, int inflate, int lendable)
{
    int e = bt_page_check(t, frame, inflate);
    struct bt_group *g;
    bt_u8 bit;

    if (e != 0)
        return e;
    g = &t->g[frame / BT_GROUP_PAGES];
    bit = (bt_u8)(1u << (frame & 3));
    if (inflate) {
        g->inflated |= bit;
        t->inflated_pages++;
        if (g->inflated == 15) {
            g->pos = t->inflated_pages;
            if (lendable && !g->ready)
                bt_ready_push_tail(t, frame / BT_GROUP_PAGES);
        }
    } else {
        if (g->ready)
            bt_ready_unlink(t, frame / BT_GROUP_PAGES);
        g->inflated &= (bt_u8)~bit;
        t->inflated_pages--;
    }
    return 0;
}

static inline int bt_epoch_left(const struct bt *t)
{
    return t->epoch != 0xffffffffu;
}

/* The oldest ready group, or `request` (a group index) when that one is ready.  Not taken until bt_lend(). */
static inline int bt_pick(const struct bt *t, bt_u64 request, bt_u64 *group)
{
    if (t->g == 0)
        return BT_E_NOTSUP;
    if (t->draining || !bt_epoch_left(t))
        return BT_E_BUSY;
    if (request != ~(bt_u64)0) {
        if (request >= t->groups || !t->g[request].ready)
            return BT_E_BUSY;
        *group = request;
        return 0;
    }
    if (t->ready_head == 0)
        return BT_E_BUSY;
    *group = t->ready_head - 1u;
    return 0;
}

static inline bt_u32 bt_lend(struct bt *t, bt_u64 at)
{
    struct bt_group *g = &t->g[at];

    bt_ready_unlink(t, at);
    g->lent = 1;
    g->epoch = ++t->epoch;
    g->prev = 0;
    g->next = t->loan_head;
    if (t->loan_head != 0)
        t->g[t->loan_head - 1].prev = (bt_u32)at + 1;
    t->loan_head = (bt_u32)at + 1;
    t->lent++;
    if (g->pos > t->lent_hi)
        t->lent_hi = g->pos;
    return g->epoch;
}

/* Return a loan.  The group is complete and lendable again: oldest side of the queue.  Returns 0 or BT_E_INVAL (not lent, or a stale epoch). */
static inline int bt_put(struct bt *t, bt_u64 at, bt_u64 epoch)
{
    struct bt_group *g;

    if (t->g == 0 || at >= t->groups || epoch == 0 || epoch > 0xffffffffu)
        return BT_E_INVAL;
    g = &t->g[at];
    if (!g->lent || g->epoch != epoch)
        return BT_E_INVAL;
    if (g->pinned)
        return BT_E_BUSY;
    if (g->prev != 0)
        t->g[g->prev - 1].next = g->next;
    else
        t->loan_head = g->next;
    if (g->next != 0)
        t->g[g->next - 1].prev = g->prev;
    g->next = g->prev = 0;
    g->lent = 0;
    t->lent--;
    if (g->pos == t->lent_hi) {
        bt_u32 i = t->loan_head, hi = 0;

        while (i != 0) {
            if (t->g[i - 1].pos > hi)
                hi = t->g[i - 1].pos;
            i = t->g[i - 1].next;
        }
        t->lent_hi = hi;
    }
    bt_ready_push_head(t, at);
    return 0;
}

/* ---- runs: consecutive groups lent as one unit ------------------------------------------------------------------------------------------------------------------
 * A buffer the renderer exports to the guest (a Venus blob) needs ONE direct-memory range: guest RAM is one donation, so groups that are consecutive in guest RAM
 * (and in the SDK's offsets, which `ok` judges) are a contiguous range of direct memory.  The guest driver inflates 2 MiB blocks (virtio_balloon.c overlay), whose
 * groups complete in order, so the READY queue holds long runs.  A run is lent under ONE epoch and returned as one; a registered export pins it. */
typedef int (*bt_run_ok)(void *ctx, bt_u64 first, bt_u32 k);

static inline bt_u32 bt_ready_stretch(const struct bt *t, bt_u64 at, bt_u32 cap)
{
    bt_u32 n = 0;

    while (n < cap && at + n < t->groups && t->g[at + n].ready)
        n++;
    return n;
}

/* The first stretch of >= k consecutive ready groups that `ok` accepts (NULL: any).  Not taken until bt_lend_run(). */
static inline int bt_find_run(const struct bt *t, bt_u32 k, bt_run_ok ok, void *ctx, bt_u64 *first)
{
    bt_u32 i = t->ready_head, scanned = 0;

    if (t->g == 0)
        return BT_E_NOTSUP;
    if (t->draining || !bt_epoch_left(t) || k == 0)
        return BT_E_BUSY;
    for (; i != 0 && scanned < (1u << 20); i = t->g[i - 1].next, scanned++) {
        const bt_u64 at = i - 1u;

        if (at != 0 && t->g[at - 1].ready)
            continue;                                /* inside a stretch: judged from its start */
        if (bt_ready_stretch(t, at, k) < k)
            continue;
        if (ok != 0 && !ok(ctx, at, k))
            continue;
        *first = at;
        return 0;
    }
    return BT_E_BUSY;
}

/* The longest stretch of consecutive ready groups, and the ready groups in all. */
static inline void bt_runs(const struct bt *t, bt_u32 *longest, bt_u32 *ready)
{
    bt_u32 i = t->ready_head, scanned = 0;

    *longest = 0;
    *ready = t->ready_count;
    for (; t->g != 0 && i != 0 && scanned < (1u << 20); i = t->g[i - 1].next, scanned++) {
        const bt_u64 at = i - 1u;
        bt_u32 n;

        if (at != 0 && t->g[at - 1].ready)
            continue;
        n = bt_ready_stretch(t, at, 0xffffffffu);
        if (n > *longest)
            *longest = n;
    }
}

static inline bt_u32 bt_lend_run(struct bt *t, bt_u64 first, bt_u32 k)
{
    const bt_u32 epoch = ++t->epoch;

    for (bt_u32 j = 0; j < k; j++) {
        struct bt_group *g = &t->g[first + j];
        const bt_u64 at = first + j;

        bt_ready_unlink(t, at);
        g->lent = 1;
        g->epoch = epoch;
        g->prev = 0;
        g->next = t->loan_head;
        if (t->loan_head != 0)
            t->g[t->loan_head - 1].prev = (bt_u32)at + 1;
        t->loan_head = (bt_u32)at + 1;
        t->lent++;
        if (g->pos > t->lent_hi)
            t->lent_hi = g->pos;
    }
    return epoch;
}

/* Every group of the run is lent under `epoch` and none is pinned, or nothing changes. */
static inline int bt_run_check(const struct bt *t, bt_u64 first, bt_u32 k, bt_u64 epoch)
{
    if (t->g == 0 || k == 0 || first + k > t->groups || epoch == 0 || epoch > 0xffffffffu)
        return BT_E_INVAL;
    for (bt_u32 j = 0; j < k; j++)
        if (!t->g[first + j].lent || t->g[first + j].epoch != epoch)
            return BT_E_INVAL;
    return 0;
}

static inline int bt_put_run(struct bt *t, bt_u64 first, bt_u32 k, bt_u64 epoch)
{
    int e = bt_run_check(t, first, k, epoch);

    if (e != 0)
        return e;
    for (bt_u32 j = 0; j < k; j++)
        if (t->g[first + j].pinned)
            return BT_E_BUSY;
    for (bt_u32 j = k; j-- > 0;) {                   /* last first: the run goes back to the head in order */
        struct bt_group *g = &t->g[first + j];
        const bt_u64 at = first + j;

        if (g->prev != 0)
            t->g[g->prev - 1].next = g->next;
        else
            t->loan_head = g->next;
        if (g->next != 0)
            t->g[g->next - 1].prev = g->prev;
        g->next = g->prev = 0;
        g->lent = 0;
        t->lent--;
        bt_ready_push_head(t, at);
    }
    t->lent_hi = 0;
    for (bt_u32 i = t->loan_head; i != 0; i = t->g[i - 1].next)
        if (t->g[i - 1].pos > t->lent_hi)
            t->lent_hi = t->g[i - 1].pos;
    return 0;
}

/* A registered export maps these lent groups: pin (no PUT) / unpin.  Pins nest by group, one level (a range is exported once). */
static inline int bt_pin_range(struct bt *t, bt_u64 first, bt_u32 k)
{
    if (t->g == 0 || k == 0 || first + k > t->groups)
        return BT_E_INVAL;
    for (bt_u32 j = 0; j < k; j++)
        if (!t->g[first + j].lent || t->g[first + j].pinned)
            return BT_E_BUSY;
    for (bt_u32 j = 0; j < k; j++)
        t->g[first + j].pinned = 1;
    return 0;
}

static inline void bt_unpin_range(struct bt *t, bt_u64 first, bt_u32 k)
{
    if (t->g == 0 || first + k > t->groups)
        return;
    for (bt_u32 j = 0; j < k; j++)
        t->g[first + j].pinned = 0;
}

static inline bt_u64 bt_reclaim_off(const struct bt *t)
{
    return t->loan_head == 0 ? ~(bt_u64)0 : ((bt_u64)t->loan_head - 1) * (BT_GROUP_PAGES * 4096ull);
}

/* The smallest balloon size (4 KiB pages) a shrink can ask the guest for without it popping a lent page. */
static inline bt_u64 bt_floor(const struct bt *t, bt_u32 batch)
{
    bt_u64 f;

    if (t->lent == 0)
        return 0;
    f = (bt_u64)t->lent_hi + batch;
    return f < t->inflated_pages ? f : t->inflated_pages;
}

#endif
