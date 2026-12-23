/* Stock virtio-balloon: Linux PFNs are 4 KiB, owner loans are 16 KiB. */
#include "dev_internal.h"
#include "lkl_balloon.h"
extern int lkl_printf(const char *fmt, ...);

#define BALLOON_QUEUE_INFLATE 0
#define BALLOON_QUEUE_DEFLATE 1
#define BALLOON_QUEUE_STATS   2
#define BALLOON_MAX_PFNS      512u        /* 256 for a stock driver; 512 with F_RUNS (one 2 MiB block per request) */
#define BALLOON_F_RUNS        20u         /* vendor: the guest inflates 2 MiB blocks and may send 512 PFNs (kernel/drivers/virtio/virtio_balloon.c) */
#define BALLOON_F_GTT         21u         /* vendor: the guest's inflation is GPU memory (reclaims, counts as used RAM); see VIRTIO_BALLOON_F_LKL_GTT in the driver */
#define BALLOON_F_KEEP        22u         /* vendor: a deflate carries a writable bitmap in which the device names the lent PFNs; the driver keeps those and takes others (required) */
#define BALLOON_KEPT_BYTES    (BALLOON_MAX_PFNS / 8u)
#define BALLOON_F_STATS_VQ    1u
#define BALLOON_STATS_MAX    32u
#define BALLOON_STAT_BYTES   10u   /* virtio_balloon_stat: le16 tag, le64 value */
/* virtio_balloon_stat tags the guest-pressure policy reads (include/uapi/linux/virtio_balloon.h); values are bytes except the counts. */
#define BALLOON_S_SWAP_IN     0u   /* bytes swapped in (pages_to_bytes of pswpin) */
#define BALLOON_S_MEMTOT      5u
#define BALLOON_S_AVAIL       6u
#define BALLOON_S_OOM_KILL   10u
#define BALLOON_S_REFAULT    16u  /* vendor (kernel/drivers/virtio/virtio_balloon.c): page-cache refaults, a page count */
#define BALLOON_S_PSI_FULL   19u /* vendor: PSI memory "full" avg10, hundredths of a percent */
#define BALLOON_S_DISK_SWAPIN 18u /* vendor: bytes swapped in from a swap disk or file (a driver without it: BALLOON_S_SWAP_IN, which counts zram's decompressions too) */
/* The headroom the guest driver keeps while it inflates (kernel/drivers/virtio/virtio_balloon.c LKL_GTT_FLOOR_*): MemAvailable never goes under the larger of 384 MiB and 10 % of MemTotal, and free swap
 * never under it either.  The driver enforces it (it reclaims to get back above it, and takes nothing it cannot take above it); the core only uses it to say how much more the guest can give (QUERY's
 * room_pages), with at most 1/BALLOON_ROOM_SWAP_DIV of MemTotal counted from swap. */
#define BALLOON_GTT_FLOOR_PCT 10u
#define BALLOON_GTT_FLOOR_MIN_BYTES (384ull << 20)
/* THE ARBITER (docs/PS5_GPU_BALLOON.md): guest RAM and GPU memory are one memory, Linux owns it, and this is the only place that decides what the GPU borrows.  gpud
 * says what the GPU needs (TARGET: what is on loan, what waiting buffers need, and its small reserve); the core keeps it, up to BALLOON_MAX_PCT of guest RAM, unless the
 * guest is in distress.  The guest's headroom is the driver's business (it never takes MemAvailable under its floor, and reclaims to get back above it).  Distress is
 * the guest losing a process (an OOM kill), MemAvailable under BALLOON_AVAIL_MIN (something is taking memory faster than reclaim gives it back), or the guest waiting on
 * its disk for its own pages: swap-ins from disk at BALLOON_THRASH_PAGES_S, or page-cache refaults at BALLOON_REFAULT_PAGES_S, over at least
 * BALLOON_THRASH_WINDOW_MS, or time lost: every task stalled on memory for BALLOON_PSI_FULL of the last 10 s.  In distress, and for BALLOON_THRASH_HOLD_MS after,
 * everything that is not on loan goes back and no raise is accepted.
 * The other side of the ledger is the console's own pool (host op host_pool_headroom: free + cached - reserve): every loan costs the host kernel map entries, and at
 * headroom 0 every call goes into vm_wait (the console freezes).  Under BALLOON_POOL_HEADROOM_PAGES nothing new is inflated or lent; returning guest pages would free
 * none of it. */
/* 25 % is a backstop the console has not reached (its guest samples peak at 13 % while thrashing; the swap-in and refault rates are what act there).  At 10 % the
 * balloon's own reclaim trips it in the VM's overcommit proof (core-balloon-gpu.py), so a lower value needs that time told apart first. */
#define BALLOON_PSI_FULL         2500u    /* 25 %, in hundredths */
/* 694 pages over the reserve is free + cached 900, the kernel's v_free_min (899).  pf273/pf276/pf282 trail lines (2201): the rule would have refused at 0.4 / 6.8 / 0 %
 * of them, and at 0 / 1.35 / 0 % where the pool did not then reach the reserve in the next interval. */
#define BALLOON_POOL_HEADROOM_PAGES 694
#define BALLOON_MAX_PCT          60u      /* 2 GiB of VRAM on a 12 GiB console is a guest of ~8.5 GiB that gives the GPU ~3.9 GiB (46 %); the movable zone is this large (boot.c) */
#define BALLOON_AVAIL_PCT        3u
#define BALLOON_AVAIL_MIN_BYTES  (128ull << 20)
#define BALLOON_THRASH_PAGES_S   256u     /* 1 MiB/s */
#define BALLOON_REFAULT_PAGES_S  2048u
#ifndef BALLOON_THRASH_WINDOW_MS
#define BALLOON_THRASH_WINDOW_MS 1000u
#endif
#ifndef BALLOON_THRASH_HOLD_MS
#define BALLOON_THRASH_HOLD_MS   5000u
#endif
#ifndef BALLOON_STALE_STATS_MS
#define BALLOON_STALE_STATS_MS   5000u    /* a snapshot older than this no longer says how the guest is */
#endif
#ifndef BALLOON_TICK_MS
#define BALLOON_TICK_MS          250u     /* host tests build with a shorter tick (tests/core_balloon_host.py) */
#endif

struct dev_balloon {
    struct dev_vdev dev;
    struct lkl_balloon_owner owner;
    void *lock;
    lkl_thread_t worker;
    u32 wake, stopping;
    u32 config[2];             /* num_pages (device), actual (driver) */
    u64 ram_frames;
    struct dev_vreq *stats;
    u64 stat_values[BALLOON_STATS_MAX];
    u32 stat_seen;
    u32 stats_fresh;           /* a snapshot arrived that the worker has not judged yet */
    u32 oom_valid;
    u64 oom_seen;
    u64 last_tick_ns;
    u64 stat_ns;               /* when the last snapshot arrived (0: no clock) */
    u64 swapin_seen, refault_seen, window_ns;    /* the disk-wait window: both counters (bytes, pages) at its start */
    u64 distress_until_ns;
    u32 distress_events;
    u32 inflate_refused;
    struct dev_balloon *next;
};
static struct dev_balloon *balloons;

/* F_LKL_KEEP is required: a driver without it would release pages the device reports as lent. */
static int balloon_check_features(struct dev_vdev *dev)
{
    return (dev->driver_features & ~dev->device_features) || !(dev->driver_features & (1ull << BALLOON_F_KEEP)) ? -LKL_EINVAL : 0;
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
 * device-readable u32 PFNs; a deflate adds one device-writable bitmap (F_LKL_KEEP) in which bit i says that PFN i is lent and stays in the balloon.
 * The other pages of the same request are released: a deflate never waits for a loan.  `*written` = the bytes put into the bitmap. */
static int balloon_pages(struct dev_balloon *b, struct dev_vreq *req, int inflate, u32 *written)
{
    u32 pfn[BALLOON_MAX_PFNS], n = 0, i, j;
    u8 kept[BALLOON_KEPT_BYTES] = {0};
    const struct dev_iovec *answer = NULL;
    u64 index;

    if (req->buf_count > DEV_VIRTIO_REQ_MAX_BUFS)
        return -1;
    for (i = 0; i < req->buf_count; i++) {
        const struct dev_iovec *v = &req->buf[i];

        if (req->buf_write[i]) {
            if (inflate || answer != NULL || i + 1 != req->buf_count)
                return -1;
            answer = v;
            continue;
        }
        if (v->iov_len % sizeof(u32) || v->iov_len > sizeof(pfn) - n * sizeof(u32))
            return -1;
        dev_memcpy(&pfn[n], v->iov_base, v->iov_len);
        n += (u32)(v->iov_len / sizeof(u32));
    }
    if (n == 0 || (!inflate && (answer == NULL || answer->iov_len < (n + 7u) / 8u)))
        return -1;
    for (i = 0; i < n; i++) {
        if (!balloon_pfn(b, pfn[i], &index))
            return -1;
        for (j = 0; j < i; j++)
            if (pfn[i] == pfn[j])
                return -1;
        int status = b->owner.check(b->owner.ctx, index, inflate);
        if (status == LKL_EBUSY && !inflate)
            kept[i / 8u] |= (u8)(1u << (i % 8u));
        else if (status != 0)
            return -1;
    }
    for (i = 0; i < n; i++) {
        if (kept[i / 8u] & (1u << (i % 8u)))
            continue;
        (void)balloon_pfn(b, pfn[i], &index);
        if (b->owner.page(b->owner.ctx, index, inflate) != 0) {
            /* The owner failed after preflight. Undo only the pages this
             * request changed; never lend a partially inflated group. */
            while (i--) {
                if (kept[i / 8u] & (1u << (i % 8u)))
                    continue;
                (void)balloon_pfn(b, pfn[i], &index);
                (void)b->owner.page(b->owner.ctx, index, !inflate);
            }
            return -1;
        }
    }
    if (answer != NULL) {
        *written = (n + 7u) / 8u;
        dev_memcpy(answer->iov_base, kept, *written);
    }
    return 0;
}

static void balloon_signal(struct dev_balloon *b)
{
    __atomic_add_fetch(&b->wake, 1u, __ATOMIC_SEQ_CST);
    lkl_host_wake(&b->wake);
}

/* ---- the two threads of the balloon -------------------------------------------------------------------------------------------------------------------------
 * gpud's policy thread sets the target (LKL_BALLOON_TARGET).  This worker asks the guest for a fresh statistics snapshot every BALLOON_TICK_MS while the balloon is in
 * use, and takes back what is not on loan when a snapshot shows distress (above). */

/* Complete the held snapshot: the driver posts a fresh one. */
static void balloon_stats_kick_locked(struct dev_balloon *b)
{
    struct dev_vreq *req = b->stats;

    if (req != NULL) {
        b->stats = NULL;
        dev_virtio_req_complete(req, 0);
    }
}

static void balloon_set_target_locked(struct dev_balloon *b, u32 want)
{
    if (b->config[0] == want)
        return;
    __atomic_store_n(&b->config[0], want, __ATOMIC_RELEASE);
    dev_virtio_config_changed(&b->dev);
    balloon_stats_kick_locked(b);
}

static int balloon_stat_get(const struct dev_balloon *b, u32 tag, u64 *value)
{
    if (!(b->stat_seen & (1u << tag)))
        return 0;
    *value = b->stat_values[tag];
    return 1;
}

static int balloon_distressed(const struct dev_balloon *b)
{
    return b->distress_until_ns != 0 && dev_ops->time != NULL && dev_ops->time() < b->distress_until_ns;
}

static int balloon_host_pool_low(void)
{
    long headroom;

    return dev_ops->host_pool_headroom != NULL && dev_ops->host_pool_headroom(&headroom) == 0 && headroom < BALLOON_POOL_HEADROOM_PAGES;
}

/* A new snapshot: judge the guest, and take back everything not on loan if it is in distress. */
static void balloon_judge_locked(struct dev_balloon *b)
{
    u64 avail, total, oom = 0, swapin = 0, refault = 0, stalled = 0, min_avail, now, dt;
    int distress = 0;

    if (dev_ops->time == NULL || !balloon_stat_get(b, BALLOON_S_MEMTOT, &total) || !balloon_stat_get(b, BALLOON_S_AVAIL, &avail))
        return;
    now = dev_ops->time();
    if (balloon_stat_get(b, BALLOON_S_OOM_KILL, &oom)) {
        distress |= b->oom_valid && oom > b->oom_seen;
        b->oom_seen = oom;
        b->oom_valid = 1;
    }
    min_avail = total / 100u * BALLOON_AVAIL_PCT;
    if (min_avail < BALLOON_AVAIL_MIN_BYTES)
        min_avail = BALLOON_AVAIL_MIN_BYTES;
    distress |= avail < min_avail;
    (void)balloon_stat_get(b, BALLOON_S_PSI_FULL, &stalled);
    distress |= stalled >= BALLOON_PSI_FULL;
    (void)balloon_stat_get(b, BALLOON_S_SWAP_IN, &swapin);
    (void)balloon_stat_get(b, BALLOON_S_DISK_SWAPIN, &swapin);      /* the disk's share where the driver tells it apart (zram's swap-ins are no disk wait) */
    (void)balloon_stat_get(b, BALLOON_S_REFAULT, &refault);
    dt = now - b->window_ns;
    if (b->window_ns == 0 || dt >= (u64)BALLOON_THRASH_WINDOW_MS * 1000000ull) {
        if (b->window_ns != 0) {
            distress |= swapin > b->swapin_seen && (swapin - b->swapin_seen) / 4096u * 1000000000ull / dt >= BALLOON_THRASH_PAGES_S;
            distress |= refault > b->refault_seen && (refault - b->refault_seen) * 1000000000ull / dt >= BALLOON_REFAULT_PAGES_S;
        }
        b->swapin_seen = swapin;
        b->refault_seen = refault;
        b->window_ns = now;
    }
    if (distress) {
        if (!balloon_distressed(b))
            b->distress_events++;
        b->distress_until_ns = now + (u64)BALLOON_THRASH_HOLD_MS * 1000000ull;
    }
    if (balloon_distressed(b)) {
        const u64 floor = b->owner.floor != NULL ? b->owner.floor(b->owner.ctx) : 0;

        if (__atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE) > floor)
            balloon_set_target_locked(b, (u32)floor);
    }
}

/* QUERY's room_pages: the pages the balloon could still grow by without making the guest swap: what it has above the driver's floor, within the cap (swap is not
 * memory: what only swapping could free is not promised to anyone).  UINT64_MAX without a current snapshot. */
static u64 balloon_room_locked(const struct dev_balloon *b)
{
    const u64 cap = b->ram_frames * BALLOON_MAX_PCT / 100u;
    const u32 actual = __atomic_load_n(&b->config[1], __ATOMIC_ACQUIRE);
    u64 avail, total, floor, room;

    if (!balloon_stat_get(b, BALLOON_S_MEMTOT, &total) || !balloon_stat_get(b, BALLOON_S_AVAIL, &avail) ||
        (b->stat_ns != 0 && dev_ops->time != NULL && dev_ops->time() - b->stat_ns > BALLOON_STALE_STATS_MS * 1000000ull))
        return ~0ull;
    floor = total / 100u * BALLOON_GTT_FLOOR_PCT;
    if (floor < BALLOON_GTT_FLOOR_MIN_BYTES)
        floor = BALLOON_GTT_FLOOR_MIN_BYTES;
    room = (avail > floor ? avail - floor : 0) / 4096u;
    if (balloon_distressed(b) || balloon_host_pool_low() || cap <= actual)
        return 0;
    return room < cap - actual ? room : cap - actual;
}

/* Ask for a fresh snapshot: it arrives through balloon_enqueue. */
static void balloon_tick_locked(struct dev_balloon *b)
{
    struct dev_vreq *req = b->stats;

    if (req != NULL && (__atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE) != 0 ||
                        __atomic_load_n(&b->config[1], __ATOMIC_ACQUIRE) != 0)) {
        b->stats = NULL;
        dev_virtio_req_complete(req, 0);
    }
}

static void balloon_worker(void *arg)
{
    struct dev_balloon *b = arg;
    int tick = 0;
    for (;;) {
        u32 seq, wait_ms;
        int ret;
        dev_ops->mutex_lock(b->lock);
        if (b->stopping) {
            dev_ops->mutex_unlock(b->lock);
            break;
        }
        if (b->stats_fresh) {
            b->stats_fresh = 0;
            balloon_judge_locked(b);
        }
        if (tick) {
            tick = 0;
            balloon_tick_locked(b);
        }
        seq = __atomic_load_n(&b->wake, __ATOMIC_ACQUIRE);
        wait_ms = (__atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE) != 0 ||
                   __atomic_load_n(&b->config[1], __ATOMIC_ACQUIRE) != 0) ? BALLOON_TICK_MS : 60000u;
        dev_ops->mutex_unlock(b->lock);
        ret = lkl_host_wait_ms_teardown(&b->wake, seq, wait_ms);
        /* A tick is BALLOON_TICK_MS of the clock, not "a wait that timed out": the guest's own traffic (a stats snapshot, its `actual`) wakes this thread more
         * often than that while an inflation is moving, and then no wait would ever time out. */
        if (dev_ops->time != NULL) {
            const u64 now = dev_ops->time();

            tick = now - b->last_tick_ns >= (u64)BALLOON_TICK_MS * 1000000ull;
            if (tick)
                b->last_tick_ns = now;
        } else {
            tick = ret == 2;
        }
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
            b->stat_ns = dev_ops->time != NULL ? dev_ops->time() : 0;
            dev_ops->mutex_unlock(b->lock);
            balloon_signal(b);  /* the worker judges the guest's memory (guest pressure) */
        }
        return 0;
    }
    {
        const int inflate = q == BALLOON_QUEUE_INFLATE;
        u32 written = 0;

        dev_ops->mutex_lock(b->lock);
        if (balloon_pages(b, req, inflate, &written) != 0) {
            if (inflate && b->inflate_refused++ == 0)
                lkl_printf("core: balloon inflate refused (invalid PFN or owner failure)\n");
        }
        dev_virtio_req_complete(req, written);
        dev_ops->mutex_unlock(b->lock);
    }
    return 0;
}

static void balloon_reset(struct dev_vdev *dev)
{
    struct dev_balloon *b = (struct dev_balloon *)dev;
    dev_ops->mutex_lock(b->lock);
    /* The transport has invalidated the held head; never complete into old rings.
     * Inflated pages survive a driver reset until Linux explicitly deflates. */
    b->stats = NULL;
    b->stat_seen = 0;
    b->stats_fresh = 0;
    b->oom_valid = 0;
    b->window_ns = 0;
    b->distress_until_ns = 0;
    dev_ops->mutex_unlock(b->lock);
    balloon_signal(b);
}

static void balloon_shutdown(struct dev_vdev *dev)
{
    struct dev_balloon *b = (struct dev_balloon *)dev;
    dev_ops->mutex_lock(b->lock);
    b->stopping = 1;
    b->stats = NULL;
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
    b->dev.device_id = DEV_VIRTIO_ID_BALLOON;
    /* Never advertise VIRTIO_BALLOON_F_DEFLATE_ON_OOM: an OOM-time guest
     * deflation cannot wait for an unrelated live GPU BO to retire.  A deflate
     * gives back what is not lent (F_LKL_KEEP); the guest's own protection is
     * the pressure policy of balloon_worker. */
    b->dev.device_features = (1ull << BALLOON_F_STATS_VQ) | (1ull << BALLOON_F_RUNS) | (1ull << BALLOON_F_GTT) | (1ull << BALLOON_F_KEEP);
    b->dev.config_data = b->config;
    b->dev.config_len = sizeof(b->config);
    b->dev.ops = &balloon_ops;
    b->dev.async = 1;
    b->dev.release = balloon_release;
    b->worker = dev_thread_create(balloon_worker, b);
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
    int e = 0, have_runs = 0;
    u64 run_groups = 0, runs_longest = 0, runs_ready = 0;
    if (!b)
        return LKL_ENXIO;
    if (!b->owner.bound(b->owner.ctx, td))
        return LKL_EPERM;
    dev_ops->mutex_lock(b->lock);
    if (b->stopping) {
        e = LKL_ENXIO;
    } else switch (a->cmd) {
    case LKL_BALLOON_TARGET: {
        /* The GPU asks; a shrink never goes under the pages on loan (the owner's floor), a guest in distress gives nothing more (balloon_judge_locked), and a console
         * short of its own pages grows nothing. */
        const u64 cap = b->ram_frames * BALLOON_MAX_PCT / 100u;
        const u64 floor = b->owner.floor != NULL ? b->owner.floor(b->owner.ctx) : 0;
        u64 want = a->target_pages < cap ? a->target_pages : cap;

        if (balloon_distressed(b) || want < floor)
            want = floor;
        else if (balloon_host_pool_low() && want > __atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE))
            want = __atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE) > floor ? __atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE) : floor;
        balloon_set_target_locked(b, (u32)want);
        balloon_signal(b);        /* the worker's wait depends on the target: an idle balloon sleeps a minute, a raised one ticks */
        break;
    }
    case LKL_BALLOON_GET:
        e = balloon_host_pool_low() ? LKL_EBUSY : b->owner.get(b->owner.ctx, a->guest_off, &a->guest_off,
                                                               &a->epoch, &a->sdk_offset, &a->pa);
        break;
    case LKL_BALLOON_PUT:
        e = b->owner.put(b->owner.ctx, a->guest_off, a->epoch);
        break;
    case LKL_BALLOON_GET_RUN: {
        u64 groups = a->target_pages;

        if (b->owner.get_run == NULL) {
            e = LKL_EINVAL;
            break;
        }
        e = balloon_host_pool_low() ? LKL_EBUSY : b->owner.get_run(b->owner.ctx, groups, &a->guest_off, &a->epoch, &a->sdk_offset, &a->pa);
        run_groups = e == 0 ? groups : 0;
        break;
    }
    case LKL_BALLOON_PUT_RUN:
        if (b->owner.put_run == NULL) {
            e = LKL_EINVAL;
            break;
        }
        e = b->owner.put_run(b->owner.ctx, a->guest_off, a->target_pages, a->epoch);
        break;
    case LKL_BALLOON_RUNS:
        if (b->owner.runs == NULL) {
            e = LKL_EINVAL;
            break;
        }
        b->owner.runs(b->owner.ctx, &runs_longest, &runs_ready);
        have_runs = 1;
        break;
    case LKL_BALLOON_QUERY:
        break;
    default:
        e = LKL_EINVAL;
        break;
    }
    a->target_pages = __atomic_load_n(&b->config[0], __ATOMIC_ACQUIRE);
    a->actual_pages = __atomic_load_n(&b->config[1], __ATOMIC_ACQUIRE);
    /* An idle balloon does not tick, so nothing would refresh the snapshot and room_pages would stay unknown: the owner's polling asks the driver for the next one. */
    if (b->stat_ns != 0 && dev_ops->time != NULL && dev_ops->time() - b->stat_ns > BALLOON_STALE_STATS_MS / 4u * 1000000ull) {
        balloon_stats_kick_locked(b);
    }
    a->room_pages = balloon_room_locked(b);
    if (have_runs) {                           /* RUNS answers in groups, in the two count fields */
        a->target_pages = runs_longest;
        a->actual_pages = runs_ready;
    } else if (run_groups != 0) {
        a->actual_pages = run_groups;
    }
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
u32 lkl_dev_balloon_distress_events(void)
{
    struct dev_balloon *b = balloons;
    u32 count;

    if (!b)
        return 0;
    dev_ops->mutex_lock(b->lock);
    count = b->distress_events;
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
    if (tst.bt.g[at].pinned)
        return LKL_EBUSY;
    for (k = 0; k < BT_GROUP_PAGES; k++) {
        tst_verify(at * BT_GROUP_PAGES + k, epoch);
        tst_fill(at * BT_GROUP_PAGES + k, 0);
    }
    k = (u32)bt_put(&tst.bt, at, epoch);
    return k == 0 ? 0 : k == BT_E_BUSY ? LKL_EBUSY : LKL_EINVAL;
}

static int tst_bound(void *ctx, void *td)
{
    (void)ctx;
    (void)td;
    return 1;
}

/* `lkl_balloon_test=nofloor`: the owner reports no floor, so the host can shrink the balloon below the pages on loan: the guest keeps those and gives the rest. */
static int tst_no_floor;

static u64 tst_floor(void *ctx)
{
    (void)ctx;
    return tst_no_floor ? 0 : bt_floor(&tst.bt);
}

static int tst_get_run(void *ctx, u64 groups, u64 *off, u64 *epoch, u64 *sdk, u64 *pa)
{
    u64 first = 0;
    u32 k;

    (void)ctx;
    if (groups == 0 || groups > 0xffffffffu)
        return LKL_EINVAL;
    if (bt_find_run(&tst.bt, (u32)groups, NULL, NULL, &first) != 0)
        return LKL_EBUSY;
    *epoch = bt_lend_run(&tst.bt, first, (u32)groups);
    for (k = 0; k < groups * BT_GROUP_PAGES; k++) {
        tst_verify(first * BT_GROUP_PAGES + k, 0);
        tst_fill(first * BT_GROUP_PAGES + k, *epoch);
    }
    *off = first << 14;
    *sdk = 0x100000000ull + (first << 14);
    *pa = 0x200000000ull + (first << 14);
    return 0;
}

static int tst_put_run(void *ctx, u64 off, u64 groups, u64 epoch)
{
    const u64 first = off >> 14;
    u64 k;

    (void)ctx;
    if ((off & 0x3fffull) != 0 || groups == 0 || groups > 0xffffffffu || bt_run_check(&tst.bt, first, (u32)groups, epoch) != 0)
        return LKL_EINVAL;
    for (k = 0; k < groups; k++) {
        u32 j;

        if (tst.bt.g[first + k].pinned)
            return LKL_EBUSY;
        for (j = 0; j < BT_GROUP_PAGES; j++) {
            tst_verify((first + k) * BT_GROUP_PAGES + j, epoch);
            tst_fill((first + k) * BT_GROUP_PAGES + j, 0);
        }
    }
    return bt_put_run(&tst.bt, first, (u32)groups, epoch) == 0 ? 0 : LKL_EINVAL;
}

static void tst_runs(void *ctx, u64 *longest, u64 *ready)
{
    u32 l = 0, r = 0;

    (void)ctx;
    bt_runs(&tst.bt, &l, &r);
    *longest = l;
    *ready = r;
}

static const struct lkl_balloon_owner tst_owner = {
    .check = tst_check, .page = tst_page, .get = tst_get, .put = tst_put, .bound = tst_bound, .floor = tst_floor,
    .get_run = tst_get_run, .put_run = tst_put_run, .runs = tst_runs,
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

/* A stand-in for an export of a run's mapping (the PS5 core pins on DMEMPOOL EXPORT_BO): pin / unpin the groups [off, off + groups * 16 KiB). */
int lkl_dev_balloon_test_pin(u64 off, u32 groups, int pin)
{
    struct dev_balloon *b = balloons;
    int e = LKL_EINVAL;

    if (b == NULL || tst.g == NULL)
        return LKL_ENXIO;
    dev_ops->mutex_lock(b->lock);
    if (pin)
        e = bt_pin_range(&tst.bt, off >> 14, groups) == 0 ? 0 : LKL_EBUSY;
    else {
        bt_unpin_range(&tst.bt, off >> 14, groups);
        e = 0;
    }
    dev_ops->mutex_unlock(b->lock);
    return e;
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
