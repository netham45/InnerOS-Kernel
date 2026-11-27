/*
 * dev_balloon.c - virtio-balloon (virtio device id 5, virtio-mmio) + LKL_CTL_BALLOON: GPU memory borrowed from guest RAM (docs/PS5_GPU_BALLOON.md).
 *
 * The guest's STOCK driver inflates (hands 4 KiB pages to the host: the pages are the host's, the guest never touches them) and deflates (asks for them back).  This device records every
 * inflated page in a per-2 MiB-window table; a window whose 512 pages are all inflated can be LENT to the controller (GET), who maps it as direct memory and gives it back with PUT.
 *
 *   GUEST     0..511 pages of the window inflated (dust when > 0): never lent.
 *   BALLOONED all 512 inflated, held by the core, idle.
 *   LENT      handed to the controller by GET (all 512 bits stay set: the guest still believes the pages are in its balloon).
 *   REVOKING  a deflate buffer names a page of a LENT window.
 *
 * OWNERSHIP RULES (each has a mutant in tests/core_balloon_host.py):
 *   1. a LENT window is never returned by GET again, and has all 512 bits set;
 *   2. a deflate buffer is completed (the guest frees its pages only afterwards) only when none of its pages lies in a LENT / REVOKING window: PUT is the release;
 *   3. nothing lent is cleared, freed or handed back except through 2;
 *   4. dust and unlendable windows are never lent; PUT of a window that is not lent is EINVAL with no side effect.
 * Locking: one hlock (no sleeping inside), completions and interrupts are issued after it is dropped.  Nothing here spins; GET sleeps on a host word (lkl_host_wait_ms).
 * No thread: the policy (statistics refresh, pressure, relaxing the target) runs from QUERY / PUT, which the controller calls from its own timer.
 */
#include "dev_internal.h"
#include "lkl_ft.h"
#include "lkl_target.h"
#if LKL_CORE_TEST
#include "lkl_core_test_abi.h"
#endif

int lkl_is_running(void);

#define BL_PAGE            4096u
#define BL_WIN_PAGES       512u
#define BL_WIN_BYTES       (2ull << 20)
#define BL_PFN_MAX         256u                 /* VIRTIO_BALLOON_ARRAY_PFNS_MAX */
#define BL_QUEUE_NUM       128u
#define BL_Q_INFLATE       0
#define BL_Q_DEFLATE       1
#define BL_Q_STATS         2
#define BL_F_MUST_TELL_HOST 0
#define BL_F_STATS_VQ      1
#define BL_ST_MEMFREE      4
#define BL_ST_MEMTOT       5
#define BL_ST_AVAIL        6
#define BL_STATUS_DRIVER_OK 4u
#define BL_CFG_LEN         16
#define BL_NONE            0xffffffffu          /* a page that is not (any more) in a list */

enum { W_GUEST = 0, W_BALLOONED = 1, W_LENT = 2, W_REVOKING = 3 };
#define BL_WF_UNLENDABLE   0x1u                 /* full window whose frames are not physically consecutive (contig mode) */
#define BL_WF_ORPHAN       0x2u                 /* lent when the device was reset: the guest no longer counts it; PUT frees it to the guest */

struct bl_win {
    u64 mask[BL_WIN_PAGES / 64];
    u16 count;
    u8 state;
    u8 flags;
    u16 pin;                                    /* DMEMPOOL exports that map this lent window (the core's pool resolves guest pages through it): PUT is refused (EBUSY) while pinned */
    u64 first, last;                            /* the inflation clock of the window's oldest / newest page still counted (the guest's LIFO deflate takes the highest clocks first) */
};

struct bl_pend {                                /* a deflate buffer waiting for lent windows to be released */
    struct dev_vreq *req;
    u32 n, wait;
    u64 t0_ms;
    u32 pfn[BL_PFN_MAX];                        /* only the pages of lent windows (0xffffffff = released) */
};

struct bl_cfg_s {
    u32 enable, contig, idle_ms, dust_pct, stats_age_ms, epoch;
    u64 floor, reserve;
};
static struct bl_cfg_s bl_cfg = { 0, 0, 2000, 25, 2000, 1, 2ull << 30, 64ull << 20 };

struct bl_dev {
    struct dev_vdev dev;                        /* first member */
    u8 config[BL_CFG_LEN] __attribute__((aligned(8)));
    void *lock;
    u32 evword;                                 /* bumped by every state change a GET waits for */
    int stopping;
    u64 base_pfn, ram_pages, skew;              /* guest RAM in guest PFNs; skew = base_pfn % 512 (windows are aligned in guest physical space) */
    u32 nwin;
    struct bl_win *win;
    u32 *scratch;                               /* nwin entries: sort buffer under the lock */
    u64 inflated;                               /* pages whose bit is set */
    u64 target;                                 /* pages the core asked the guest to hold (config num_pages) */
    u64 clock;                                  /* one tick per inflated page: the order of the guest's balloon list */
    u64 last_active_ms;
    struct dev_vreq *stats_req;                 /* the held statistics buffer */
    u64 st_free, st_total, st_avail, st_infl, st_ts_ms;
    int st_have, st_have_avail, st_want;
    u64 stat[LKL_BALLOON_ST_COUNT];
    struct bl_pend pend[BL_QUEUE_NUM];
    u8 pend_used[BL_QUEUE_NUM];
    u32 npend;
};

static struct bl_dev *bl_dev;
static u32 bl_users;                            /* ctl callers inside the device: fini waits for zero */
static int bl_closing;

static u64
bl_now_ms(void)
{
    struct { lkl_s64 sec, nsec; } ts;

    DK(nanouptime)(&ts);
    return (u64)ts.sec * 1000u + (u64)ts.nsec / 1000000u;
}

static struct bl_dev *
bl_acquire(void)
{
    struct bl_dev *d;

    __atomic_add_fetch(&bl_users, 1, __ATOMIC_SEQ_CST);
    d = __atomic_load_n(&bl_dev, __ATOMIC_SEQ_CST);
    if (d == NULL || __atomic_load_n(&bl_closing, __ATOMIC_SEQ_CST)) {
        __atomic_sub_fetch(&bl_users, 1, __ATOMIC_SEQ_CST);
        return NULL;
    }
    return d;
}

static void
bl_done(void)
{
    __atomic_sub_fetch(&bl_users, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&bl_users);
}

/* ---- geometry ------------------------------------------------------------------------------------------------------------------------------------------ */

/* The guest's RAM exists once the kernel started (shmem_init): learn it on first use. */
static int
bl_geom(struct bl_dev *d)
{
    unsigned long base, size;

    if (d->ram_pages != 0)
        return 1;
    base = lkl_host_ram_base();
    size = lkl_host_ram_size();
    if (base == 0 || size < BL_PAGE)
        return 0;
    d->base_pfn = (u64)base / BL_PAGE;
    d->ram_pages = (u64)size / BL_PAGE;
    d->skew = d->base_pfn % BL_WIN_PAGES;
    return d->ram_pages != 0;
}

/* A page of guest RAM is named by its INDEX (page number - the RAM's first page).  The driver's PFN is 32 bits wide (virtio-balloon: __virtio32 in 4 KiB units), but a guest physical address here is
 * a host address (LKL maps its RAM at host KVA): the PFN arrives with its top bits cut off.  They are the RAM's own: the page is the one in [base, base + ram) whose low 32 PFN bits match (RAM
 * must not span a 2^32-page boundary to be ambiguous; it is then looked up at both sides).  0 = not a page of guest RAM. */
static int
bl_pidx(const struct bl_dev *d, u32 v, u32 *idx)
{
    u64 pfn = (d->base_pfn & ~0xffffffffull) | v;

    if (pfn < d->base_pfn)
        pfn += 1ull << 32;
    if (pfn - d->base_pfn >= d->ram_pages)
        return 0;
    *idx = (u32)(pfn - d->base_pfn);
    return 1;
}
static inline u32 bl_win_of(const struct bl_dev *d, u32 idx) { return (u32)(((u64)idx + d->skew) / BL_WIN_PAGES); }
static inline u32 bl_bit_of(const struct bl_dev *d, u32 idx) { return (u32)(((u64)idx + d->skew) % BL_WIN_PAGES); }
static inline u64 bl_win_off(const struct bl_dev *d, u32 w) { return ((u64)w * BL_WIN_PAGES - d->skew) * BL_PAGE; }   /* guest RAM byte offset of the window (the first window may start below RAM) */

/* The physical address of the window's first byte, 0 when the frame table does not say. */
static u64
bl_win_pa(const struct bl_dev *d, u32 w)
{
    u64 first = (u64)w * BL_WIN_PAGES;
    u64 idx;

    if (first < d->skew)
        return 0;
    idx = first - d->skew;
    if (lkl_ram_frame == NULL || idx >= lkl_ram_nframes)
        return 0;
    return lkl_ram_frame[idx].pa;
}

/* Contiguity of a whole window's frames (contig mode): physical addresses consecutive. */
static int
bl_win_contig(const struct bl_dev *d, u32 w)
{
    u64 first = (u64)w * BL_WIN_PAGES, idx, i;

    if (first < d->skew)
        return 0;
    idx = first - d->skew;
    if (lkl_ram_frame == NULL || idx + BL_WIN_PAGES > lkl_ram_nframes)
        return 0;
    for (i = 1; i < BL_WIN_PAGES; i++)
        if (lkl_ram_frame[idx + i].pa != lkl_ram_frame[idx].pa + i * BL_PAGE)
            return 0;
    return 1;
}

static inline int bl_bit_get(const struct bl_win *x, u32 b) { return (int)((x->mask[b >> 6] >> (b & 63)) & 1u); }
static inline void bl_bit_set(struct bl_win *x, u32 b) { x->mask[b >> 6] |= 1ull << (b & 63); }
static inline void bl_bit_clr(struct bl_win *x, u32 b) { x->mask[b >> 6] &= ~(1ull << (b & 63)); }

/* ---- config space / events -------------------------------------------------------------------------------------------------------------------------------- */

static void
bl_target_store(struct bl_dev *d, u64 pages)
{
    u32 v = pages > 0xffffffffull ? 0xffffffffu : (u32)pages;

    d->target = v;
    __atomic_store_n((u32 *)(void *)d->config, v, __ATOMIC_RELAXED);
}

/* Interrupt + wake after the lock is dropped. */
static void
bl_notify(struct bl_dev *d, int cfg)
{
    __atomic_add_fetch(&d->evword, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&d->evword);
    if (cfg)
        dev_virtio_config_changed(&d->dev);
}

static void
bl_complete(struct dev_vreq **r, u32 n)
{
    u32 i;

    for (i = 0; i < n; i++)
        if (!lkl_host_is_dead())
            dev_virtio_req_complete(r[i], 0);
}

/* ---- scanning ----------------------------------------------------------------------------------------------------------------------------------------------- */

struct bl_scan {
    u32 idle, unlend, lent, revoke;            /* windows */
    u64 dust;                                  /* pages of windows that are not whole + pages of unlendable whole windows */
};

static void
bl_scan(const struct bl_dev *d, struct bl_scan *s)
{
    u32 i;

    dev_memset(s, 0, sizeof(*s));
    for (i = 0; i < d->nwin; i++) {
        const struct bl_win *x = &d->win[i];

        switch (x->state) {
        case W_BALLOONED:
            if (x->flags & BL_WF_UNLENDABLE) {
                s->unlend++;
                s->dust += x->count;
            } else
                s->idle++;
            break;
        case W_LENT:
            s->lent++;
            break;
        case W_REVOKING:
            s->lent++;
            s->revoke++;
            break;
        default:
            s->dust += x->count;
            break;
        }
    }
}

/* shell sort of scratch[0..n) by the clock of the newest page (asc != 0: oldest first) */
static void
bl_sort_seq(struct bl_dev *d, u32 n, int asc)
{
    u32 gap, i, j, t;

    for (gap = n / 2; gap > 0; gap /= 2)
        for (i = gap; i < n; i++) {
            t = d->scratch[i];
            for (j = i; j >= gap; j -= gap) {
                u64 a = d->win[d->scratch[j - gap]].last, b = d->win[t].last;

                if (asc ? a <= b : a >= b)
                    break;
                d->scratch[j] = d->scratch[j - gap];
            }
            d->scratch[j] = t;
        }
}

static void
bl_sort_idx(u32 *v, u32 n)
{
    u32 gap, i, j, t;

    for (gap = n / 2; gap > 0; gap /= 2)
        for (i = gap; i < n; i++) {
            t = v[i];
            for (j = i; j >= gap && v[j - gap] > t; j -= gap)
                v[j] = v[j - gap];
            v[j] = t;
        }
}

/* How many pages the guest can be asked to give up without its LIFO deflate reaching a lent window.  The guest pops its NEWEST pages first, so only the pages inflated after the newest page of any lent
 * window are reachable-safe: windows that lie entirely above that clock (dust included: old dust is NOT the newest, it sits under the lent windows).  A window whose clock range straddles the newest
 * lent page counts as unsafe.  Liveness only: the ownership rules hold whatever the guest names. */
static u64
bl_safe_pages(const struct bl_dev *d, const struct bl_scan *s)
{
    u64 newest = 0, pages = 0;
    u32 i;

    if (s->lent == 0)
        return d->inflated;
    for (i = 0; i < d->nwin; i++)
        if (d->win[i].state >= W_LENT && d->win[i].last > newest)
            newest = d->win[i].last;
    for (i = 0; i < d->nwin; i++)
        if (d->win[i].state < W_LENT && d->win[i].count != 0 && d->win[i].first > newest)
            pages += d->win[i].count;
    return pages;
}

/* ---- statistics / pressure -------------------------------------------------------------------------------------------------------------------------------- */

/* Memory the guest still has to spend, as far as the core can tell: the snapshot's availability minus what the core has asked for since the snapshot. */
static int
bl_avail_eff(const struct bl_dev *d, u64 *out)
{
    u64 avail, held;
    lkl_s64 delta;

    if (!d->st_have)
        return 0;
    avail = d->st_have_avail ? d->st_avail : d->st_free;
    delta = (lkl_s64)d->target - (lkl_s64)d->st_infl;
    held = delta > 0 ? (u64)delta * BL_PAGE : 0;
    *out = avail > held ? avail - held : 0;
    return 1;
}

static int
bl_stats_stale(const struct bl_dev *d, u64 now, u32 max_age)
{
    return !d->st_have || now - d->st_ts_ms > max_age;
}

static struct dev_vreq *
bl_stats_take(struct bl_dev *d)
{
    struct dev_vreq *r = d->stats_req;

    d->stats_req = NULL;
    return r;
}

/* The policy step: refresh the statistics when stale, and relax the target when pressure or idleness allows.  Lock held; returns the stats buffer to complete (or NULL). */
static struct dev_vreq *
bl_tick_locked(struct bl_dev *d, u64 now, int *cfg)
{
    struct bl_scan s;
    struct dev_vreq *st = NULL;
    u64 avail, safe, keep_pages, idle_pages, cand, shrink;
    int pressure = 0;

    if (d->stats_req != NULL && bl_stats_stale(d, now, bl_cfg.stats_age_ms / 2 + 1))
        st = bl_stats_take(d);
    if (bl_avail_eff(d, &avail) && avail < bl_cfg.floor)
        pressure = 1;
    if (d->inflated == 0 || d->target < d->inflated)        /* nothing to give back / a deflate is already in flight */
        return st;
    if (d->target > d->inflated && !pressure)               /* an inflation is in flight: only pressure cancels it */
        return st;
    if (pressure)
        keep_pages = 0;
    else if (now - d->last_active_ms >= bl_cfg.idle_ms)
        keep_pages = bl_cfg.reserve / BL_PAGE;
    else
        return st;
    bl_scan(d, &s);
    idle_pages = (u64)s.idle * BL_WIN_PAGES + s.dust;
    cand = idle_pages > keep_pages ? idle_pages - keep_pages : 0;
    safe = bl_safe_pages(d, &s);
    shrink = cand < safe ? cand : safe;
    if (shrink > d->inflated)
        shrink = d->inflated;
    if ((shrink >= BL_WIN_PAGES || (pressure && shrink > 0)) && d->inflated - shrink < d->target) {
        bl_target_store(d, d->inflated - shrink);
        d->stat[LKL_BALLOON_ST_TARGET_LOWERS]++;
        *cfg = 1;
    }
    return st;
}

/* ---- queues ----------------------------------------------------------------------------------------------------------------------------------------------------- */

static void
bl_win_whole(struct bl_dev *d, u32 w)
{
    struct bl_win *x = &d->win[w];

    x->state = W_BALLOONED;
    x->flags &= ~BL_WF_UNLENDABLE;
    if (bl_cfg.contig && !bl_win_contig(d, w)) {
        x->flags |= BL_WF_UNLENDABLE;
        d->stat[LKL_BALLOON_ST_UNLENDABLE]++;
    }
}

static void
bl_inflate(struct bl_dev *d, struct dev_vreq *req)
{
    u32 i, k;
    int any = 0;

    lkl_host_hlock_lock(d->lock);
    d->stat[LKL_BALLOON_ST_INFLATE_BUFS]++;
    if (bl_geom(d)) {
        for (i = 0; i < req->buf_count && i < DEV_VIRTIO_REQ_MAX_BUFS; i++) {
            const volatile u32 *p = req->buf[i].iov_base;
            u32 n;

            if (req->buf_write[i])
                continue;
            n = (u32)(req->buf[i].iov_len / 4);
            if (n > BL_PFN_MAX)
                n = BL_PFN_MAX;
            for (k = 0; k < n; k++) {
                struct bl_win *x;
                u32 pfn, w, b;

                if (!bl_pidx(d, p[k], &pfn)) {
                    d->stat[LKL_BALLOON_ST_BAD_PFN]++;
                    continue;
                }
                w = bl_win_of(d, pfn);
                b = bl_bit_of(d, pfn);
                x = &d->win[w];
                if (bl_bit_get(x, b)) {
                    d->stat[LKL_BALLOON_ST_BAD_INFLATE]++;
                    continue;
                }
                bl_bit_set(x, b);
                if (x->count == 0)
                    x->first = d->clock + 1;
                x->count++;
                x->last = ++d->clock;
                d->inflated++;
                any = 1;
                if (x->count == BL_WIN_PAGES)
                    bl_win_whole(d, w);
            }
        }
    }
    lkl_host_hlock_unlock(d->lock);
    if (any)
        bl_notify(d, 0);
    bl_complete(&req, 1);
}

/* Clear one page of the table (a deflated page).  Lock held. */
static void
bl_page_clear(struct bl_dev *d, u32 pfn)
{
    struct bl_win *x = &d->win[bl_win_of(d, pfn)];

    if (!bl_bit_get(x, bl_bit_of(d, pfn))) {        /* named by two waiting buffers: cleared once */
        d->stat[LKL_BALLOON_ST_BAD_DEFLATE]++;
        return;
    }
    bl_bit_clr(x, bl_bit_of(d, pfn));
    x->count--;
    if (x->count == 0)
        x->first = x->last = 0;
    d->inflated--;
    if (x->state == W_BALLOONED) {              /* a whole idle window loses a page: dust again */
        x->state = W_GUEST;
        x->flags &= ~BL_WF_UNLENDABLE;
    }
}

static void
bl_deflate(struct bl_dev *d, struct dev_vreq *req)
{
    u32 pfn[BL_PFN_MAX];
    u32 n = 0, nlent = 0, i, k, j, slot = 0;
    struct bl_pend *p = NULL;

    for (i = 0; i < req->buf_count && i < DEV_VIRTIO_REQ_MAX_BUFS; i++) {
        const volatile u32 *src = req->buf[i].iov_base;
        u32 m;

        if (req->buf_write[i])
            continue;
        m = (u32)(req->buf[i].iov_len / 4);
        for (k = 0; k < m && n < BL_PFN_MAX; k++)
            pfn[n++] = src[k];
    }
    lkl_host_hlock_lock(d->lock);
    d->stat[LKL_BALLOON_ST_DEFLATE_BUFS]++;
    if (!bl_geom(d)) {
        lkl_host_hlock_unlock(d->lock);
        bl_complete(&req, 1);
        return;
    }
    /* pass 1 (no mutation): which pages are valid and which lie in a lent window.  A page named twice counts once. */
    for (i = 0; i < n; i++) {
        u32 v;
        struct bl_win *x;

        if (!bl_pidx(d, pfn[i], &v)) {
            d->stat[LKL_BALLOON_ST_BAD_PFN]++;
            pfn[i] = BL_NONE;
            continue;
        }
        pfn[i] = v;                                 /* from here on: the page index */
        x = &d->win[bl_win_of(d, v)];
        if (!bl_bit_get(x, bl_bit_of(d, v))) {
            d->stat[LKL_BALLOON_ST_BAD_DEFLATE]++;
            pfn[i] = BL_NONE;
            continue;
        }
        for (j = 0; j < i; j++)
            if (pfn[j] == pfn[i]) {
                d->stat[LKL_BALLOON_ST_BAD_DEFLATE]++;
                pfn[i] = BL_NONE;
                break;
            }
        if (pfn[i] != BL_NONE && x->state >= W_LENT)
            nlent++;
    }
    if (nlent != 0) {
        for (slot = 0; slot < BL_QUEUE_NUM && d->pend_used[slot]; slot++)
            ;
        if (slot == BL_QUEUE_NUM) {
            /* cannot happen (one slot per descriptor of the queue): fail closed, the buffer is never acknowledged early */
            lkl_host_hlock_unlock(d->lock);
            return;
        }
        p = &d->pend[slot];
        dev_memset(p, 0, sizeof(*p));
        p->req = req;
        p->t0_ms = bl_now_ms();
        d->pend_used[slot] = 1;
        d->npend++;
    }
    for (i = 0; i < n; i++) {
        struct bl_win *x;

        if (pfn[i] == BL_NONE)
            continue;
        x = &d->win[bl_win_of(d, pfn[i])];
        if (x->state >= W_LENT) {
            x->state = W_REVOKING;
            p->pfn[p->n++] = pfn[i];
            p->wait++;
        } else
            bl_page_clear(d, pfn[i]);
    }
    lkl_host_hlock_unlock(d->lock);
    bl_notify(d, 0);
    if (p == NULL)
        bl_complete(&req, 1);
}

static void
bl_stats_buf(struct bl_dev *d, struct dev_vreq *req)
{
    struct dev_vreq *old;
    u64 now = bl_now_ms();
    u32 i;
    u64 f = 0, t = 0, a = 0;
    int have_f = 0, have_a = 0;

    for (i = 0; i < req->buf_count && i < DEV_VIRTIO_REQ_MAX_BUFS; i++) {
        const volatile u8 *p = req->buf[i].iov_base;
        u64 off, len = req->buf[i].iov_len;

        if (req->buf_write[i])
            continue;
        for (off = 0; off + 10 <= len; off += 10) {
            u16 tag = (u16)(p[off] | (p[off + 1] << 8));
            u64 val = 0;
            u32 k;

            for (k = 0; k < 8; k++)
                val |= (u64)p[off + 2 + k] << (8 * k);
            if (tag == BL_ST_MEMFREE) {
                f = val;
                have_f = 1;
            } else if (tag == BL_ST_MEMTOT)
                t = val;
            else if (tag == BL_ST_AVAIL) {
                a = val;
                have_a = 1;
            }
        }
    }
    lkl_host_hlock_lock(d->lock);
    d->stat[LKL_BALLOON_ST_STATS_BUFS]++;
    if (have_f || have_a) {
        d->st_free = f;
        d->st_total = t;
        d->st_avail = a;
        d->st_have = 1;
        d->st_have_avail = have_a;
        d->st_infl = d->inflated;
        d->st_ts_ms = now;
    }
    old = d->stats_req;
    d->stats_req = req;
    lkl_host_hlock_unlock(d->lock);
    bl_notify(d, 0);
    if (old != NULL)
        bl_complete(&old, 1);
}

static int
bl_enqueue(struct dev_vdev *dev, int q, struct dev_vreq *req)
{
    struct bl_dev *d = (struct bl_dev *)dev;

    if (__atomic_load_n(&d->stopping, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    switch (q) {
    case BL_Q_INFLATE:
        bl_inflate(d, req);
        break;
    case BL_Q_DEFLATE:
        bl_deflate(d, req);
        break;
    default:
        bl_stats_buf(d, req);
        break;
    }
    return 0;
}

static int
bl_check_features(struct dev_vdev *dev)
{
    return (dev->driver_features & ~dev->device_features) == 0 ? 0 : -LKL_EINVAL;
}

static void
bl_config_write(struct dev_vdev *dev, int offset, int size)
{
    struct bl_dev *d = (struct bl_dev *)dev;

    (void)offset;
    (void)size;
    (void)d;                                    /* `actual` is read from the config bytes when asked (QUERY) */
}

/* The driver reset the device: its balloon no longer exists.  Pages not lent are the guest's again; lent windows stay lent until PUT (counted: this only happens at guest teardown). */
static void
bl_reset(struct dev_vdev *dev)
{
    struct bl_dev *d = (struct bl_dev *)dev;
    u32 i, s;

    lkl_host_hlock_lock(d->lock);
    for (i = 0; i < d->nwin; i++) {
        struct bl_win *x = &d->win[i];

        if (x->state >= W_LENT) {
            x->flags |= BL_WF_ORPHAN;
            d->stat[LKL_BALLOON_ST_RESET_LENT]++;
            continue;
        }
        dev_memset(x->mask, 0, sizeof(x->mask));
        x->count = 0;
        x->first = x->last = 0;
        x->state = W_GUEST;
        x->flags = 0;
    }
    d->inflated = 0;
    for (i = 0; i < d->nwin; i++)
        d->inflated += d->win[i].count;
    for (s = 0; s < BL_QUEUE_NUM; s++)
        d->pend_used[s] = 0;
    d->npend = 0;
    d->stats_req = NULL;
    d->st_have = 0;
    bl_target_store(d, 0);
    lkl_host_hlock_unlock(d->lock);
    bl_notify(d, 0);
}

static void
bl_shutdown(struct dev_vdev *dev)
{
    struct bl_dev *d = (struct bl_dev *)dev;

    __atomic_store_n(&d->stopping, 1, __ATOMIC_SEQ_CST);
    bl_notify(d, 0);
}

static void
bl_release(struct dev_vdev *dev)
{
    struct bl_dev *d = (struct bl_dev *)dev;

    if (d->lock != NULL)
        lkl_host_hlock_free(d->lock);
    dev_free(d->win);
    dev_free(d->scratch);
    dev_free(d);
}

static const struct dev_vdev_ops bl_vdev_ops = {
    .check_features = bl_check_features,
    .enqueue = bl_enqueue,
    .shutdown = bl_shutdown,
    .config_write = bl_config_write,
    .reset = bl_reset,
};

int
lkl_dev_balloon_add(lkl_u64 ram_bytes)
{
    struct bl_dev *d;
    int err;

    if (dev_ki == NULL || ram_bytes < BL_WIN_BYTES)
        return LKL_EINVAL;
    if (bl_dev != NULL)
        return LKL_EBUSY;
    d = dev_alloc(sizeof(*d));
    if (d == NULL)
        return LKL_ENOMEM;
    d->nwin = (u32)((ram_bytes / BL_PAGE + BL_WIN_PAGES - 1) / BL_WIN_PAGES + 1);   /* +1: the skewed first window of an unaligned RAM base */
    d->win = dev_alloc((unsigned long)d->nwin * sizeof(*d->win));
    d->scratch = dev_alloc((unsigned long)d->nwin * sizeof(*d->scratch));
    d->lock = lkl_host_hlock_alloc();
    if (d->win == NULL || d->scratch == NULL || d->lock == NULL) {
        bl_release(&d->dev);
        return LKL_ENOMEM;
    }
    d->dev.device_id = 5;                       /* VIRTIO_ID_BALLOON */
    d->dev.device_features = (1ull << BL_F_MUST_TELL_HOST) | (1ull << BL_F_STATS_VQ);
    d->dev.config_data = d->config;
    d->dev.config_len = BL_CFG_LEN;
    d->dev.ops = &bl_vdev_ops;
    d->dev.async = 1;
    d->dev.release = bl_release;
    d->last_active_ms = bl_now_ms();
    err = dev_virtio_setup(&d->dev, 3, BL_QUEUE_NUM);
    if (err != 0) {
        bl_release(&d->dev);
        return err;
    }
    bl_cfg.epoch++;
    __atomic_store_n(&bl_closing, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&bl_dev, d, __ATOMIC_SEQ_CST);
    if (LKL_TARGET_DMEM_POOL)
        lkl_target_balloon_bind(lkl_dev_balloon_pin, lkl_dev_balloon_unpin);       /* a pool export over lent windows pins them */
    return 0;
}

void
dev_balloon_fini(void)
{
    struct bl_dev *d = __atomic_load_n(&bl_dev, __ATOMIC_SEQ_CST);

    if (d == NULL)
        return;
    if (LKL_TARGET_DMEM_POOL)
        lkl_target_balloon_bind(NULL, NULL);
    __atomic_store_n(&bl_closing, 1, __ATOMIC_SEQ_CST);
    bl_cfg.epoch++;
    bl_shutdown(&d->dev);
    while (__atomic_load_n(&bl_users, __ATOMIC_SEQ_CST) != 0) {   /* ctl callers inside GET / PUT: woken by the stop above */
        u32 u = __atomic_load_n(&bl_users, __ATOMIC_SEQ_CST);

        if (u == 0)
            break;
        (void)lkl_host_wait_ms_teardown(&bl_users, u, 100);
    }
    __atomic_store_n(&bl_dev, NULL, __ATOMIC_SEQ_CST);
    dev_virtio_cleanup(&d->dev);                /* release frees the container */
}

/* ---- pins: a DMEMPOOL export over lent windows (core/target/ps5/ps5_ram.c) ---------------------------------------------------------------------------------------------------------- */

static int
bl_range_windows(const struct bl_dev *d, u64 off, u64 len, u32 *w0, u32 *n)
{
    if (len == 0 || (off % BL_PAGE) != 0 || (len % BL_PAGE) != 0 || off + len < off || d->ram_pages == 0 || off + len > d->ram_pages * BL_PAGE)
        return 0;
    *w0 = (u32)((off / BL_PAGE + d->skew) / BL_WIN_PAGES);
    *n = (u32)(((off + len - 1) / BL_PAGE + d->skew) / BL_WIN_PAGES - *w0 + 1);
    return 1;
}

/* Pin every window that covers [off, off+len): all of them must be LENT (not revoking, not orphaned).  0, or ENOENT (not lent) / EINVAL (not in RAM) with nothing changed.  Called by the target's pool export
 * (never with a spin lock held). */
int
lkl_dev_balloon_pin(lkl_u64 off, lkl_u64 len)
{
    struct bl_dev *d = bl_acquire();
    u32 w, n, i;
    int e = 0;

    if (d == NULL)
        return LKL_ENXIO;
    lkl_host_hlock_lock(d->lock);
    if (!bl_range_windows(d, off, len, &w, &n))
        e = LKL_EINVAL;
    for (i = 0; e == 0 && i < n; i++)
        if (d->win[w + i].state != W_LENT || (d->win[w + i].flags & BL_WF_ORPHAN) || d->win[w + i].pin == 0xffffu)
            e = LKL_ENOENT;
    for (i = 0; e == 0 && i < n; i++)
        d->win[w + i].pin++;
    lkl_host_hlock_unlock(d->lock);
    bl_done();
    return e;
}

void
lkl_dev_balloon_unpin(lkl_u64 off, lkl_u64 len)
{
    struct bl_dev *d = bl_acquire();
    u32 w, n, i;

    if (d == NULL)
        return;
    lkl_host_hlock_lock(d->lock);
    if (bl_range_windows(d, off, len, &w, &n))
        for (i = 0; i < n; i++)
            if (d->win[w + i].pin != 0)
                d->win[w + i].pin--;
    lkl_host_hlock_unlock(d->lock);
    bl_done();
}

/* ---- ctl ------------------------------------------------------------------------------------------------------------------------------------------------------- */

static u32
bl_runs(const struct bl_dev *d, u32 *idx, u32 n, struct lkl_balloon_run *out, u32 max)
{
    u32 i, r = 0;

    for (i = 0; i < n; i++) {
        if (r != 0 && idx[i] == idx[i - 1] + 1 && out[r - 1].off + out[r - 1].len == bl_win_off(d, idx[i]) &&
            (out[r - 1].pa == 0 || bl_win_pa(d, idx[i]) == 0 || out[r - 1].pa + out[r - 1].len == bl_win_pa(d, idx[i]))) {   /* a run is physically consecutive when the frames are known */
            out[r - 1].len += BL_WIN_BYTES;
            continue;
        }
        if (r == max)
            break;
        out[r].off = bl_win_off(d, idx[i]);
        out[r].len = BL_WIN_BYTES;
        out[r].pa = bl_win_pa(d, idx[i]);
        r++;
    }
    return r;
}

static void
bl_fill(struct bl_dev *d, struct lkl_ctl_balloon_args *a, u64 now)
{
    struct bl_scan s;
    u64 avail;
    u32 i, n, k;

    bl_scan(d, &s);
    a->state = LKL_BALLOON_S_DEVICE;
    if (d->dev.status & BL_STATUS_DRIVER_OK)
        a->state |= LKL_BALLOON_S_READY;
    if (d->st_have)
        a->state |= LKL_BALLOON_S_STATS;
    a->stats_age_ms = d->st_have ? (u32)(now - d->st_ts_ms) : 0xffffffffu;
    a->ram_bytes = d->ram_pages * BL_PAGE;
    a->balloon_bytes = d->inflated * BL_PAGE;
    a->idle_bytes = (u64)(s.idle + s.unlend) * BL_WIN_BYTES;
    a->lent_bytes = (u64)s.lent * BL_WIN_BYTES;
    a->dust_bytes = s.dust * BL_PAGE;
    a->target_bytes = d->target * BL_PAGE;
    {
        u32 actual;

        dev_cfg_read(&actual, d->config + 4, 4);          /* the guest writes it through the transport, bytewise */
        a->actual_bytes = (u64)actual * BL_PAGE;
    }
    a->guest_total_bytes = d->st_have ? d->st_total : 0;
    a->guest_free_bytes = d->st_have ? d->st_free : 0;
    a->guest_avail_bytes = d->st_have ? (d->st_have_avail ? d->st_avail : d->st_free) : 0;
    a->reclaim_bytes = 0;
    if (bl_avail_eff(d, &avail) && avail < bl_cfg.floor) {
        a->state |= LKL_BALLOON_S_PRESSURE;
        a->reclaim_bytes = bl_cfg.floor - avail;
    }
    a->revoke_windows = s.revoke;
    a->pending_deflates = d->npend;
    a->floor_bytes = bl_cfg.floor;
    a->reserve_bytes = bl_cfg.reserve;
    a->idle_ms = bl_cfg.idle_ms;
    a->dust_max_pct = bl_cfg.dust_pct;
    a->stats_max_age_ms = bl_cfg.stats_age_ms;
    for (k = 0; k < LKL_BALLOON_ST_COUNT; k++)
        a->stat[k] = d->stat[k];
    a->epoch = bl_cfg.epoch;
    a->nruns = 0;
    if (s.revoke != 0) {
        n = 0;
        for (i = 0; i < d->nwin; i++)
            if (d->win[i].state == W_REVOKING)
                d->scratch[n++] = i;
        a->nruns = bl_runs(d, d->scratch, n, a->run, LKL_BALLOON_MAX_RUNS);
    }
}

static int
bl_query(struct bl_dev *d, struct lkl_ctl_balloon_args *a)
{
    struct dev_vreq *st;
    u64 now = bl_now_ms();
    int cfg = 0;

    lkl_host_hlock_lock(d->lock);
    st = bl_tick_locked(d, now, &cfg);
    bl_fill(d, a, now);
    lkl_host_hlock_unlock(d->lock);
    if (cfg)
        bl_notify(d, 1);
    if (st != NULL)
        bl_complete(&st, 1);
    return 0;
}

static int
bl_put(struct bl_dev *d, struct lkl_ctl_balloon_args *a)
{
    u32 i, w, nw = 0, k;
    struct dev_vreq *done[BL_QUEUE_NUM];
    u32 ndone = 0;
    u64 now = bl_now_ms();
    int e = 0, cfg = 0;
    struct dev_vreq *st;

    if (a->nruns == 0 || a->nruns > LKL_BALLOON_MAX_RUNS)
        return LKL_EINVAL;
    lkl_host_hlock_lock(d->lock);
    /* validate everything first: a PUT is all or nothing */
    for (i = 0; i < a->nruns && e == 0; i++) {
        u64 off = a->run[i].off, len = a->run[i].len, b;

        if (len == 0 || (len % BL_WIN_BYTES) != 0 || ((off / BL_PAGE + d->skew) % BL_WIN_PAGES) != 0 || (off % BL_PAGE) != 0 || off + len < off || d->ram_pages == 0 ||
            off + len > d->ram_pages * BL_PAGE) {
            e = LKL_EINVAL;
            break;
        }
        w = (u32)((off / BL_PAGE + d->skew) / BL_WIN_PAGES);
        for (b = 0; b < len / BL_WIN_BYTES; b++) {
            if (d->win[w + b].state < W_LENT)
                e = LKL_ENOENT;
            else if (d->win[w + b].pin != 0 && e == 0)
                e = LKL_EBUSY;                  /* an exported pool still maps it: release the pool first */
            for (k = 0; k < i; k++)               /* the same window twice in one call */
                if (w + b >= (u32)((a->run[k].off / BL_PAGE + d->skew) / BL_WIN_PAGES) &&
                    w + b < (u32)((a->run[k].off / BL_PAGE + d->skew) / BL_WIN_PAGES + a->run[k].len / BL_WIN_BYTES))
                    e = LKL_EINVAL;
            nw++;
        }
    }
    if (e != 0) {
        lkl_host_hlock_unlock(d->lock);
        return e;
    }
    for (i = 0; i < a->nruns; i++) {
        u64 off = a->run[i].off, b;

        w = (u32)((off / BL_PAGE + d->skew) / BL_WIN_PAGES);
        for (b = 0; b < a->run[i].len / BL_WIN_BYTES; b++) {
            struct bl_win *x = &d->win[w + b];
            u32 s;

            if (x->flags & BL_WF_ORPHAN) {      /* the guest forgot this window at the reset: it goes straight back */
                x->pin = 0;
                d->inflated -= x->count;
                dev_memset(x->mask, 0, sizeof(x->mask));
                x->count = 0;
                x->first = x->last = 0;
                x->state = W_GUEST;
                x->flags = 0;
                continue;
            }
            x->state = W_BALLOONED;             /* released: the deflate waits below may now clear pages of it */
            for (s = 0; s < BL_QUEUE_NUM; s++) {
                struct bl_pend *p = &d->pend[s];
                u32 j;

                if (!d->pend_used[s])
                    continue;
                for (j = 0; j < p->n; j++) {
                    u32 v = p->pfn[j];

                    if (v == BL_NONE || bl_win_of(d, v) != w + b)
                        continue;
                    bl_page_clear(d, v);        /* the window (BALLOONED now) becomes dust: the guest takes these pages back when the buffer completes */
                    p->pfn[j] = BL_NONE;
                    p->wait--;
                }
            }
        }
    }
    for (i = 0; i < BL_QUEUE_NUM; i++)
        if (d->pend_used[i] && d->pend[i].wait == 0) {
            u64 waited = now - d->pend[i].t0_ms;

            if (waited > d->stat[LKL_BALLOON_ST_DEFLATE_WAIT_MS_MAX])
                d->stat[LKL_BALLOON_ST_DEFLATE_WAIT_MS_MAX] = waited;
            done[ndone++] = d->pend[i].req;
            d->pend_used[i] = 0;
            d->npend--;
        }
    d->stat[LKL_BALLOON_ST_PUTS]++;
    d->stat[LKL_BALLOON_ST_RETURNED_BYTES] += (u64)nw * BL_WIN_BYTES;
    d->last_active_ms = now;
    st = bl_tick_locked(d, now, &cfg);
    bl_fill(d, a, now);
    lkl_host_hlock_unlock(d->lock);
    bl_notify(d, cfg);
    if (st != NULL)
        bl_complete(&st, 1);
    bl_complete(done, ndone);                   /* the guest may free the deflated pages from here on: every window they belonged to has been released */
    return 0;
}

static int
bl_get(struct bl_dev *d, struct lkl_ctl_balloon_args *a)
{
    struct lkl_balloon_run runs[LKL_BALLOON_MAX_RUNS];
    u64 want = a->bytes, t0 = bl_now_ms(), now = t0, last_progress, last_infl;
    u32 nwant, i, n, m, nruns = 0, granted = 0;
    int e = 0, no_raise = (a->flags & LKL_BALLOON_F_NO_RAISE) != 0, cfg = 0;
    struct dev_vreq *st;

    if (want == 0 || (want % BL_WIN_BYTES) != 0 || want > (u64)LKL_BALLOON_MAX_RUNS * 64 * BL_WIN_BYTES)
        return LKL_EINVAL;
    nwant = (u32)(want / BL_WIN_BYTES);
    lkl_host_hlock_lock(d->lock);
    if (!bl_geom(d) || !(d->dev.status & BL_STATUS_DRIVER_OK)) {
        lkl_host_hlock_unlock(d->lock);
        return LKL_ENXIO;
    }
    d->stat[LKL_BALLOON_ST_GETS]++;
    last_infl = d->inflated;
    last_progress = t0;
    for (;;) {
        struct bl_scan s;
        u64 avail, extra;
        u32 gen, slice;
        int raised = 0;

        now = bl_now_ms();
        d->last_active_ms = now;                    /* a demand in progress: the idle relaxation must not cancel its inflation */
        bl_scan(d, &s);
        if (s.idle >= nwant || no_raise || __atomic_load_n(&d->stopping, __ATOMIC_ACQUIRE) || lkl_host_is_dead() || now - t0 >= a->timeout_ms)
            break;
        if (bl_stats_stale(d, now, bl_cfg.stats_age_ms)) {
            st = bl_stats_take(d);                  /* "refresh please": the guest posts a new snapshot, which wakes the wait below */
            if (st != NULL) {
                lkl_host_hlock_unlock(d->lock);
                bl_complete(&st, 1);
                lkl_host_hlock_lock(d->lock);
            }
        } else if (bl_avail_eff(d, &avail)) {
            u64 need = (u64)(nwant - s.idle) * BL_WIN_PAGES;
            u64 pending = d->target > d->inflated ? d->target - d->inflated : 0;

            extra = need > pending ? need - pending : 0;
            if (extra != 0 && (avail < bl_cfg.floor || avail - bl_cfg.floor < extra * BL_PAGE)) {
                u64 room = avail > bl_cfg.floor ? (avail - bl_cfg.floor) / BL_PAGE : 0;

                d->stat[LKL_BALLOON_ST_FLOOR_REFUSED]++;
                if (room < BL_WIN_PAGES)            /* the floor leaves no whole window */
                    break;
                extra = room & ~(u64)(BL_WIN_PAGES - 1);
            }
            if (extra != 0 && s.dust > (d->inflated + extra) / 100 * bl_cfg.dust_pct && s.dust > 2ull * BL_WIN_PAGES) {
                e = LKL_ENOMEM;                     /* the guest hands over scattered pages: raising more only makes dust */
                break;
            }
            if (extra != 0) {
                bl_target_store(d, (d->target > d->inflated ? d->target : d->inflated) + extra);
                d->stat[LKL_BALLOON_ST_TARGET_RAISES]++;
                raised = 1;
            }
        }
        gen = __atomic_load_n(&d->evword, __ATOMIC_SEQ_CST);
        lkl_host_hlock_unlock(d->lock);
        if (raised)
            dev_virtio_config_changed(&d->dev);
        slice = a->timeout_ms - (u32)(now - t0);
        if (lkl_host_wait_ms(&d->evword, gen, slice > 200 ? 200 : slice) == 1) {
            lkl_host_hlock_lock(d->lock);
            break;                                  /* the core is DEAD */
        }
        lkl_host_hlock_lock(d->lock);
        now = bl_now_ms();
        if (d->inflated != last_infl) {
            last_infl = d->inflated;
            last_progress = now;
        } else if (d->target > d->inflated && now - last_progress >= 1500) {
            e = LKL_ENOMEM;                         /* asked, and the guest has inflated nothing for 1.5 s: it has nothing to give */
            break;
        }
    }
    /* the oldest idle windows first: the newest stay deflatable (the guest's deflate is LIFO) */
    m = 0;
    for (i = 0; i < d->nwin; i++)
        if (d->win[i].state == W_BALLOONED && !(d->win[i].flags & BL_WF_UNLENDABLE))
            d->scratch[m++] = i;
    bl_sort_seq(d, m, 1);
    n = m < nwant ? m : nwant;
    bl_sort_idx(d->scratch, n);
    nruns = bl_runs(d, d->scratch, n, runs, LKL_BALLOON_MAX_RUNS);
    for (i = 0; i < nruns; i++) {                   /* mark exactly what the runs cover (bl_runs stops at the run limit) */
        u32 w = (u32)((runs[i].off / BL_PAGE + d->skew) / BL_WIN_PAGES), b;

        for (b = 0; b < runs[i].len / BL_WIN_BYTES; b++) {
            d->win[w + b].state = W_LENT;
            granted++;
        }
    }
    d->stat[LKL_BALLOON_ST_GRANTED_BYTES] += (u64)granted * BL_WIN_BYTES;
    if (granted == 0 && e == 0)
        e = LKL_EAGAIN;
    if (granted != 0)
        e = 0;
    d->last_active_ms = bl_now_ms();
    st = bl_tick_locked(d, d->last_active_ms, &cfg);
    bl_fill(d, a, d->last_active_ms);
    for (i = 0; i < nruns; i++)
        a->run[i] = runs[i];
    a->nruns = nruns;
    a->bytes = (u64)granted * BL_WIN_BYTES;
    lkl_host_hlock_unlock(d->lock);
    if (cfg)
        bl_notify(d, 1);
    if (st != NULL)
        bl_complete(&st, 1);
    return e;
}

static int
bl_config(struct lkl_ctl_balloon_args *a)
{
    u32 m = a->cfg_mask;

    if (m & LKL_BALLOON_C_ENABLE) {
        if (bl_dev != NULL || lkl_is_running())
            return LKL_EBUSY;
    }
    if ((m & LKL_BALLOON_C_FLOOR) && a->floor_bytes == 0)
        return LKL_EINVAL;
    if ((m & LKL_BALLOON_C_DUST) && (a->dust_max_pct == 0 || a->dust_max_pct > 100))
        return LKL_EINVAL;
    if (m & LKL_BALLOON_C_FLOOR)
        bl_cfg.floor = a->floor_bytes;
    if (m & LKL_BALLOON_C_RESERVE)
        bl_cfg.reserve = a->reserve_bytes;
    if (m & LKL_BALLOON_C_IDLE)
        bl_cfg.idle_ms = a->idle_ms;
    if (m & LKL_BALLOON_C_DUST)
        bl_cfg.dust_pct = a->dust_max_pct;
    if (m & LKL_BALLOON_C_STATS)
        bl_cfg.stats_age_ms = a->stats_max_age_ms == 0 ? 1 : a->stats_max_age_ms;
    if (m & LKL_BALLOON_C_ENABLE)
        bl_cfg.enable = a->cfg_enable & 1u;
    if (m & LKL_BALLOON_C_CONTIG)
        bl_cfg.contig = (a->cfg_enable >> 1) & 1u;
    a->epoch = bl_cfg.epoch;
    a->floor_bytes = bl_cfg.floor;
    a->reserve_bytes = bl_cfg.reserve;
    a->idle_ms = bl_cfg.idle_ms;
    a->dust_max_pct = bl_cfg.dust_pct;
    a->stats_max_age_ms = bl_cfg.stats_age_ms;
    a->cfg_enable = (bl_cfg.enable & 1u) | ((bl_cfg.contig & 1u) << 1);
    return 0;
}

int
lkl_dev_balloon_enabled(void)
{
    return bl_cfg.enable != 0;
}

int
lkl_dev_balloon_ctl(struct lkl_ctl_balloon_args *a)
{
    struct bl_dev *d;
    u32 epoch_in = a->epoch;
    int e;

    if (a->cmd == LKL_BALLOON_CONFIG)
        return bl_config(a);
    d = bl_acquire();
    if (d == NULL) {
        a->epoch = bl_cfg.epoch;
        a->state = 0;
        return LKL_ENXIO;
    }
    if (epoch_in != 0 && epoch_in != bl_cfg.epoch) {
        a->epoch = bl_cfg.epoch;
        a->nruns = 0;
        a->bytes = 0;
        bl_done();
        return LKL_ENOENT;
    }
    switch (a->cmd) {
    case LKL_BALLOON_GET:
        e = bl_get(d, a);
        break;
    case LKL_BALLOON_PUT:
        e = bl_put(d, a);
        break;
    case LKL_BALLOON_QUERY:
        e = bl_query(d, a);
        break;
    default:
        e = LKL_EINVAL;
        break;
    }
    a->epoch = bl_cfg.epoch;
    bl_done();
    return e;
}

#if LKL_CORE_TEST
/* Test-only (LKL_CTL_TEST_BALLOON): the controller's use of a lent window, so the native VM tests can show the guest never touches what it lent.  Refused (EPERM) unless every window of the range is LENT. */
int
lkl_dev_balloon_test(struct lkl_ctl_test_balloon_args *a)
{
    struct bl_dev *d = bl_acquire();
    volatile u64 *p;
    u64 off = a->off, len = a->len, i, x, mismatch = 0, first = 0, hash = 0xcbf29ce484222325ull;
    u32 w, nw;
    int e = 0;

    if (d == NULL)
        return LKL_ENXIO;
    if (a->cmd < LKL_TEST_BALLOON_FILL || a->cmd > LKL_TEST_BALLOON_HASH || len == 0 || (off & 7) || (len & 7) || off + len < off) {
        bl_done();
        return LKL_EINVAL;
    }
    lkl_host_hlock_lock(d->lock);
    if (d->ram_pages == 0 || off + len > d->ram_pages * BL_PAGE || ((off / BL_PAGE + d->skew) % BL_WIN_PAGES) != 0 || (len % BL_WIN_BYTES) != 0)
        e = LKL_EINVAL;
    else {
        w = (u32)((off / BL_PAGE + d->skew) / BL_WIN_PAGES);
        nw = (u32)(len / BL_WIN_BYTES);
        for (i = 0; i < nw; i++)
            if (d->win[w + i].state < W_LENT)
                e = LKL_EPERM;
    }
    lkl_host_hlock_unlock(d->lock);
    if (e != 0) {
        bl_done();
        return e;
    }
    p = (volatile u64 *)(lkl_host_ram_base() + (unsigned long)off);
    for (i = 0; i < len / 8; i++) {
        x = (a->seed + off / 8 + i) * 0x9e3779b97f4a7c15ull;
        x ^= x >> 29;
        switch (a->cmd) {
        case LKL_TEST_BALLOON_FILL:
            p[i] = x;
            break;
        case LKL_TEST_BALLOON_CHECK:
            if (p[i] != x) {
                if (mismatch == 0)
                    first = off + i * 8;
                mismatch++;
            }
            break;
        default:
            hash = (hash ^ p[i]) * 0x100000001b3ull;
            break;
        }
    }
    a->out_mismatch = mismatch;
    a->out_first = first;
    a->out_hash = hash;
    bl_done();
    return 0;
}
#endif
