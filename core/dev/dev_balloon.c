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

static void balloon_worker(void *arg)
{
    struct dev_balloon *b = arg;
    for (;;) {
        struct dev_vreq *req;
        u32 seq;
        int ret;
        u64 blocked = ~0ull;
        dev_ops->mutex_lock(b->lock);
        if (b->stopping) {
            dev_ops->mutex_unlock(b->lock);
            break;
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
        dev_ops->mutex_unlock(b->lock);
        (void)lkl_host_wait_ms_teardown(&b->wake, seq, 60000);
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
        if (balloon_stats_read(b, req) != 0)
            dev_virtio_req_complete(req, 0);
        else
            b->stats = req; /* Linux refreshes this buffer after next target change. */
        dev_ops->mutex_unlock(b->lock);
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
     * deflation cannot wait for an unrelated live GPU BO to retire. Ordinary
     * deflate remains asynchronous and waits for gpud QUERY/PUT; GPU GET is
     * capability-gated until a bounded native recall path is proven. */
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
    case LKL_BALLOON_TARGET:
        if (a->target_pages > b->ram_frames) {
            e = LKL_EINVAL;
            break;
        }
        if (b->config[0] != (u32)a->target_pages) {
            __atomic_store_n(&b->config[0], (u32)a->target_pages, __ATOMIC_RELEASE);
            dev_virtio_config_changed(&b->dev);
            if (b->stats) {
                struct dev_vreq *req = b->stats;
                b->stats = NULL;
                dev_virtio_req_complete(req, 0);
            }
        }
        break;
    case LKL_BALLOON_GET:
#if !LKL_CORE_TEST
        /* The native GPU alias and retirement capability has not passed its
         * console gate. Linux may inflate, but no GPU mapping receives RAM. */
        e = LKL_ENOTSUP;
        break;
#endif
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

void dev_balloon_fini(void)
{
    struct dev_balloon *b;
    while ((b = balloons) != NULL) {
        balloons = b->next;
        dev_virtio_cleanup(&b->dev);
    }
}
