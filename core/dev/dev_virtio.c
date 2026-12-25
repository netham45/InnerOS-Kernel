/*
 * dev_virtio.c - virtio-mmio (version 2, split ring, EVENT_IDX) device
 * transport.  Ported from LKL tools/lkl/lib/virtio.c with the host layer
 * replaced:
 *   - no pthreads: the block device's completions come from I/O worker
 *     kthreads, serialized per queue by a host mutex (used_lock);
 *   - the interrupt is never raised from the completing thread: it sets
 *     int_status and lkl_host_irq_raise()s the device's source, whose owning
 *     IRQ pump delivers it on any eligible free guest CPU;
 *   - guest-supplied ring and descriptor addresses are validated against the
 *     LKL RAM window (a bad one is a core bug: host panic op -> DEAD), because
 *     the addresses become kernel pointers handed to BSD I/O.
 * Little-endian host and guest: the le*toh/htole* conversions are identities.
 * The queue/feature/status/ring logic is transport independent and also drives the virtio-PCI register file of dev_vpci.c (dev_virtio_features_*,
 * dev_virtio_status_set, dev_virtio_reset, dev_virtio_queue_get/set, dev_virtio_setup_pci); the mmio register file below is unchanged by that.
 */
#include "dev_vq_watch.h"
#include "dev_internal.h"
#if defined(LKL_SMP) && (LKL_CORE_TEST || defined(LKL_PROF_DETAIL))
#include "host_ops_decl.h"
#endif
#include "lkl_ft.h"
#include "lkl_mw.h"
#ifndef LKL_PF
#define LKL_PF 0
#endif
#include "dev_gpu.h"

int  lkl_get_free_irq(const char *user);
void lkl_put_irq(int irq, const char *user);
int  lkl_is_running(void);
int  lkl_trigger_irq(int irq);

#define VIRTIO_DEV_MAGIC            0x74726976u
#define VIRTIO_DEV_VERSION          2u

#define MMIO_MAGIC_VALUE            0x000
#define MMIO_VERSION                0x004
#define MMIO_DEVICE_ID              0x008
#define MMIO_VENDOR_ID              0x00c
#define MMIO_DEVICE_FEATURES        0x010
#define MMIO_DEVICE_FEATURES_SEL    0x014
#define MMIO_DRIVER_FEATURES        0x020
#define MMIO_DRIVER_FEATURES_SEL    0x024
#define MMIO_QUEUE_SEL              0x030
#define MMIO_QUEUE_NUM_MAX          0x034
#define MMIO_QUEUE_NUM              0x038
#define MMIO_QUEUE_READY            0x044
#define MMIO_QUEUE_NOTIFY           0x050
#define MMIO_INTERRUPT_STATUS       0x060
#define MMIO_INTERRUPT_ACK          0x064
#define MMIO_STATUS                 0x070
#define MMIO_QUEUE_DESC_LOW         0x080
#define MMIO_QUEUE_DESC_HIGH        0x084
#define MMIO_QUEUE_AVAIL_LOW        0x090
#define MMIO_QUEUE_AVAIL_HIGH       0x094
#define MMIO_QUEUE_USED_LOW         0x0a0
#define MMIO_QUEUE_USED_HIGH        0x0a4
#define MMIO_CONFIG_GENERATION      0x0fc
#define MMIO_SHM_SEL                0x0ac
#define MMIO_SHM_LEN_LOW            0x0b0
#define MMIO_SHM_LEN_HIGH           0x0b4
#define MMIO_SHM_BASE_LOW           0x0b8
#define MMIO_SHM_BASE_HIGH          0x0bc
#define MMIO_CONFIG                 0x100
#define MMIO_INT_VRING              0x01u
#define MMIO_INT_CONFIG             0x02u

#define F_VERSION_1                 32
#define F_RING_EVENT_IDX            29
#define S_FEATURES_OK               8u

#define VRING_DESC_F_NEXT           1u
#define VRING_DESC_F_WRITE          2u
#define VRING_DESC_F_INDIRECT       4u

struct vring_desc {
    u64 addr;
    u32 len;
    u16 flags;
    u16 next;
};
struct vring_avail {
    u16 flags;
    u16 idx;
    u16 ring[];                 /* num entries, then used_event */
};
struct vring_used_elem {
    u32 id;
    u32 len;
};
struct vring_used {
    u16 flags;
    u16 idx;
    struct vring_used_elem ring[];   /* num entries, then avail_event */
};

struct dev_vq {
    u32 num_max, num, ready;
    u64 desc_addr, avail_addr, used_addr;
    struct vring_desc *desc;
    struct vring_avail *avail;
    struct vring_used *used;
    u16 last_avail_idx;
    u16 last_used_idx_signaled;
    void *used_lock;            /* host mutex: asynchronous (worker) completions */
#ifdef LKL_SMP
    void *process_lock;         /* serialize guest kicks on the same split ring */
#endif
    struct dev_vreq_item *pending;
};

struct dev_vreq_item {
    struct dev_vreq req;
    struct dev_vdev *dev;
    struct dev_vq *q;
    u16 idx;
    u16 head;
    u16 first;
#if LKL_PF
    u64 pf_job, pf_metadata_window;
#endif
    struct vring_desc *chain;
    struct vring_desc *tail;
};

#define DEV_CONTAINER_OF(ptr, type, member) \
    ((type *)((char *)(ptr) - __builtin_offsetof(type, member)))

static struct dev_vdev *dev_list;
static u32 nboot_devs;

#if LKL_PF
/* One GPU PCI function; the existing IRQ latch lock serializes its epoch. */
static u64 pf_gpu_irq_start;
static u64 pf_next_gpu_job;

static u64
pf_vq_key(const struct dev_vreq_item *item)
{
    return gpu_pf_pair((u32)(item->q - item->dev->queue), (u32)item->idx << 16 | item->head);
}

u64
dev_virtio_pf_job(const struct dev_vreq *req, u64 *vq_key, u64 *metadata_window)
{
    const struct dev_vreq_item *item = DEV_CONTAINER_OF(req, const struct dev_vreq_item, req);

    *vq_key = pf_vq_key(item);
    if (metadata_window != NULL)
        *metadata_window = item->pf_metadata_window;
    return item->pf_job;
}

static void
pf_irq_ack(struct dev_vdev *dev, u32 old, u32 bits)
{
    if (dev->device_id == DEV_VIRTIO_ID_GPU) {
        u64 start = __atomic_exchange_n(&pf_gpu_irq_start, 0, __ATOMIC_RELAXED);

        GPU_PF_SPAN(GPU_IRQ_ACK, start, (u32)__atomic_load_n(&dev->irq, __ATOMIC_RELAXED), old, bits);
    }
}
#endif
#define VIRTIO_PANIC() dev_ops->panic()

/* ---- ring helpers ----------------------------------------------------------- */

/* The rings are shared with the guest driver (another thread / another CPU): every index and event word is accessed with the matching atomic
 * order, not just volatile + a fence, so the happens-before edges the protocol relies on exist for the compiler and for TSAN as well:
 * the driver publishes avail->idx with release and we read it with acquire; we publish used->idx with release (after the used entry, the
 * request's status byte and its data) and the driver reads it with acquire.  Same code on x86 (plain loads/stores); only reordering is blocked. */
typedef u16 __attribute__((__may_alias__)) au16;
static inline u16 get_used_event(struct dev_vq *q) { return __atomic_load_n((au16 *)&q->avail->ring[q->num], __ATOMIC_RELAXED); }
static inline void set_avail_event(struct dev_vq *q, u16 v)
{
    __atomic_store_n((au16 *)&q->used->ring[q->num], v, __ATOMIC_RELAXED);
}
static inline u16 get_used_idx(struct dev_vq *q) { return __atomic_load_n((au16 *)&q->used->idx, __ATOMIC_ACQUIRE); }
static inline u16 get_avail_idx(struct dev_vq *q) { return __atomic_load_n((au16 *)&q->avail->idx, __ATOMIC_ACQUIRE); }
/* q->last_avail_idx is advanced by the queue processor (reserving the head before the job is published) and read by the completing worker (the
 * "driver has no buffer left" test): a plain u16 shared between those threads.  Relaxed is enough: the value is a hint re-checked against
 * the avail index, and the reservation is ordered before the job by the device's own lock. */
#define LAST_AVAIL(q) __atomic_load_n(&(q)->last_avail_idx, __ATOMIC_RELAXED)
#define SET_LAST_AVAIL(q, v) __atomic_store_n(&(q)->last_avail_idx, (u16)(v), __ATOMIC_RELAXED)

static inline int
need_event(u16 event_idx, u16 new_idx, u16 old)
{
    return (u16)(new_idx - event_idx - 1) < (u16)(new_idx - old);
}

/* The missed-wake latency site of a device's interrupt (lkl_mw.h): one per device kind. */
static unsigned
irq_site(const struct dev_vdev *dev)
{
    switch (dev->device_id) {
    case DEV_VIRTIO_ID_NET:   return LKL_MW_SITE("irq.ack.net");
    case DEV_VIRTIO_ID_BLOCK: return LKL_MW_SITE("irq.ack.blk");
    case DEV_VIRTIO_ID_GPU:   return LKL_MW_SITE("irq.ack.gpu");
    case DEV_VIRTIO_ID_INPUT: return LKL_MW_SITE("irq.ack.input");
    case 25:                  return LKL_MW_SITE("irq.ack.snd");        /* VIRTIO_ID_SOUND */
    default:                  return LKL_MW_SITE("irq.ack.virtio");
    }
}

static void
latch_irq_bits(struct dev_vdev *dev, u32 bits)
{
#ifdef LKL_SMP
    dev_ops->mutex_lock(dev->irq_lock);
#endif
#if LKL_PF
    if (dev->device_id == DEV_VIRTIO_ID_GPU) {
        u64 t = gpu_pf_stamp();
        u32 old = __atomic_load_n(&dev->int_status, __ATOMIC_RELAXED);

        if (old == 0)
            __atomic_store_n(&pf_gpu_irq_start, t, __ATOMIC_RELAXED);
        if (t)
            GPU_PF_REC(GPU_IRQ_RAISE, t, (u32)__atomic_load_n(&dev->irq, __ATOMIC_RELAXED), bits, old);
    }
#endif
    if (__atomic_load_n(&dev->int_status, __ATOMIC_RELAXED) == 0) {    /* the first raise since the guest's last acknowledgement: the clock of the delivery latency */
        lkl_u64 now = lkl_mw_now();

        __atomic_store_n(&dev->irq_t0, now, __ATOMIC_RELAXED);
        lkl_mw_pend_set(irq_site(dev), now);
    }
    __atomic_fetch_or(&dev->int_status, bits, __ATOMIC_RELEASE);
#ifdef LKL_SMP
    dev_ops->mutex_unlock(dev->irq_lock);
#endif
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static void
deliver_irq_bits(struct dev_vdev *dev, u32 bits)
{
    latch_irq_bits(dev, bits);
    lkl_host_irq_raise(dev->irq_src);
}

static void
deliver_irq(struct dev_vdev *dev)
{
    deliver_irq_bits(dev, MMIO_INT_VRING);
}

/* Completion posted -> interrupt handled: the guest's acknowledgement that leaves nothing latched ends the latency of the raise that latched it (lkl_mw.h latency site per device kind).  A
 * completion whose interrupt the lkl-irq thread or the lease deferred, starved or lost shows here as a latency of the order of whatever finally ran the handler; until then the site's pending
 * view (lkl_mw_pend_set) shows the age of the raise nobody has handled. */
#ifdef LKL_SMP
u32
dev_virtio_irq_ack(struct dev_vdev *dev, u32 bits)
{
    u32 old;
    lkl_u64 t0, now;
    unsigned site;
    dev_ops->mutex_lock(dev->irq_lock);

    old = __atomic_fetch_and(&dev->int_status, ~bits, __ATOMIC_ACQ_REL);
    if ((old & bits) != 0 && (old & ~bits) == 0) {
        GPU_PF_DO(pf_irq_ack(dev, old, bits));
        t0 = __atomic_exchange_n(&dev->irq_t0, 0, __ATOMIC_RELAXED);
        site = irq_site(dev);
        lkl_mw_pend_clear(site);
        now = lkl_mw_now();
        if (t0 != 0 && now >= t0)
            lkl_mw_latency(site, now - t0);
    }
    dev_ops->mutex_unlock(dev->irq_lock);
    return old;
}
#else
void
dev_virtio_irq_acked(struct dev_vdev *dev, u32 old, u32 cleared)
{
    lkl_u64 t0, now;
    unsigned site;

    if ((old & cleared) == 0 || (old & ~cleared) != 0)
        return;
    GPU_PF_DO(pf_irq_ack(dev, old, cleared));
    t0 = __atomic_exchange_n(&dev->irq_t0, 0, __ATOMIC_RELAXED);
    site = irq_site(dev);
    lkl_mw_pend_clear(site);
    now = lkl_mw_now();
    if (t0 == 0 || now < t0)
        return;
    lkl_mw_latency(site, now - t0);
}
#endif

void
dev_virtio_config_changed(struct dev_vdev *dev)
{
    __atomic_add_fetch(&dev->config_gen, 1, __ATOMIC_ACQ_REL);
    deliver_irq_bits(dev, MMIO_INT_CONFIG);
}

/* The lkl-irq dispatch of one device's irq source: lkl_trigger_irq takes the lease and runs the guest's interrupt handler, so this is the lease time one device interrupt costs. */
static void
irq_ft_end(u32 device_id, lkl_u64 t0)
{
    switch (device_id) {
    case DEV_VIRTIO_ID_NET:   LKL_FT_END("irq.net", t0); break;
    case DEV_VIRTIO_ID_BLOCK: LKL_FT_END("irq.blk", t0); break;
    case DEV_VIRTIO_ID_GPU:   LKL_FT_END("irq.gpu", t0); break;
    case DEV_VIRTIO_ID_INPUT: LKL_FT_END("irq.input", t0); break;
    case 25:                  LKL_FT_END("irq.snd", t0); break;      /* VIRTIO_ID_SOUND (VSND_DEVICE_ID) */
    default:                  LKL_FT_END("irq.virtio", t0); break;
    }
}

static void
irq_fire(void *arg)
{
    struct dev_vdev *dev = arg;
    int irq = __atomic_load_n(&dev->irq, __ATOMIC_ACQUIRE);
    lkl_u64 ft0;

    if (dev->transport == DEV_VIRTIO_PCI && irq <= 0)
        return;                         /* the kernel has not bound the PCI function's irq yet (irq_init) */
    ft0 = lkl_ft_tsc();
    {
        GPU_PF_VAR(pf_t, dev->device_id == DEV_VIRTIO_ID_GPU ? gpu_pf_stamp() : 0);

        (void)lkl_trigger_irq(irq);
        GPU_PF_DO(if (dev->device_id == DEV_VIRTIO_ID_GPU)
            GPU_PF_SPAN(GPU_IRQ_DISPATCH, pf_t, (u32)irq, 0, 0));
    }
    irq_ft_end(dev->device_id, ft0);
}

static void
irq_release(void *arg)
{
    struct dev_vdev *dev = arg;

    DEV_ATOMIC_SUB(&dev_stats.nirq_src, 1);
    if (dev->release != NULL)
        dev->release(dev);
}

/* ---- guest memory validation -------------------------------------------------- */

static int
guest_range_ok(u64 addr, u64 len)
{
    u64 base = (u64)lkl_host_ram_base();
    u64 size = (u64)lkl_host_ram_size();

    if (base == 0 || len == 0)
        return 0;
    return addr >= base && addr - base <= size && len <= size - (addr - base);
}

/* ---- completion ------------------------------------------------------------------ */

void
dev_virtio_req_complete(struct dev_vreq *req, u32 len)
{
    struct dev_vreq_item *item = DEV_CONTAINER_OF(req, struct dev_vreq_item, req);
    struct dev_vdev *dev = item->dev;
    struct dev_vq *q = item->q;
    u16 avail_idx = item->idx;
    u16 used_idx, head;
    int async = q->used_lock != NULL;
    int send_irq = 0;
    lkl_u64 ft0 = lkl_ft_tsc();
#if LKL_PF
    const int pf_gpu = dev->device_id == DEV_VIRTIO_ID_GPU;
    const u64 pf_job = pf_gpu ? item->pf_job : 0;
    const u64 pf_key = pf_gpu ? pf_vq_key(item) : 0;
    const u64 pf_lock = pf_gpu && async ? gpu_pf_stamp() : 0;
    u64 pf_used;
#endif

    if (async) {
        dev_ops->mutex_lock(q->used_lock);
        GPU_PF_DO(if (pf_gpu) GPU_PF_SPAN(GPU_VQ_LOCK, pf_lock, pf_key >> 32, pf_job, 2));
    }
    used_idx = get_used_idx(q);
    head = async ? item->head : q->avail->ring[avail_idx & (q->num - 1)];
    q->used->ring[used_idx & (q->num - 1)].id = head;
    q->used->ring[used_idx & (q->num - 1)].len = len;
    used_idx++;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    __atomic_store_n((au16 *)&q->used->idx, used_idx, __ATOMIC_RELEASE);
    /* store used idx; FULL FENCE; load used_event (virtio: virtio_mb() before the device reads used_event).  The fence above only orders the ring
     * element before the index; without one HERE the load of used_event may be satisfied before the index store is visible (x86 store buffer), the
     * device reads a stale used_event and suppresses the interrupt the driver (which published used_event and re-tests used idx) is waiting for. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    GPU_PF_DO(pf_used = pf_gpu ? gpu_pf_stamp() : 0);
    if (!async)
        SET_LAST_AVAIL(q, avail_idx + 1);

    if (dev->device_id == DEV_VIRTIO_ID_BLOCK || dev->device_id == DEV_VIRTIO_ID_NET) {
        /* Consuming all available heads does not mean the driver is out of
         * buffers: other workers may still own them. Honor the driver's
         * EVENT_IDX arm; its recheck pairs with the post-index barrier. */
        send_irq = need_event(get_used_event(q), used_idx, (u16)(used_idx - 1));
    } else if (LAST_AVAIL(q) == get_avail_idx(q) ||
               need_event(get_used_event(q), used_idx, q->last_used_idx_signaled)) {
        q->last_used_idx_signaled = used_idx;
        send_irq = 1;
    }
    if (async)
        dev_ops->mutex_unlock(q->used_lock);
    GPU_PF_DO(if (pf_used) GPU_PF_REC(GPU_JOB_USED, pf_used, pf_job, pf_key,
                  gpu_pf_pair(len, (u32)used_idx | (u32)send_irq << 16)));
    if (send_irq) {
        GPU_PF_VAR(pf_notify, pf_gpu ? gpu_pf_stamp() : 0);

        deliver_irq(dev);
        GPU_PF_DO(if (pf_gpu) GPU_PF_SPAN(GPU_JOB_NOTIFY, pf_notify, pf_job, pf_key,
                          (u32)__atomic_load_n(&dev->irq, __ATOMIC_RELAXED)));
    }
    LKL_FT_END("virtio.complete", ft0);
}

/* One frame spread over several requests of an asynchronous queue: the driver sees all of them or none.  Each is filled to the end, but for the last. */
int
dev_virtio_req_complete_all(struct dev_vreq *const *reqs, u32 n, u32 bytes)
{
    struct dev_vreq_item *item = DEV_CONTAINER_OF(reqs[0], struct dev_vreq_item, req);
    struct dev_vdev *dev = item->dev;
    struct dev_vq *q = item->q;
    u16 old, used_idx;
    u32 i;
    int send_irq;

    dev_ops->mutex_lock(q->used_lock);
    old = used_idx = get_used_idx(q);
    for (i = 0; i < n; i++, used_idx++) {
        u32 len = reqs[i]->total_len < bytes ? reqs[i]->total_len : bytes;

        q->used->ring[used_idx & (q->num - 1)].id = DEV_CONTAINER_OF(reqs[i], struct dev_vreq_item, req)->head;
        q->used->ring[used_idx & (q->num - 1)].len = len;
        bytes -= len;
    }
    __atomic_store_n((au16 *)&q->used->idx, used_idx, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);     /* as in dev_virtio_req_complete */
    send_irq = need_event(get_used_event(q), used_idx, old);
    dev_ops->mutex_unlock(q->used_lock);
    if (send_irq)
        latch_irq_bits(dev, MMIO_INT_VRING);
    return send_irq;
}

void
dev_virtio_interrupt(struct dev_vdev *dev, int here)
{
    if (DEV_ATOMIC_LOAD(&dev->int_status) == 0)
        return;                         /* acknowledged since: the driver looks at its rings after that, so it finds what was completed */
    if (here)
        lkl_host_irq_run(dev->irq_src);
    else
        lkl_host_irq_raise(dev->irq_src);
}

int
dev_virtio_queue_peek(struct dev_vdev *dev, u32 qidx, struct dev_vq_peek *out)
{
    struct dev_vq *q;
    lkl_u64 t0, now;

    if (dev == NULL || out == NULL || dev->queue == NULL || qidx >= dev->nqueues)
        return -1;
    q = &dev->queue[qidx];
    dev_memset(out, 0, sizeof(*out));
    if (!__atomic_load_n(&q->ready, __ATOMIC_ACQUIRE) || q->avail == NULL || q->used == NULL)     /* no lock: any thread, beside a reset */
        return -1;
    out->used_idx = get_used_idx(q);
    out->used_event = get_used_event(q);
    out->avail_idx = get_avail_idx(q);
    out->last_avail = LAST_AVAIL(q);
    out->int_status = __atomic_load_n(&dev->int_status, __ATOMIC_RELAXED);
    t0 = __atomic_load_n(&dev->irq_t0, __ATOMIC_RELAXED);
    now = lkl_mw_now();
    out->irq_pend_ns = t0 != 0 && now >= t0 ? now - t0 : 0;
    return 0;
}

/* ---- request assembly --------------------------------------------------------------- */

static void
add_buf(struct dev_vreq *req, const struct vring_desc *d)
{
    if (!guest_range_ok(d->addr, d->len) || d->len > ~0u - req->total_len ||
        (d->flags & VRING_DESC_F_INDIRECT))
        VIRTIO_PANIC();
    if (req->buf_count < DEV_VIRTIO_REQ_MAX_BUFS) {
        struct dev_iovec *b = &req->buf[req->buf_count];

        b->iov_base = (void *)(unsigned long)d->addr;
        b->iov_len = d->len;
        req->buf_write[req->buf_count] = (d->flags & VRING_DESC_F_WRITE) != 0;
    }
    req->buf_count++;                   /* a lazy device's count goes beyond the inline arrays */
    req->total_len += d->len;
}

static int
process_one(struct dev_vdev *dev, int qidx)
{
    struct dev_vq *q = &dev->queue[qidx];
    u16 idx = LAST_AVAIL(q);
    u16 head = q->avail->ring[idx & (q->num - 1)];
    struct dev_vreq_item *item;
    struct vring_desc *desc;
    u32 table_count = q->num, limit;
    int result;
#if LKL_PF
    struct vgpu_hdr pf_header;
    u32 pf_got = 0, pf_writable = 0;
    u64 pf_t = dev->device_id == DEV_VIRTIO_ID_GPU ? gpu_pf_stamp() : 0;
#endif

    if (head >= q->num)
        VIRTIO_PANIC();
    if (q->used_lock != NULL) {
        item = &q->pending[head];
        item->head = head;
    } else {
        /* Synchronous queues complete before returning: one item suffices. */
        item = &q->pending[0];
        item->head = head;
    }
    item->req.buf_count = 0;
    item->req.total_len = 0;
    item->req.next = NULL;
    item->req.priv = NULL;
    item->dev = dev;
    item->q = q;
    item->idx = idx;
    GPU_PF_DO(if (dev->device_id == DEV_VIRTIO_ID_GPU) {
        item->pf_job = __atomic_add_fetch(&pf_next_gpu_job, 1u, __ATOMIC_RELAXED);
        item->pf_metadata_window = pf_t ? lkl_pf_window(pf_t) + 1 : 0;
    });
    item->chain = q->desc;
    item->first = head;
    desc = &q->desc[head];
    limit = dev->bufs_lazy ? (dev->max_chain != 0 ? dev->max_chain : q->num) : DEV_VIRTIO_REQ_MAX_BUFS;
    if (desc->flags & VRING_DESC_F_INDIRECT) {
        if (!(dev->driver_features & (1ull << DEV_VIRTIO_F_INDIRECT_DESC)) ||
            (desc->flags & (VRING_DESC_F_NEXT | VRING_DESC_F_WRITE)) != 0 ||
            (desc->addr % sizeof(*desc)) != 0 || (desc->len % sizeof(*desc)) != 0 ||
            !guest_range_ok(desc->addr, desc->len) || desc->len / sizeof(*desc) > limit)
            VIRTIO_PANIC();
        table_count = desc->len / sizeof(*desc);
        item->chain = (struct vring_desc *)(unsigned long)desc->addr;
        item->first = 0;
        desc = item->chain;
    }
    for (;;) {
        add_buf(&item->req, desc);
        GPU_PF_DO(if (pf_t) {
            if (desc->flags & VRING_DESC_F_WRITE) {
                pf_writable += desc->len;
            } else if (pf_got < sizeof(pf_header)) {
                u32 n = sizeof(pf_header) - pf_got;

                if (n > desc->len)
                    n = desc->len;
                dev_memcpy((u8 *)&pf_header + pf_got, (const void *)(unsigned long)desc->addr, n);
                pf_got += n;
            }
        });
        if (!(desc->flags & VRING_DESC_F_NEXT))
            break;
        if (item->req.buf_count >= limit || item->req.buf_count >= table_count || desc->next >= table_count)
            VIRTIO_PANIC();
        desc = &item->chain[desc->next];
    }
    item->tail = desc;
    GPU_PF_DO(if (pf_t) {
        if (pf_got != sizeof(pf_header))
            dev_memset(&pf_header, 0, sizeof(pf_header));
        GPU_PF_REC(GPU_JOB_HEADER, pf_t, item->pf_job,
                   gpu_pf_pair(pf_header.ctx_id, pf_header.type), pf_header.fence_id);
        GPU_PF_REC(GPU_JOB_BYTES, pf_t, item->pf_job,
                   gpu_pf_pair(item->req.total_len - pf_writable, pf_writable),
                   gpu_pf_pair(pf_header.flags, pf_header.ring_idx));
    });
    /* An asynchronous device reserves the head before publishing the job:
     * its worker may complete it immediately. */
    if (q->used_lock != NULL)
        SET_LAST_AVAIL(q, LAST_AVAIL(q) + 1);
    result = dev->ops->enqueue(dev, qidx, &item->req);
    if (result < 0 && q->used_lock != NULL)
        SET_LAST_AVAIL(q, LAST_AVAIL(q) - 1);
    return result;
}

struct dev_iovec
dev_virtio_req_tail(struct dev_vreq *req)
{
    struct dev_vreq_item *item = DEV_CONTAINER_OF(req, struct dev_vreq_item, req);

    return (struct dev_iovec){ (void *)(unsigned long)item->tail->addr, item->tail->len };
}

static void
req_slice(struct dev_vreq *req, u32 first, struct dev_iovec *iov, u8 *write, u32 count)
{
    struct dev_vreq_item *item = DEV_CONTAINER_OF(req, struct dev_vreq_item, req);
    const struct vring_desc *desc = &item->chain[item->first];

    /* The guest keeps this validated chain unchanged until we publish used. */
    while (first--)
        desc = &item->chain[desc->next];
    for (u32 n = 0; n < count; n++) {
        iov[n].iov_base = (void *)(unsigned long)desc->addr;
        iov[n].iov_len = desc->len;
        if (write != NULL)
            write[n] = (desc->flags & VRING_DESC_F_WRITE) != 0;
        if (n + 1 != count)
            desc = &item->chain[desc->next];
    }
}

void
dev_virtio_req_slice(struct dev_vreq *req, u32 first, struct dev_iovec *iov, u32 count)
{
    req_slice(req, first, iov, NULL, count);
}
void
dev_virtio_req_read(struct dev_vreq *req, u32 first, u32 count, void *dest, u32 bytes)
{
    struct dev_vreq_item *item = DEV_CONTAINER_OF(req, struct dev_vreq_item, req);
    const struct vring_desc *desc = &item->chain[item->first];
    u8 *dst = dest;

    /* With the head outstanding, the same descriptor-lifetime rule as
     * req_slice applies. Read the payload directly, without an iovec copy. */
    while (first--)
        desc = &item->chain[desc->next];
    for (u32 n = 0; n < count; n++) {
        u32 len = desc->len;

        if (len > bytes)
            VIRTIO_PANIC();
        dev_memcpy(dst, (const void *)(unsigned long)desc->addr, len);
        dst += len;
        bytes -= len;
        if (n + 1 != count)
            desc = &item->chain[desc->next];
    }
    if (bytes != 0)
        VIRTIO_PANIC();
}


u32
dev_virtio_req_chain(struct dev_vreq *req, struct dev_iovec *iov, u8 *write, u32 max)
{
    u32 count = req->buf_count;

    req_slice(req, 0, iov, write, max < count ? max : count);
    return count;
}

static void
process_queue_run(struct dev_vdev *dev, u32 qidx)
{
    struct dev_vq *q = &dev->queue[qidx];

    if (!q->ready)
        return;
    while (LAST_AVAIL(q) != get_avail_idx(q)) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (process_one(dev, (int)qidx) < 0)
            break;
        if (LAST_AVAIL(q) == get_avail_idx(q)) {
            set_avail_event(q, get_avail_idx(q));
            /* store avail_event; FULL FENCE; re-test the avail index (the driver publishes avail idx, mb, reads avail_event): without it the loop
             * condition can read a stale avail idx while the driver reads a stale avail_event and skips the kick. */
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
        }
    }
}

/* Function timers: one queue notification handled under the lease (every request the guest made available; synchronous devices complete inside it). */
void
dev_virtio_process_queue(struct dev_vdev *dev, u32 qidx)
{
    lkl_u64 ft0 = lkl_ft_tsc();
    GPU_PF_VAR(pf_t, dev->device_id == DEV_VIRTIO_ID_GPU ? gpu_pf_stamp() : 0);

#ifdef LKL_SMP
    /* Two Linux CPUs may notify the same queue concurrently.  The avail
     * cursor, pending request slots, and block write-back reservations must
     * have exactly one producer; used_lock only serializes completions. */
    dev_ops->mutex_lock(dev->queue[qidx].process_lock);
    GPU_PF_DO(if (dev->device_id == DEV_VIRTIO_ID_GPU)
        GPU_PF_SPAN(GPU_VQ_LOCK, pf_t, qidx, 0, 1));
#endif
    process_queue_run(dev, qidx);
    GPU_PF_DO(if (dev->device_id == DEV_VIRTIO_ID_GPU && dev->queue[qidx].ready)
        GPU_PF_SPAN(GPU_VQ_PROCESS, pf_t, qidx,
                    gpu_pf_pair(get_avail_idx(&dev->queue[qidx]), LAST_AVAIL(&dev->queue[qidx])), 0));
#ifdef LKL_SMP
    dev_ops->mutex_unlock(dev->queue[qidx].process_lock);
#endif
    LKL_FT_END("virtio.queue", ft0);
}

#if defined(LKL_SMP) && (LKL_CORE_TEST || defined(LKL_PROF_DETAIL))
int
dev_virtio_queue_cursors(struct dev_vdev *dev, u32 qidx, struct dev_vq_cursors *out)
{
    struct dev_vq *q = &dev->queue[qidx];
    int ok = 0;

    if (!host_op_mutex_trylock(dev->reg_lock))
        return 0;
    if (q->ready && host_op_mutex_trylock(q->process_lock)) {
        if (q->used_lock == NULL || host_op_mutex_trylock(q->used_lock)) {
            out->avail = get_avail_idx(q);
            out->last_avail = LAST_AVAIL(q);
            out->avail_event = __atomic_load_n((au16 *)&q->used->ring[q->num], __ATOMIC_RELAXED);
            out->used = get_used_idx(q);
            out->used_event = get_used_event(q);
            out->irq_status = __atomic_load_n(&dev->int_status, __ATOMIC_ACQUIRE);
            if (q->used_lock != NULL)
                dev_ops->mutex_unlock(q->used_lock);
            ok = 1;
        }
        dev_ops->mutex_unlock(q->process_lock);
    }
    dev_ops->mutex_unlock(dev->reg_lock);
    return ok;
}
#endif

/* ---- MMIO ----------------------------------------------------------------------------- */

static u32
read_device_features(struct dev_vdev *dev)
{
    return dev->device_features_sel ? (u32)(dev->device_features >> 32) : (u32)dev->device_features;
}

static int
virtio_read_unlocked(void *data, int offset, void *res, int size)
{
    struct dev_vdev *dev = data;
    u32 val;

    if (offset >= MMIO_CONFIG) {
        offset -= MMIO_CONFIG;
        if (offset + size > dev->config_len)
            return -LKL_EINVAL;
        dev_cfg_read(res, (char *)dev->config_data + offset, (unsigned long)size);
        return 0;
    }
    if (size != 4)
        return -LKL_EINVAL;
    switch (offset) {
    case MMIO_MAGIC_VALUE:       val = VIRTIO_DEV_MAGIC; break;
    case MMIO_VERSION:           val = VIRTIO_DEV_VERSION; break;
    case MMIO_DEVICE_ID:         val = dev->device_id; break;
    case MMIO_VENDOR_ID:         val = dev->vendor_id; break;
    case MMIO_DEVICE_FEATURES:   val = read_device_features(dev); break;
    case MMIO_QUEUE_NUM_MAX:
        if (dev->queue_sel >= dev->nqueues)
            return -LKL_EINVAL;
        val = dev->queue[dev->queue_sel].num_max;
        break;
    case MMIO_QUEUE_READY:
        if (dev->queue_sel >= dev->nqueues)
            return -LKL_EINVAL;
        val = dev->queue[dev->queue_sel].ready;
        break;
    case MMIO_INTERRUPT_STATUS:  val = __atomic_load_n(&dev->int_status, __ATOMIC_ACQUIRE); break;
    case MMIO_STATUS:            val = dev->status; break;
#ifdef LKL_SMP
    case MMIO_CONFIG_GENERATION: val = __atomic_load_n(&dev->config_gen, __ATOMIC_ACQUIRE); break;
#else
    case MMIO_CONFIG_GENERATION: val = dev->config_gen; break;
#endif
    case MMIO_SHM_LEN_LOW:
    case MMIO_SHM_LEN_HIGH:
    case MMIO_SHM_BASE_LOW:
    case MMIO_SHM_BASE_HIGH: {
        u64 sbase = 0, slen = ~0ull;           /* virtio-mmio: the length of a region that does not exist reads as all ones */

        if (dev->ops == NULL || dev->ops->shm_region == NULL || dev->ops->shm_region(dev, dev->shm_sel, &sbase, &slen) != 0) {
            sbase = 0;
            slen = ~0ull;
        }
        val = offset == MMIO_SHM_LEN_LOW ? (u32)slen : offset == MMIO_SHM_LEN_HIGH ? (u32)(slen >> 32) :
              offset == MMIO_SHM_BASE_LOW ? (u32)sbase : (u32)(sbase >> 32);
        break;
    }
    default:
        return -1;
    }
    *(u32 *)res = val;
    return 0;
}

static int
virtio_read(void *data, int offset, void *res, int size)
{
#ifdef LKL_SMP
    struct dev_vdev *dev = data;
    int ret;

    dev_ops->mutex_lock(dev->reg_lock);
    ret = virtio_read_unlocked(data, offset, res, size);
    dev_ops->mutex_unlock(dev->reg_lock);
    return ret;
#else
    return virtio_read_unlocked(data, offset, res, size);
#endif
}

static void
write_driver_features(struct dev_vdev *dev, u32 val)
{
    if (dev->driver_features_sel)
        dev->driver_features = (dev->driver_features & 0xFFFFFFFFull) | ((u64)val << 32);
    else
        dev->driver_features = (dev->driver_features & 0xFFFFFFFF00000000ull) | val;
}

static void
set_status(struct dev_vdev *dev, u32 val)
{
    if ((val & S_FEATURES_OK) &&
        (!(dev->driver_features & (1ull << F_VERSION_1)) ||
         !(dev->driver_features & (1ull << F_RING_EVENT_IDX)) ||
         dev->ops->check_features(dev)))
        val &= ~S_FEATURES_OK;
#ifdef LKL_SMP
    if (val == 0) {
        u32 i;

        for (i = 0; i < dev->nqueues; i++)
            dev_ops->mutex_lock(dev->queue[i].process_lock);
        if (dev->ops->reset != NULL)
            dev->ops->reset(dev);
        for (i = 0; i < dev->nqueues; i++)
            __atomic_store_n(&dev->queue[i].ready, 0, __ATOMIC_RELAXED);
        for (i = dev->nqueues; i != 0; i--)
            dev_ops->mutex_unlock(dev->queue[i - 1].process_lock);
    }
#else
    if (val == 0 && dev->ops->reset != NULL)
        dev->ops->reset(dev);           /* the driver reset the device (the PCI transport reaches the same hook through dev_virtio_reset) */
#endif
    dev->status = val;
}

static int
is_pow2(u32 n)
{
    return n != 0 && (n & (n - 1)) == 0;
}

/* QUEUE_READY = 1: accept the rings only if sizes and addresses are sane. */
static int
queue_enable(struct dev_vq *q)
{
    u64 desc_len = (u64)q->num * sizeof(struct vring_desc);
    u64 avail_len = 6 + 2ull * q->num;
    u64 used_len = 6 + 8ull * q->num;

    if (!is_pow2(q->num) || q->num > q->num_max)
        return 0;
    if (!guest_range_ok(q->desc_addr, desc_len) || !guest_range_ok(q->avail_addr, avail_len) ||
        !guest_range_ok(q->used_addr, used_len))
        return 0;
    q->desc = (struct vring_desc *)(unsigned long)q->desc_addr;
    q->avail = (struct vring_avail *)(unsigned long)q->avail_addr;
    q->used = (struct vring_used *)(unsigned long)q->used_addr;
    q->last_avail_idx = 0;
    q->last_used_idx_signaled = 0;
    return 1;
}

static void
set_low(u64 *v, u32 val)
{
    *v = (*v & 0xFFFFFFFF00000000ull) | val;
}
static void
set_high(u64 *v, u32 val)
{
    *v = (*v & 0x00000000FFFFFFFFull) | ((u64)val << 32);
}

static int
virtio_write_unlocked(void *data, int offset, void *res, int size)
{
    struct dev_vdev *dev = data;
    struct dev_vq *q;
    u32 val;
#ifdef LKL_SMP
    int i;
#endif

    if (offset >= MMIO_CONFIG) {
        offset -= MMIO_CONFIG;
        if (offset + size > dev->config_len)
            return -LKL_EINVAL;
        /* Only GPU's events_clear may be written through config space. */
        if (dev->device_id == DEV_VIRTIO_ID_GPU &&
            (offset < 4 || offset + size > 8))
            return -LKL_EINVAL;
#ifdef LKL_SMP
        for (i = 0; i < size; i++)
            __atomic_store_n((u8 *)dev->config_data + offset + i, ((u8 *)res)[i], __ATOMIC_RELAXED);
#else
        dev_memcpy((char *)dev->config_data + offset, res, (unsigned long)size);
#endif
        if (dev->ops->config_write != NULL)
            dev->ops->config_write(dev, offset, size);
        return 0;
    }
    if (size != 4)
        return -LKL_EINVAL;
    val = *(u32 *)res;
    switch (offset) {
    case MMIO_DEVICE_FEATURES_SEL:
        if (val > 1)
            return -LKL_EINVAL;
        dev->device_features_sel = val;
        return 0;
    case MMIO_DRIVER_FEATURES_SEL:
        if (val > 1)
            return -LKL_EINVAL;
        dev->driver_features_sel = val;
        return 0;
    case MMIO_DRIVER_FEATURES:
        write_driver_features(dev, val);
        return 0;
    case MMIO_QUEUE_SEL:
        dev->queue_sel = val;
        return 0;
    case MMIO_SHM_SEL:
        dev->shm_sel = val;
        return 0;
    case MMIO_INTERRUPT_ACK:
#ifdef LKL_SMP
        (void)dev_virtio_irq_ack(dev, val);
#else
        dev_virtio_irq_acked(dev, __atomic_fetch_and(&dev->int_status, ~val, __ATOMIC_ACQ_REL), val);
#endif
        return 0;
    case MMIO_STATUS:
        set_status(dev, val);
        return 0;
    case MMIO_QUEUE_NOTIFY:
        if (val >= dev->nqueues)
            return -LKL_EINVAL;
        dev_virtio_process_queue(dev, val);
        return 0;
    default:
        break;
    }
    /* Everything below addresses the selected queue. */
    if (dev->queue_sel >= dev->nqueues)
        return -LKL_EINVAL;
    q = &dev->queue[dev->queue_sel];
#ifdef LKL_SMP
    dev_ops->mutex_lock(q->process_lock);
    if (q->ready && offset != MMIO_QUEUE_READY) {
        dev_ops->mutex_unlock(q->process_lock);
        return -LKL_EINVAL;          /* never change the shape of a live ring */
    }
    if (q->used_lock != NULL)
        dev_ops->mutex_lock(q->used_lock);
#endif
    switch (offset) {
    case MMIO_QUEUE_NUM:        q->num = val; break;
    case MMIO_QUEUE_READY:
#ifdef LKL_SMP
        if (val && q->ready)
            break;
#endif
        __atomic_store_n(&q->ready, val ? (u32)queue_enable(q) : 0, __ATOMIC_RELEASE);
        break;
    case MMIO_QUEUE_DESC_LOW:   set_low(&q->desc_addr, val); break;
    case MMIO_QUEUE_DESC_HIGH:  set_high(&q->desc_addr, val); break;
    case MMIO_QUEUE_AVAIL_LOW:  set_low(&q->avail_addr, val); break;
    case MMIO_QUEUE_AVAIL_HIGH: set_high(&q->avail_addr, val); break;
    case MMIO_QUEUE_USED_LOW:   set_low(&q->used_addr, val); break;
    case MMIO_QUEUE_USED_HIGH:  set_high(&q->used_addr, val); break;
    default:
#ifdef LKL_SMP
        if (q->used_lock != NULL)
            dev_ops->mutex_unlock(q->used_lock);
        dev_ops->mutex_unlock(q->process_lock);
#endif
        return -1;
    }
#ifdef LKL_SMP
    if (q->used_lock != NULL)
        dev_ops->mutex_unlock(q->used_lock);
    dev_ops->mutex_unlock(q->process_lock);
#endif
    return 0;
}

static int
virtio_write(void *data, int offset, void *res, int size)
{
#ifdef LKL_SMP
    struct dev_vdev *dev = data;
    int ret;

    /* Notifications already serialize on the selected queue. */
    if (offset == MMIO_QUEUE_NOTIFY)
        return virtio_write_unlocked(data, offset, res, size);
    dev_ops->mutex_lock(dev->reg_lock);
    ret = virtio_write_unlocked(data, offset, res, size);
    dev_ops->mutex_unlock(dev->reg_lock);
    return ret;
#else
    return virtio_write_unlocked(data, offset, res, size);
#endif
}

/* ---- shared register-file helpers (the virtio-PCI transport, dev_vpci.c, reuses the mmio logic above) ----------------------------------- */

u32
dev_virtio_features_read(struct dev_vdev *dev)
{
    return read_device_features(dev);
}

void
dev_virtio_features_write(struct dev_vdev *dev, u32 val)
{
    write_driver_features(dev, val);
}

void
dev_virtio_status_set(struct dev_vdev *dev, u32 val)
{
    set_status(dev, val);
}

/* Device reset (PCI status = 0): status, negotiation state and the interrupt latch go back to the initial values and every queue is disabled.  The ring
 * geometry (num, addresses) stays: an asynchronous device (gpu) may still complete a request into the rings it was given, which must keep their
 * validated shape. */
void
dev_virtio_reset(struct dev_vdev *dev)
{
    u32 i;
#ifdef LKL_SMP
    for (i = 0; i < dev->nqueues; i++)
        dev_ops->mutex_lock(dev->queue[i].process_lock);
#endif

    if (dev->ops != NULL && dev->ops->reset != NULL)
        dev->ops->reset(dev);
    dev->status = 0;
    dev->driver_features = 0;
    dev->driver_features_sel = 0;
    dev->device_features_sel = 0;
    dev->shm_sel = 0;
#ifdef LKL_SMP
    dev_ops->mutex_lock(dev->irq_lock);
#endif
    GPU_PF_DO(if (dev->device_id == DEV_VIRTIO_ID_GPU)
        __atomic_store_n(&pf_gpu_irq_start, 0, __ATOMIC_RELAXED));
    __atomic_store_n(&dev->int_status, 0, __ATOMIC_RELEASE);
#ifdef LKL_SMP
    __atomic_store_n(&dev->irq_t0, 0, __ATOMIC_RELAXED);
    lkl_mw_pend_clear(irq_site(dev));
    dev_ops->mutex_unlock(dev->irq_lock);
#endif
    for (i = 0; i < dev->nqueues; i++)
        __atomic_store_n(&dev->queue[i].ready, 0, __ATOMIC_RELAXED);
#ifdef LKL_SMP
    for (i = dev->nqueues; i != 0; i--)
        dev_ops->mutex_unlock(dev->queue[i - 1].process_lock);
#endif
}

u64
dev_virtio_queue_get(struct dev_vdev *dev, u32 qidx, int field)
{
    struct dev_vq *q = &dev->queue[qidx];

    switch (field) {
    case DEV_VQ_NUM_MAX: return q->num_max;
    case DEV_VQ_NUM:     return q->num;
    case DEV_VQ_READY:   return q->ready;
    case DEV_VQ_DESC:    return q->desc_addr;
    case DEV_VQ_AVAIL:   return q->avail_addr;
    case DEV_VQ_USED:    return q->used_addr;
    default:             return 0;
    }
}

/* 0, or -LKL_EINVAL: unknown field, queue index out of range, or a geometry write to an enabled queue (the validated rings must not change under the
 * request processor: q->num masks every ring index). */
static int
queue_set_unlocked(struct dev_vdev *dev, u32 qidx, int field, u64 val)
{
    struct dev_vq *q;

    if (qidx >= dev->nqueues)
        return -LKL_EINVAL;
    q = &dev->queue[qidx];
    if (field == DEV_VQ_READY) {
        if (val && q->ready)
            return 0;                   /* already enabled: re-running the enable would restart the indices under live requests */
        __atomic_store_n(&q->ready, val ? (u32)queue_enable(q) : 0, __ATOMIC_RELEASE);
        return 0;
    }
    if (q->ready)
        return -LKL_EINVAL;
    switch (field) {
    case DEV_VQ_NUM:   q->num = (u32)val; return 0;
    case DEV_VQ_DESC:  q->desc_addr = val; return 0;
    case DEV_VQ_AVAIL: q->avail_addr = val; return 0;
    case DEV_VQ_USED:  q->used_addr = val; return 0;
    default:           return -LKL_EINVAL;
    }
}

int
dev_virtio_queue_set(struct dev_vdev *dev, u32 qidx, int field, u64 val)
{
#ifdef LKL_SMP
    int ret;

    if (qidx >= dev->nqueues)
        return -LKL_EINVAL;
    dev_ops->mutex_lock(dev->queue[qidx].process_lock);
    if (dev->queue[qidx].used_lock != NULL)
        dev_ops->mutex_lock(dev->queue[qidx].used_lock);
    ret = queue_set_unlocked(dev, qidx, field, val);
    if (dev->queue[qidx].used_lock != NULL)
        dev_ops->mutex_unlock(dev->queue[qidx].used_lock);
    dev_ops->mutex_unlock(dev->queue[qidx].process_lock);
    return ret;
#else
    return queue_set_unlocked(dev, qidx, field, val);
#endif
}

static const struct dev_iomem_ops virtio_iomem_ops = {
    .read = virtio_read,
    .write = virtio_write,
};

/* ---- command line --------------------------------------------------------------------- */

static int
cmdline_put(unsigned long *pos, const char *s)
{
    while (*s) {
        if (*pos + 1 >= sizeof(lkl_dev_virtio_devs))
            return -1;
        lkl_dev_virtio_devs[(*pos)++] = *s++;
    }
    return 0;
}

static int
cmdline_put_num(unsigned long *pos, u64 v, unsigned base)
{
    char tmp[24];
    int n = 0;

    do {
        unsigned d = (unsigned)(v % base);
        tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v /= base;
    } while (v != 0);
    while (n--) {
        if (*pos + 1 >= sizeof(lkl_dev_virtio_devs))
            return -1;
        lkl_dev_virtio_devs[(*pos)++] = tmp[n];
    }
    return 0;
}

static int
cmdline_append(int mmio_size, u64 base, int irq)
{
    unsigned long pos = 0;

    while (lkl_dev_virtio_devs[pos] != '\0')
        pos++;
    if (cmdline_put(&pos, " virtio_mmio.device=") || cmdline_put_num(&pos, (u64)mmio_size, 10) ||
        cmdline_put(&pos, "@0x") || cmdline_put_num(&pos, base, 16) || cmdline_put(&pos, ":") ||
        cmdline_put_num(&pos, (u64)irq, 10))
        return -1;
    lkl_dev_virtio_devs[pos] = '\0';
    return 0;
}

static int
cmdline_append_pci(const char *name)
{
    unsigned long pos = 0;

    while (lkl_dev_virtio_devs[pos] != '\0')
        pos++;
    if (cmdline_put(&pos, " lkl_pci=") || cmdline_put(&pos, name))
        return -1;
    lkl_dev_virtio_devs[pos] = '\0';
    return 0;
}

/* ---- setup / cleanup --------------------------------------------------------------------- */

static void
free_queues(struct dev_vdev *dev)
{
    u32 i;

    if (dev->queue == NULL)
        return;
    for (i = 0; i < dev->nqueues; i++) {
        dev_free(dev->queue[i].pending);
        if (dev->queue[i].used_lock != NULL)
            dev_ops->mutex_free(dev->queue[i].used_lock);
#ifdef LKL_SMP
        if (dev->queue[i].process_lock != NULL)
            dev_ops->mutex_free(dev->queue[i].process_lock);
#endif
    }
    dev_free(dev->queue);
    dev->queue = NULL;
}

/* On failure the caller still owns `dev` (release is disarmed before the irq
 * source is dropped) and nothing stays registered. */
static int
virtio_setup(struct dev_vdev *dev, u32 nqueues, u32 num_max, const char *pci_name)
{
    int mmio_size = 0, err = LKL_ENOMEM;
    int pci = pci_name != NULL;
    void (*release)(struct dev_vdev *) = dev->release;
    u32 i;

    if (lkl_is_running())
        return LKL_EBUSY;               /* hot-add is not supported in the core */
    if (nqueues == 0 || num_max == 0 || !is_pow2(num_max))
        return LKL_EINVAL;
    dev->irq_src = -1;
    dev->transport = pci ? DEV_VIRTIO_PCI : DEV_VIRTIO_MMIO;
    if (pci) {
        dev->irq = -1;                  /* bound by pci_ops->irq_init: LKL's PCI layer picks the number */
        err = dev_vpci_attach(dev, pci_name);
        if (err != 0)
            return err;
        err = LKL_ENOMEM;
    } else {
        dev->irq = lkl_get_free_irq("virtio");
        if (dev->irq < 0)
            return LKL_EBUSY;
    }
#ifdef LKL_SMP
    dev->reg_lock = dev_ops->mutex_alloc(0);
    dev->irq_lock = dev_ops->mutex_alloc(0);
    if (dev->reg_lock == NULL || dev->irq_lock == NULL)
        goto fail;
#endif
    dev->int_status = 0;
    dev->device_features |= (1ull << F_VERSION_1) | (1ull << F_RING_EVENT_IDX);
    dev->nqueues = nqueues;
    dev->queue = dev_alloc(nqueues * sizeof(*dev->queue));
    if (dev->queue == NULL)
        goto fail;
    for (i = 0; i < nqueues; i++) {
        struct dev_vq *q = &dev->queue[i];
        u32 npending = dev->async ? num_max : 1;

        q->num_max = num_max;
        q->pending = dev_alloc(npending * sizeof(*q->pending));
        if (q->pending == NULL)
            goto fail;
#ifdef LKL_SMP
        q->process_lock = dev_ops->mutex_alloc(0);
        if (q->process_lock == NULL)
            goto fail;
#endif
        if (dev->async) {
            q->used_lock = dev_ops->mutex_alloc(0);
            if (q->used_lock == NULL)
                goto fail;
        }
    }
    dev->irq_src = lkl_host_irq_src_alloc(irq_fire, dev, irq_release);
    if (dev->irq_src < 0) {
        dev->irq_src = -1;
        goto fail;
    }
    if (dev->device_id == DEV_VIRTIO_ID_BLOCK)
        lkl_host_irq_src_set_class(dev->irq_src, LKL_IRQ_SRC_BLOCK);
    else if (dev->device_id == DEV_VIRTIO_ID_NET)
        lkl_host_irq_src_set_class(dev->irq_src, LKL_IRQ_SRC_NETWORK);
    DEV_ATOMIC_ADD(&dev_stats.nirq_src, 1);
    if (pci) {
        dev->base = dev_iomem_register(dev, DEV_VPCI_BAR0_SIZE, &dev_vpci_iomem_ops);
        if (dev->base == NULL)
            goto fail;
        if (cmdline_append_pci(pci_name) != 0)
            goto fail;
    } else {
        mmio_size = MMIO_CONFIG + dev->config_len;
        dev->base = dev_iomem_register(dev, mmio_size, &virtio_iomem_ops);
        if (dev->base == NULL)
            goto fail;
        if (cmdline_append(mmio_size, DEV_PTR_TO_U64(dev->base), dev->irq) != 0)
            goto fail;
    }
    dev->mmio_id = nboot_devs++;
    dev->next = dev_list;
    dev_list = dev;
    return 0;

fail:
    if (dev->base != NULL) {
        dev_iomem_unregister(dev->base);
        dev->base = NULL;
    }
    free_queues(dev);
#ifdef LKL_SMP
    if (dev->reg_lock != NULL) {
        dev_ops->mutex_free(dev->reg_lock);
        dev->reg_lock = NULL;
    }
    if (dev->irq_lock != NULL) {
        dev_ops->mutex_free(dev->irq_lock);
        dev->irq_lock = NULL;
    }
#endif
    if (pci)
        dev_vpci_detach(dev);
    else
        lkl_put_irq(dev->irq, "virtio");
    if (dev->irq_src >= 0) {
        int src = dev->irq_src;

        dev->irq_src = -1;
        dev->release = NULL;            /* the caller keeps ownership of dev */
        lkl_host_irq_src_free(src);
        dev->release = release;
    }
    return err;
}

int
dev_virtio_setup(struct dev_vdev *dev, u32 nqueues, u32 num_max)
{
    return virtio_setup(dev, nqueues, num_max, NULL);
}

/* Same, as a modern virtio-PCI function (dev_vpci.c): the single PCI slot of the LKL PCI layer, named `pci_name` on the "lkl_pci=" command-line
 * parameter.  A second PCI device returns EBUSY. */
int
dev_virtio_setup_pci(struct dev_vdev *dev, u32 nqueues, u32 num_max, const char *pci_name)
{
    if (pci_name == NULL)
        return LKL_EINVAL;
    return virtio_setup(dev, nqueues, num_max, pci_name);
}

/* Quiesce (shutdown op: joins the block workers), unregister, free the queues,
 * and drop the irq source; dev->release then frees the container once no irq
 * fn can still be running. */
void
dev_virtio_cleanup(struct dev_vdev *dev)
{
    struct dev_vdev **pp;
    int src;

    if (dev->ops != NULL && dev->ops->shutdown != NULL)
        dev->ops->shutdown(dev);
    for (pp = &dev_list; *pp != NULL; pp = &(*pp)->next)
        if (*pp == dev) {
            *pp = dev->next;
            break;
        }
    if (dev->base != NULL) {
        dev_iomem_unregister(dev->base);
        dev->base = NULL;
    }
    free_queues(dev);
#ifdef LKL_SMP
    dev_ops->mutex_free(dev->reg_lock);
    dev_ops->mutex_free(dev->irq_lock);
#endif
    if (dev->transport == DEV_VIRTIO_PCI)
        dev_vpci_detach(dev);           /* the irq number belongs to the kernel's PCI layer, not to this device */
    else
        lkl_put_irq(dev->irq, "virtio");
    src = dev->irq_src;
    dev->irq_src = -1;
    if (src >= 0)
        lkl_host_irq_src_free(src);     /* may free dev via dev->release: last statement */
}

struct dev_vdev *
dev_virtio_first(void)
{
    return dev_list;
}

int
dev_virtio_ndevices(void)
{
    int n = 0;
    struct dev_vdev *d;

    for (d = dev_list; d != NULL; d = d->next)
        n++;
    return n;
}

void
dev_virtio_registry_reset(void)
{
    dev_list = NULL;
    nboot_devs = 0;
    dev_vpci_reset();
}

/* ---- virtqueue in-flight / lost-kick detector -------------------------------------------------------------------------------------------------- */
/* Called from the wake watchdog thread (entry/wakewd.c) every tick, with summary != 0 on its heartbeat.  Walks the device registry and peeks every ready queue without a lock
 * (a torn sample only delays a report).  A queue whose posted buffers were not taken (lost kick, stalled queue) or whose taken buffers did not complete for >= 2 s prints
 *   ps5: vq dev=<id>/<mmio> q=<n> kind=kick|done avail=<a> taken=<t> used=<u> unproc=<a-t> owned=<t-u> stuck_ms=<ms> step=<k> int=<hex> irq_pend_ms=<ms>
 * on a ladder (2 s, 10 s, 60 s, then every minute), and the summary
 *   ps5: vq ok scans=<n> queues=<n> pending=<n> kick_stuck=<n> done_stuck=<n> max_kick_ms=<ms> max_done_ms=<ms> reports=<n>
 * "pending" is the queues with anything outstanding (avail != used) at this sample. */
extern int lkl_printf(const char *fmt, ...);
void
dev_virtio_vq_watch(int summary)
{
    static struct dev_vq_watch_st slot[DEV_VQ_WATCH_SLOTS];
    static u64 scans, reports;
    struct dev_vdev *d;
    u64 now = lkl_mw_now(), max_kick = 0, max_done = 0;
    u32 queues = 0, pending = 0, kick_stuck = 0, done_stuck = 0;

    scans++;
    for (d = dev_virtio_first(); d != NULL; d = d->next) {
        u32 q;

        for (q = 0; q < d->nqueues; q++) {
            struct dev_vq_peek pk;
            struct dev_vq_watch_st *s = NULL;
            u64 kick_ms, done_ms;
            u32 i, rc;

            for (i = 0; i < DEV_VQ_WATCH_SLOTS; i++) {
                if (slot[i].dev == d && slot[i].q == q) {
                    s = &slot[i];
                    break;
                }
                if (s == NULL && slot[i].dev == NULL)
                    s = &slot[i];               /* first free slot, used if no slot matches */
            }
            if (s == NULL)
                continue;
            if (dev_virtio_queue_peek(d, q, &pk) != 0) {
                if (s->dev == d)
                    dev_memset(s, 0, sizeof(*s));       /* the queue is not ready (reset): forget its history */
                continue;
            }
            if (s->dev != d) {
                dev_memset(s, 0, sizeof(*s));
                s->dev = d;
                s->q = q;
            }
            queues++;
            if (pk.avail_idx != pk.used_idx)
                pending++;
            rc = dev_vq_watch_sample(s, pk.avail_idx, pk.last_avail, pk.used_idx, now, &kick_ms, &done_ms);
            if (kick_ms >= DEV_VQ_WATCH_FIRST_MS)
                kick_stuck++;
            if (done_ms >= DEV_VQ_WATCH_FIRST_MS)
                done_stuck++;
            if (kick_ms > max_kick)
                max_kick = kick_ms;
            if (done_ms > max_done)
                max_done = done_ms;
            for (i = 1; i <= 2; i++) {
                u64 ms = i == 1 ? kick_ms : done_ms;

                if (!(rc & i))
                    continue;
                reports++;
                lkl_printf("ps5: vq dev=%u/%u q=%u kind=%s avail=%u taken=%u used=%u unproc=%u owned=%u stuck_ms=%llu step=%u int=%x irq_pend_ms=%llu\n",
                           d->device_id, d->mmio_id, q, i == 1 ? "kick" : "done", pk.avail_idx, pk.last_avail, pk.used_idx,
                           (u32)(u16)(pk.avail_idx - pk.last_avail), (u32)(u16)(pk.last_avail - pk.used_idx), (unsigned long long)ms,
                           dev_vq_watch_step(ms), pk.int_status, (unsigned long long)(pk.irq_pend_ns / 1000000ull));
            }
        }
    }
    if (summary)
        lkl_printf("ps5: vq ok scans=%llu queues=%u pending=%u kick_stuck=%u done_stuck=%u max_kick_ms=%llu max_done_ms=%llu reports=%llu\n",
                   (unsigned long long)scans, queues, pending, kick_stuck, done_stuck, (unsigned long long)max_kick, (unsigned long long)max_done, (unsigned long long)reports);
}
