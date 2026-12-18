/* Stock virtio-balloon: Linux PFNs are 4 KiB, owner loans are 16 KiB. */
#include "dev_internal.h"
#include "lkl_balloon.h"
extern int lkl_printf(const char *fmt, ...);

#define BALLOON_QUEUE_INFLATE 0
#define BALLOON_QUEUE_DEFLATE 1
#define BALLOON_QUEUE_STATS   2
#define BALLOON_MAX_PFNS      256u
#define BALLOON_F_STATS_VQ    1u
#define BALLOON_STATS_MAX    32u
#define BALLOON_STAT_BYTES   10u   /* virtio_balloon_stat: le16 tag, le64 value */
/* virtio_balloon_stat tags the guest-pressure policy reads (include/uapi/linux/virtio_balloon.h); values are bytes except the OOM-kill count. */
#define BALLOON_S_MEMTOT      5u
#define BALLOON_S_AVAIL       6u
#define BALLOON_S_OOM_KILL   10u
/* Guest protection (docs/PS5_GPU_BALLOON.md).  The balloon holds at most BALLOON_MAX_PCT percent of guest RAM.  The guest is "short of memory" when
 * MemAvailable is under the larger of BALLOON_AVAIL_MIN_BYTES and BALLOON_AVAIL_PCT percent of MemTotal. */
#define BALLOON_MAX_PCT          25u
#define BALLOON_AVAIL_PCT        6u
#define BALLOON_AVAIL_MIN_BYTES  (256ull << 20)
#define BALLOON_SHRINK_PAGES     16384u   /* 64 MiB of 4 KiB pages deflated per tick under pressure (twice that in an emergency) */
#ifndef BALLOON_HOLD_TICKS
#define BALLOON_HOLD_TICKS       10u      /* ticks after a pressure event during which no raise is accepted */
#endif
#ifndef BALLOON_TICK_MS
#define BALLOON_TICK_MS          1000u    /* host tests build with a shorter tick (tests/core_balloon_host.py) */
#endif

struct dev_balloon {
    struct dev_vdev dev;
    struct lkl_balloon_owner owner;
    void *lock;
    lkl_thread_t worker;
    u32 wake, stopping;
    u32 config[2];             /* num_pages (device), actual (driver) */
    u64 ram_frames;
    struct dev_vreq *deflate_head, *deflate_tail, *stats;
    u64 reclaim_off;
    u64 stat_values[BALLOON_STATS_MAX];
    u32 stat_seen;
    u32 stats_fresh;           /* a snapshot arrived that the worker has not judged yet */
    u32 hold;                  /* ticks left in which a raise of the target is refused */
    u32 oom_valid;
    u64 oom_seen;
    u32 pressure_events;       /* tick shrinks caused by guest pressure */
    u32 inflate_refused;
    struct dev_balloon *next;
};
static struct dev_balloon *balloons;

static int balloon_check_features(struct dev_vdev *dev)
{
    return (dev->driver_features & ~dev->device_features) ? -LKL_EINVAL : 0;
}

static int balloon_pfn(struct dev_balloon *b, u32 pfn, u64 *idx)
{
    /* PFN is u32 even when LKL RAM lives in high kernel VA: subtract
     * modulo 2^32 (16 TiB), then bound against the actual RAM extent. */
    u32 first = (u32)((u64)lkl_host_ram_base() >> 12);
    u32 off = pfn - first;
    if ((u64)off >= b->ram_frames)
        return 0;
    *idx = off;
    return 1;
}

/* Check the entire chain before touching ownership. The Linux driver sends
 * device-readable u32 PFNs and does not use indirect writable data here. */
static int balloon_pages(struct dev_balloon *b, struct dev_vreq *req, int inflate, u64 *blocked)
{
    u32 pfn[BALLOON_MAX_PFNS], n = 0, i, j;
    u64 index, blocked_index = ~0ull;
    if (req->total_len == 0 || req->total_len % sizeof(u32) ||
        req->total_len > sizeof(pfn) || req->buf_count > DEV_VIRTIO_REQ_MAX_BUFS)
        return -1;
    for (i = 0; i < req->buf_count; i++) {
        const struct dev_iovec *v = &req->buf[i];
        if (req->buf_write[i] || v->iov_len % sizeof(u32))
            return -1;
        dev_memcpy(&pfn[n], v->iov_base, v->iov_len);
        n += (u32)(v->iov_len / sizeof(u32));
    }
    for (i = 0; i < n; i++) {
        if (!balloon_pfn(b, pfn[i], &index))
            return -1;
        for (j = 0; j < i; j++)
            if (pfn[i] == pfn[j])
                return -1;
        int status = b->owner.check(b->owner.ctx, index, inflate);
        if (status == LKL_EBUSY && !inflate) {
            if (blocked_index == ~0ull)
                blocked_index = index;
        } else if (status != 0) {
            return -1;
        }
    }
    if (blocked_index != ~0ull) {
        if (blocked != NULL)
            *blocked = (blocked_index & ~3ull) << 12;
        return 1;
    }
    for (i = 0; i < n; i++) {
        (void)balloon_pfn(b, pfn[i], &index);
        if (b->owner.page(b->owner.ctx, index, inflate) != 0) {
            /* The owner failed after preflight. Undo only the pages this
             * request changed; never lend a partially inflated group. */
            while (i--) {
                (void)balloon_pfn(b, pfn[i], &index);
                (void)b->owner.page(b->owner.ctx, index, !inflate);
            }
            return -1;
        }
    }
    return 0;
}

static void balloon_signal(struct dev_balloon *b)
{
    __atomic_add_fetch(&b->wake, 1u, __ATOMIC_SEQ_CST);
    lkl_host_wake(&b->wake);
}

/* ---- the two threads of the balloon -------------------------------------------------------------------------------------------------------------------------
 * gpud's policy thread RAISES the target (host GPU-memory pressure, LKL_BALLOON_TARGET).  This worker LOWERS it: it asks the guest for a fresh statistics
 * snapshot every BALLOON_TICK_MS while the balloon is in use, and when the guest is short of memory (MemAvailable under the floor, or an OOM kill) it
 * deflates by BALLOON_SHRINK_PAGES a tick, never below the owner's floor, and refuses every raise for BALLOON_HOLD_TICKS.  DEFLATE_ON_OOM stays
 * unoffered: the guest's OOM handler cannot wait for the GPU to retire a loan, so the guest's own protection has to come from here. */

static void balloon_set_target_locked(struct dev_balloon *b, u32 want)
{
    struct dev_vreq *req;

    if (b->config[0] == want)
        return;
    __atomic_store_n(&b->config[0], want, __ATOMIC_RELEASE);
    dev_virtio_config_changed(&b->dev);
    req = b->stats;
    if (req != NULL) {                 /* complete the held snapshot: the driver posts a fresh one */
        b->stats = NULL;
        dev_virtio_req_complete(req, 0);
    }
}

static int balloon_stat_get(const struct dev_balloon *b, u32 tag, u64 *value)
{
    if (!(b->stat_seen & (1u << tag)))
        return 0;
    *value = b->stat_values[tag];
    return 1;
}

static void balloon_pressure_locked(struct dev_balloon *b)
{
    u64 avail, total, oom = 0, min_avail;
    u32 cur = __atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE), actual = __atomic_load_n(&b->config[1], __ATOMIC_ACQUIRE);
    int oom_up = 0, short_of_memory;

    if (!balloon_stat_get(b, BALLOON_S_MEMTOT, &total) || !balloon_stat_get(b, BALLOON_S_AVAIL, &avail))
        return;
    if (balloon_stat_get(b, BALLOON_S_OOM_KILL, &oom)) {
        oom_up = b->oom_valid && oom > b->oom_seen;
        b->oom_seen = oom;
        b->oom_valid = 1;
    }
    min_avail = total / 100u * BALLOON_AVAIL_PCT;
    if (min_avail < BALLOON_AVAIL_MIN_BYTES)
        min_avail = BALLOON_AVAIL_MIN_BYTES;
    short_of_memory = avail < min_avail;
    if (!short_of_memory && !oom_up)
        return;
    {
        /* Mid-inflate the guest holds less than the target: start from what it holds. */
        const u32 basis = cur < actual ? cur : actual;
        const u32 step = (avail < min_avail / 2 || oom_up) ? 2u * BALLOON_SHRINK_PAGES : BALLOON_SHRINK_PAGES;
        u64 want = basis > step ? basis - step : 0, floor = 0;

        if (b->owner.floor != NULL)
            floor = b->owner.floor(b->owner.ctx);
        if (want < floor)
            want = floor;
        if (want < cur) {
            b->pressure_events++;
            balloon_set_target_locked(b, (u32)want);
        }
        b->hold = BALLOON_HOLD_TICKS;
    }
}

static void balloon_tick_locked(struct dev_balloon *b)
{
    struct dev_vreq *req = b->stats;

    if (b->hold != 0)
        b->hold--;
    if (req != NULL && (__atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE) != 0 ||
                        __atomic_load_n(&b->config[1], __ATOMIC_ACQUIRE) != 0)) {
        b->stats = NULL;
        dev_virtio_req_complete(req, 0);   /* "refresh please": the next snapshot arrives through balloon_enqueue */
    }
}

static void balloon_worker(void *arg)
{
    struct dev_balloon *b = arg;
    int tick = 0;
    for (;;) {
        struct dev_vreq *req;
        u32 seq, wait_ms;
        int ret;
        u64 blocked = ~0ull;
        dev_ops->mutex_lock(b->lock);
        if (b->stopping) {
            dev_ops->mutex_unlock(b->lock);
            break;
        }
        if (b->stats_fresh) {
            b->stats_fresh = 0;
            balloon_pressure_locked(b);
        }
        if (tick) {
            tick = 0;
            balloon_tick_locked(b);
        }
        req = b->deflate_head;
        if (req != NULL) {
            ret = balloon_pages(b, req, 0, &blocked);
            b->reclaim_off = ret == 1 ? blocked : ~0ull;
            if (ret != 1) {
                b->deflate_head = req->next;
                if (b->deflate_head == NULL)
                    b->deflate_tail = NULL;
                req->next = NULL;
                if (!b->stopping)
                    dev_virtio_req_complete(req, 0);
                dev_ops->mutex_unlock(b->lock);
                continue;
            }
        }
        seq = __atomic_load_n(&b->wake, __ATOMIC_ACQUIRE);
        wait_ms = (__atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE) != 0 ||
                   __atomic_load_n(&b->config[1], __ATOMIC_ACQUIRE) != 0 || b->hold != 0) ? BALLOON_TICK_MS : 60000u;
        dev_ops->mutex_unlock(b->lock);
        tick = lkl_host_wait_ms_teardown(&b->wake, seq, wait_ms) == 2;
    }
}

/* A stats buffer is device-readable. Linux posts its most recent counters,
 * waits for the device to use the buffer (used len 0), then refreshes and
 * reposts it. Entries may straddle descriptors, so read the byte stream. */
static int balloon_stats_read(struct dev_balloon *b, struct dev_vreq *req)
{
    u8 entry[BALLOON_STAT_BYTES];
    u32 i, pos = 0;

    if (req->buf_count > DEV_VIRTIO_REQ_MAX_BUFS ||
        req->total_len == 0 || req->total_len > BALLOON_STATS_MAX * BALLOON_STAT_BYTES ||
        req->total_len % BALLOON_STAT_BYTES)
        return -1;
    for (i = 0; i < req->buf_count; i++)
        if (req->buf_write[i])
            return -1;
    b->stat_seen = 0;
    for (i = 0; i < req->buf_count; i++) {
        const u8 *src = req->buf[i].iov_base;
        u32 j, len = (u32)req->buf[i].iov_len;
        for (j = 0; j < len; j++) {
            entry[pos++] = src[j];
            if (pos == BALLOON_STAT_BYTES) {
                u16 tag;
                u64 value;

                dev_memcpy(&tag, entry, sizeof(tag));
                dev_memcpy(&value, entry + sizeof(tag), sizeof(value));
                if (tag < BALLOON_STATS_MAX) {
                    b->stat_values[tag] = value;
                    b->stat_seen |= 1u << tag;
                }
                pos = 0;
            }
        }
    }
    return 0;
}

static int balloon_enqueue(struct dev_vdev *dev, int q, struct dev_vreq *req)
{
    struct dev_balloon *b = (struct dev_balloon *)dev;
    if (q == BALLOON_QUEUE_STATS) {
        dev_ops->mutex_lock(b->lock);
        if (b->stats != NULL) {
            dev_ops->mutex_unlock(b->lock);
            return -1;
        }
        if (balloon_stats_read(b, req) != 0) {
            dev_virtio_req_complete(req, 0);
            dev_ops->mutex_unlock(b->lock);
        } else {
            b->stats = req;     /* held until the worker's tick or a target change asks for a refresh */
            b->stats_fresh = 1;
            dev_ops->mutex_unlock(b->lock);
            balloon_signal(b);  /* the worker judges the guest's memory (guest pressure) */
        }
        return 0;
    }
    if (q == BALLOON_QUEUE_INFLATE) {
        dev_ops->mutex_lock(b->lock);
        if (balloon_pages(b, req, 1, NULL) != 0) {
            if (b->inflate_refused++ == 0)
                lkl_printf("core: balloon inflate refused (invalid PFN or owner failure)\n");
        }
        dev_virtio_req_complete(req, 0);
        dev_ops->mutex_unlock(b->lock);
        return 0;
    }
    dev_ops->mutex_lock(b->lock);
    req->next = NULL;
    if (b->deflate_tail != NULL)
        b->deflate_tail->next = req;
    else
        b->deflate_head = req;
    b->deflate_tail = req;
    dev_ops->mutex_unlock(b->lock);
    balloon_signal(b);
    return 0;
}

static void balloon_reset(struct dev_vdev *dev)
{
    struct dev_balloon *b = (struct dev_balloon *)dev;
    dev_ops->mutex_lock(b->lock);
    /* The transport has invalidated these heads; never complete into old rings.
     * Inflated pages survive a driver reset until Linux explicitly deflates. */
    b->deflate_head = b->deflate_tail = b->stats = NULL;
    b->reclaim_off = ~0ull;
    b->stat_seen = 0;
    b->stats_fresh = 0;
    b->hold = 0;
    b->oom_valid = 0;
    dev_ops->mutex_unlock(b->lock);
    balloon_signal(b);
}

static void balloon_shutdown(struct dev_vdev *dev)
{
    struct dev_balloon *b = (struct dev_balloon *)dev;
    dev_ops->mutex_lock(b->lock);
    b->stopping = 1;
    b->deflate_head = b->deflate_tail = b->stats = NULL;
    dev_ops->mutex_unlock(b->lock);
    balloon_signal(b);
    if (b->worker != 0) {
        dev_ops->thread_join(b->worker);
        DEV_ATOMIC_SUB(&dev_stats.nworkers, 1);
        b->worker = 0;
    }
}

static void balloon_release(struct dev_vdev *dev)
{
    struct dev_balloon *b = (struct dev_balloon *)dev;
    dev_ops->mutex_free(b->lock);
    dev_free(b);
}

static const struct dev_vdev_ops balloon_ops = {
    .check_features = balloon_check_features,
    .enqueue = balloon_enqueue,
    .shutdown = balloon_shutdown,
    .reset = balloon_reset,
};

int lkl_dev_balloon_add(const struct lkl_balloon_owner *owner, u64 ram_frames, int *id_out)
{
    struct dev_balloon *b;
    int e;
    if (!owner || !owner->check || !owner->page || !owner->get || !owner->put ||
        !owner->bound || !ram_frames || ram_frames > 0xffffffffu)
        return LKL_EINVAL;
    b = dev_alloc(sizeof(*b));
    if (!b)
        return LKL_ENOMEM;
    b->lock = dev_ops->mutex_alloc(0);
    if (!b->lock) {
        dev_free(b);
        return LKL_ENOMEM;
    }
    b->owner = *owner;
    b->ram_frames = ram_frames;
    b->reclaim_off = ~0ull;
    b->dev.device_id = DEV_VIRTIO_ID_BALLOON;
    /* Never advertise VIRTIO_BALLOON_F_DEFLATE_ON_OOM: an OOM-time guest
     * deflation cannot wait for an unrelated live GPU BO to retire, and the
     * guest picks WHICH pages it deflates (newest first).  Ordinary deflate
     * stays asynchronous and waits for gpud's PUT; the guest's own protection
     * is the pressure policy of balloon_worker. */
    b->dev.device_features = 1ull << BALLOON_F_STATS_VQ;
    b->dev.config_data = b->config;
    b->dev.config_len = sizeof(b->config);
    b->dev.ops = &balloon_ops;
    b->dev.async = 1;
    b->dev.release = balloon_release;
    b->worker = dev_ops->thread_create(balloon_worker, b);
    if (!b->worker) {
        balloon_release(&b->dev);
        return LKL_ENOMEM;
    }
    DEV_ATOMIC_ADD(&dev_stats.nworkers, 1);
    e = dev_virtio_setup(&b->dev, 3, 128);
    if (e) {
        balloon_shutdown(&b->dev);
        balloon_release(&b->dev);
        return e;
    }
    b->next = balloons;
    balloons = b;
    if (id_out)
        *id_out = (int)b->dev.mmio_id;
    return 0;
}

int lkl_dev_balloon_ctl(void *td, struct lkl_ctl_balloon_args *a)
{
    struct dev_balloon *b = balloons;
    int e = 0;
    if (!b)
        return LKL_ENXIO;
    if (!b->owner.bound(b->owner.ctx, td))
        return LKL_EPERM;
    dev_ops->mutex_lock(b->lock);
    if (b->stopping) {
        e = LKL_ENXIO;
    } else switch (a->cmd) {
    case LKL_BALLOON_TARGET: {
        /* The host asks; the core keeps the guest alive.  The balloon never holds more than BALLOON_MAX_PCT of RAM, a shrink never goes below the
         * owner's floor (the guest would reach a lent page and block its balloon work item), and while the guest is under pressure nothing raises it. */
        u64 want = a->target_pages, floor = 0;
        const u64 cap = b->ram_frames * BALLOON_MAX_PCT / 100u;

        if (want > cap)
            want = cap;
        if (want > b->config[0] && b->hold != 0)
            want = b->config[0];
        if (b->owner.floor != NULL)
            floor = b->owner.floor(b->owner.ctx);
        if (want < floor)
            want = floor;
        balloon_set_target_locked(b, (u32)want);
        break;
    }
    case LKL_BALLOON_GET:
        e = b->owner.get(b->owner.ctx, a->guest_off, &a->guest_off,
                         &a->epoch, &a->sdk_offset, &a->pa);
        break;
    case LKL_BALLOON_PUT:
        e = b->owner.put(b->owner.ctx, a->guest_off, a->epoch);
        if (!e && b->deflate_head != NULL) {
            struct dev_vreq *req = b->deflate_head;
            u64 blocked = ~0ull;
            int ret = balloon_pages(b, req, 0, &blocked);
            b->reclaim_off = ret == 1 ? blocked : ~0ull;
            if (ret != 1) {
                b->deflate_head = req->next;
                if (b->deflate_head == NULL)
                    b->deflate_tail = NULL;
                req->next = NULL;
                dev_virtio_req_complete(req, 0);
            }
        }
        if (!e)
            balloon_signal(b);
        break;
    case LKL_BALLOON_QUERY:
        break;
    default:
        e = LKL_EINVAL;
        break;
    }
    a->target_pages = __atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE);
    a->actual_pages = __atomic_load_n(&b->config[1], __ATOMIC_ACQUIRE);
    a->reclaim_off = b->reclaim_off;
    dev_ops->mutex_unlock(b->lock);
    return e;
}

u32 lkl_dev_balloon_inflate_refused(void)
{
    struct dev_balloon *b = balloons;
    u32 count;

    if (!b)
        return 0;
    dev_ops->mutex_lock(b->lock);
    count = b->inflate_refused;
    dev_ops->mutex_unlock(b->lock);
    return count;
}

/* Tick shrinks the guest-pressure policy has made (host tests, vitals). */
u32 lkl_dev_balloon_pressure_events(void)
{
    struct dev_balloon *b = balloons;
    u32 count;

    if (!b)
        return 0;
    dev_ops->mutex_lock(b->lock);
    count = b->pressure_events;
    dev_ops->mutex_unlock(b->lock);
    return count;
}

int lkl_dev_balloon_stat(u16 tag, u64 *value)
{
    struct dev_balloon *b = balloons;
    int e = LKL_ENXIO;

    if (!b || !value || tag >= BALLOON_STATS_MAX)
        return LKL_EINVAL;
    dev_ops->mutex_lock(b->lock);
    if (b->stat_seen & (1u << tag)) {
        *value = b->stat_values[tag];
        e = 0;
    }
    dev_ops->mutex_unlock(b->lock);
    return e;
}

static void tst_free(void);

void dev_balloon_fini(void)
{
    struct dev_balloon *b;
    while ((b = balloons) != NULL) {
        balloons = b->next;
        dev_virtio_cleanup(&b->dev);
    }
    tst_free();
}

#if LKL_CORE_TEST
/* ---- test owner (test blobs only) ---------------------------------------------------------------------------------------------------------------------------
 * The FreeBSD tier has no donated RAM, so no authenticated SDK owner.  This owner runs the same tracker (balloon_track.h) over plain guest RAM so the VM tier
 * can bind the stock Linux driver to the device and drive inflate / GET / PUT / deflate end to end.  It also stands in for the GPU's memory: every page the
 * guest inflates is filled with a known pattern, a lent group gets a second pattern, and every deflate, GET and PUT verifies the pattern.  A word that
 * changed means the guest wrote into a page it had given away (counted, logged, reported by lkl_dev_balloon_test_corrupt()). */
#include "balloon_track.h"
static struct { struct bt bt; struct bt_group *g; u32 corrupt, verified; } tst;
#define TST_PAGE(f) ((volatile u64 *)((u8 *)lkl_host_ram_base() + ((u64)(f) << 12)))

static u64 tst_word(u64 frame, u64 salt)
{
    return 0xba11006e00000000ull ^ (frame * 0x9e3779b97f4a7c15ull) ^ (salt * 0xc2b2ae3d27d4eb4full);
}

static void tst_fill(u64 frame, u64 salt)
{
    volatile u64 *p = TST_PAGE(frame);
    const u64 w = tst_word(frame, salt);
    u32 i;

    for (i = 0; i < 512; i++)
        p[i] = w + i;
}

static void tst_verify(u64 frame, u64 salt)
{
    volatile u64 *p = TST_PAGE(frame);
    const u64 w = tst_word(frame, salt);
    u32 i, bad = 0;

    for (i = 0; i < 512; i++)
        bad += p[i] != w + i;
    tst.verified++;
    if (bad != 0 && tst.corrupt++ < 8)
        lkl_printf("core: balloon test: frame %llu changed under the balloon (%u of 512 words, salt %llu)\n",
                   (unsigned long long)frame, bad, (unsigned long long)salt);
}

static int tst_check(void *ctx, u64 frame, int inflate)
{
    (void)ctx;
    return bt_page_check(&tst.bt, frame, inflate);
}

static int tst_page(void *ctx, u64 frame, int inflate)
{
    int e = tst_check(ctx, frame, inflate);

    if (e != 0)
        return e;
    if (!inflate)
        tst_verify(frame, 0);
    e = bt_page(&tst.bt, frame, inflate, 1);
    if (e == 0 && inflate)
        tst_fill(frame, 0);
    return e;
}

static int tst_get(void *ctx, u64 request, u64 *off, u64 *epoch, u64 *sdk, u64 *pa)
{
    u64 at = 0;
    u32 k;
    int e;

    (void)ctx;
    if (request != ~0ull && (request & 0x3fffull) != 0)
        return LKL_EINVAL;
    e = bt_pick(&tst.bt, request == ~0ull ? ~0ull : request >> 14, &at);
    if (e != 0)
        return LKL_EBUSY;
    *epoch = bt_lend(&tst.bt, at);
    for (k = 0; k < BT_GROUP_PAGES; k++) {
        tst_verify(at * BT_GROUP_PAGES + k, 0);
        tst_fill(at * BT_GROUP_PAGES + k, *epoch);   /* the GPU's data */
    }
    *off = at << 14;
    *sdk = 0x100000000ull + (at << 14);
    *pa = 0x200000000ull + (at << 14);
    return 0;
}

static int tst_put(void *ctx, u64 off, u64 epoch)
{
    u64 at = off >> 14;
    u32 k;

    (void)ctx;
    if ((off & 0x3fffull) != 0 || at >= tst.bt.groups || !tst.bt.g[at].lent || tst.bt.g[at].epoch != epoch)
        return LKL_EINVAL;
    for (k = 0; k < BT_GROUP_PAGES; k++) {
        tst_verify(at * BT_GROUP_PAGES + k, epoch);
        tst_fill(at * BT_GROUP_PAGES + k, 0);
    }
    return bt_put(&tst.bt, at, epoch) == 0 ? 0 : LKL_EINVAL;
}

static int tst_bound(void *ctx, void *td)
{
    (void)ctx;
    (void)td;
    return 1;
}

/* `lkl_balloon_test=nofloor`: the owner reports no floor, so the host can shrink the balloon below a lent group and the guest's deflate has to wait for the PUT. */
static int tst_no_floor;

static u64 tst_floor(void *ctx)
{
    (void)ctx;
    return tst_no_floor ? 0 : bt_floor(&tst.bt);
}

static const struct lkl_balloon_owner tst_owner = {
    .check = tst_check, .page = tst_page, .get = tst_get, .put = tst_put, .bound = tst_bound, .floor = tst_floor,
};

int lkl_dev_balloon_add_test(u64 ram_frames, int no_floor, int *id_out)
{
    const u64 groups = ram_frames / BT_GROUP_PAGES;
    u64 i;
    int e;

    if (groups == 0 || tst.g != NULL)
        return LKL_EINVAL;
    tst_no_floor = no_floor;
    tst.g = dev_alloc(groups * sizeof(*tst.g));
    if (tst.g == NULL)
        return LKL_ENOMEM;
    for (i = 0; i < groups; i++)
        bt_group_clear(&tst.g[i]);
    bt_start(&tst.bt, tst.g, groups);
    tst.corrupt = tst.verified = 0;
    e = lkl_dev_balloon_add(&tst_owner, ram_frames, id_out);
    if (e != 0) {
        dev_free(tst.g);
        tst.g = NULL;
    }
    return e;
}

u32 lkl_dev_balloon_test_corrupt(void)
{
    return tst.corrupt;
}

/* HALT: stop new GETs and report the loans still out (what ps5_ram_balloon_quiesce_begin / lent_count do on the console). */
u32 lkl_dev_balloon_test_quiesce(void)
{
    struct dev_balloon *b = balloons;
    u32 lent;

    if (b == NULL || tst.g == NULL)
        return 0;
    dev_ops->mutex_lock(b->lock);
    tst.bt.draining = 1;
    lent = tst.bt.lent;
    dev_ops->mutex_unlock(b->lock);
    return lent;
}

u32 lkl_dev_balloon_test_verified(void)
{
    return tst.verified;
}

static void tst_free(void)
{
    if (tst.g != NULL) {
        dev_free(tst.g);
        tst.g = NULL;
    }
}
#else
static void tst_free(void) {}
#endif
