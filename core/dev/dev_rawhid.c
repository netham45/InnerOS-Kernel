/*
 * dev_rawhid.c - raw HID devices (lkl_rawhid.h): one private virtio device (id DEV_VIRTIO_ID_RAWHID, virtio-mmio) carrying up to
 * LKL_RAWHID_SLOTS HID devices.  The guest's transport is kernel/drivers/virtio/virtio_rawhid.c: it registers a hid_device per plugged slot with
 * the bus, ids, name and report descriptor given here, so the stock HID drivers and hidraw speak the device's protocol.
 *
 * WIRE (little endian, mirrored in virtio_rawhid.c).  Every message starts with an 8-byte header { u8 type, u8 slot, u16 generation, u16 len,
 * u8 rtype, u8 0 } followed by `len` payload bytes.
 *   eventq (0), device -> guest: the driver posts device-writable buffers of RH_MSG_MAX bytes; the core holds them until a message waits.
 *     PLUG   payload { u16 bus, vendor, product, version; char name[128]; u32 rdesc_len; u8 rdesc[rdesc_len] }
 *     UNPLUG no payload
 *     INPUT  payload = one input report (report id first)
 *   outq (1), guest -> device: one device-readable message per buffer, completed at once.
 *     OUTPUT rtype = LKL_RAWHID_OUTPUT / LKL_RAWHID_FEATURE, payload = the report (report id first)
 * GENERATIONS.  Each slot counts plug and unplug: odd while plugged.  PLUG and UNPLUG carry the slot's new generation, INPUT the generation it
 * belongs to, OUTPUT the generation the guest's device was registered with: an output of an older generation is dropped, so a report written
 * to an unplugged controller never reaches its replacement.
 * ORDER.  The lifecycle a slot has not told the guest yet goes first (the state, not a log: plug + unplug before the guest looked is nothing,
 * unplug + plug is one PLUG of the new generation), then input reports oldest first over all slots.  Plug and unplug drop the slot's queued
 * inputs and outputs.
 * QUEUES.  RH_SLOT_RING input reports per slot (one chatty controller cannot starve the others; a full slot refuses with ENOSPC), RH_OUT_RING
 * outputs for lkl_dev_rawhid_next_output (a full queue drops the guest's report: the guest is not waiting for it).
 * RESET (status = 0): the posted buffers are void, the outputs of the old driver are dropped, every plugged slot is announced again to the new
 * driver; queued inputs stay.  After halt (lkl_host_is_dead) nothing is completed.
 */
#include "dev_internal.h"
#include "lkl_rawhid.h"

#define RH_SLOT_RING   32u
#define RH_OUT_RING    32u

#define RH_MSG_PLUG    1u
#define RH_MSG_UNPLUG  2u
#define RH_MSG_INPUT   3u
#define RH_MSG_OUTPUT  4u
#define RH_HDR_LEN     8u
#define RH_PLUG_FIXED  (8u + LKL_RAWHID_NAME_MAX + 4u)     /* the plug payload before rdesc[] */
#define RH_MSG_MAX     (RH_HDR_LEN + RH_PLUG_FIXED + LKL_RAWHID_RDESC_MAX)

struct rh_report {
    u64 seq;                        /* order over all slots */
    u32 len;
    u8 data[LKL_RAWHID_REPORT_MAX];
};

struct rh_out {
    u32 slot, len;
    u8 rtype;
    u8 data[LKL_RAWHID_REPORT_MAX];
};

struct rh_slot {
    u16 generation, sent_generation;    /* odd = plugged; sent = what the guest was told last */
    struct lkl_rawhid_info info;
    struct rh_report ring[RH_SLOT_RING];
    u32 rd, wr;                         /* indices count up */
};

struct rh_dev {
    struct dev_vdev dev;            /* first member: dev_virtio's release frees the container */
    void *lock;                     /* lkl_host_hlock: everything below */
    struct dev_vreq *held_head, *held_tail;     /* eventq buffers the guest posted (req->next) */
    struct rh_slot slot[LKL_RAWHID_SLOTS];
    struct rh_out out[RH_OUT_RING];
    u32 out_rd, out_wr;
    u64 seq;
    int draining, stopping;
    u8 msg[RH_MSG_MAX];             /* the message being delivered (one drainer at a time) */
};

/* The device, and the API calls inside it (dev_rawhid_fini waits for them before the device goes away). */
static struct rh_dev *rh_dev;
static u32 rh_users;

static struct rh_dev *
rh_get(void)
{
    struct rh_dev *rh;

    __atomic_add_fetch(&rh_users, 1, __ATOMIC_SEQ_CST);
    rh = __atomic_load_n(&rh_dev, __ATOMIC_SEQ_CST);
    if (rh == NULL)
        __atomic_sub_fetch(&rh_users, 1, __ATOMIC_RELEASE);
    return rh;
}

static void
rh_put(void)
{
    __atomic_sub_fetch(&rh_users, 1, __ATOMIC_RELEASE);
}

static void
put16(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}

static void
put32(u8 *p, u32 v)
{
    put16(p, v);
    put16(p + 2, v >> 16);
}

static u32
get16(const u8 *p)
{
    return (u32)p[0] | (u32)p[1] << 8;
}

static void
rh_header(u8 *m, u32 type, u32 slot, u32 generation, u32 len)
{
    m[0] = (u8)type;
    m[1] = (u8)slot;
    put16(m + 2, generation);
    put16(m + 4, len);
    m[6] = 0;
    m[7] = 0;
}

/* Drop every output of `slot` waiting for the host (lock held). */
static void
rh_out_purge(struct rh_dev *rh, u32 slot)
{
    u32 r, w = rh->out_rd;

    for (r = rh->out_rd; r != rh->out_wr; r++) {
        if (rh->out[r % RH_OUT_RING].slot == slot)
            continue;
        if (w != r)
            dev_memcpy(&rh->out[w % RH_OUT_RING], &rh->out[r % RH_OUT_RING], sizeof(rh->out[0]));
        w++;
    }
    rh->out_wr = w;
}

/* ---- eventq ------------------------------------------------------------------------------------------------------------------------------------------------ */

/* Copy the message into the buffer's device-writable descriptors: 1 = delivered, 0 = the buffer is too small (handed back unused, the message waits). */
static int
rh_deliver(struct dev_vreq *req, const u8 *m, u32 n)
{
    u32 i, cap = 0, off = 0;

    for (i = 0; i < req->buf_count && i < DEV_VIRTIO_REQ_MAX_BUFS; i++)
        if (req->buf_write[i])
            cap += req->buf[i].iov_len < RH_MSG_MAX ? (u32)req->buf[i].iov_len : RH_MSG_MAX;
    if (cap < n) {
        if (!lkl_host_is_dead())
            dev_virtio_req_complete(req, 0);
        return 0;
    }
    for (i = 0; off < n && i < req->buf_count && i < DEV_VIRTIO_REQ_MAX_BUFS; i++)
        if (req->buf_write[i]) {
            u32 k = n - off;

            if (k > req->buf[i].iov_len)
                k = (u32)req->buf[i].iov_len;
            dev_memcpy(req->buf[i].iov_base, m + off, k);
            off += k;
        }
    if (!lkl_host_is_dead())
        dev_virtio_req_complete(req, n);
    return 1;
}

/* Build the next message into rh->msg (lock held): its length, 0 = nothing waits.  *slot_out / *gen_out / *rd_out say what it was. */
static u32
rh_next_msg(struct rh_dev *rh, u32 *slot_out, u16 *gen_out, u32 *rd_out, int *lifecycle)
{
    struct rh_slot *best = NULL;
    u32 s;

    for (s = 0; s < LKL_RAWHID_SLOTS; s++) {
        struct rh_slot *sl = &rh->slot[s];
        const struct lkl_rawhid_info *in = &sl->info;
        u8 *p = rh->msg + RH_HDR_LEN;

        if (!(sl->generation & 1) && !(sl->sent_generation & 1))
            sl->sent_generation = sl->generation;   /* plugged and unplugged while the guest looked away: it has nothing to remove */
        if (sl->generation == sl->sent_generation)
            continue;
        *slot_out = s;
        *gen_out = sl->generation;
        *lifecycle = 1;
        if (!(sl->generation & 1)) {
            rh_header(rh->msg, RH_MSG_UNPLUG, s, sl->generation, 0);
            return RH_HDR_LEN;
        }
        rh_header(rh->msg, RH_MSG_PLUG, s, sl->generation, RH_PLUG_FIXED + in->rdesc_len);
        put16(p, in->bus);
        put16(p + 2, in->vendor);
        put16(p + 4, in->product);
        put16(p + 6, in->version);
        dev_memcpy(p + 8, in->name, LKL_RAWHID_NAME_MAX);
        put32(p + 8 + LKL_RAWHID_NAME_MAX, in->rdesc_len);
        dev_memcpy(p + RH_PLUG_FIXED, in->rdesc, in->rdesc_len);
        return RH_HDR_LEN + RH_PLUG_FIXED + in->rdesc_len;
    }
    for (s = 0; s < LKL_RAWHID_SLOTS; s++) {
        struct rh_slot *sl = &rh->slot[s];

        if (sl->rd != sl->wr && (best == NULL || sl->ring[sl->rd % RH_SLOT_RING].seq < best->ring[best->rd % RH_SLOT_RING].seq))
            best = sl;
    }
    if (best == NULL)
        return 0;
    {
        const struct rh_report *r = &best->ring[best->rd % RH_SLOT_RING];

        *slot_out = (u32)(best - rh->slot);
        *gen_out = best->generation;
        *rd_out = best->rd;
        *lifecycle = 0;
        rh_header(rh->msg, RH_MSG_INPUT, *slot_out, best->generation, r->len);
        dev_memcpy(rh->msg + RH_HDR_LEN, r->data, r->len);
        return RH_HDR_LEN + r->len;
    }
}

static void
rh_drain(struct rh_dev *rh)
{
    lkl_host_hlock_lock(rh->lock);
    if (rh->draining || rh->stopping) {
        lkl_host_hlock_unlock(rh->lock);
        return;
    }
    rh->draining = 1;
    for (;;) {
        struct dev_vreq *req;
        u32 n = 0, slot = 0, rd = 0;
        u16 generation = 0;
        int lifecycle = 0, ok;

        if (rh->held_head != NULL && !rh->stopping)
            n = rh_next_msg(rh, &slot, &generation, &rd, &lifecycle);
        if (n == 0) {
            rh->draining = 0;
            lkl_host_hlock_unlock(rh->lock);
            return;
        }
        req = rh->held_head;
        rh->held_head = req->next;
        if (rh->held_head == NULL)
            rh->held_tail = NULL;
        req->next = NULL;
        lkl_host_hlock_unlock(rh->lock);
        ok = rh_deliver(req, rh->msg, n);       /* rh->msg is the drainer's: nobody rewrites it until draining = 0 */
        lkl_host_hlock_lock(rh->lock);
        if (ok) {
            struct rh_slot *sl = &rh->slot[slot];

            if (lifecycle)
                sl->sent_generation = generation;
            else if (sl->generation == generation && sl->rd == rd)
                sl->rd++;               /* not when an unplug / plug emptied the ring meanwhile */
        }
    }
}

static int
rh_enqueue(struct dev_vdev *dev, int q, struct dev_vreq *req)
{
    struct rh_dev *rh = (struct rh_dev *)dev;

    if (q != 0) {
        u8 m[RH_HDR_LEN + LKL_RAWHID_REPORT_MAX];
        u32 i, have = 0, slot, len, rtype;

        /* One copy of the guest's bytes, bounded by this buffer: what is checked below is what is queued, whatever the guest writes meanwhile. */
        for (i = 0; have < sizeof(m) && i < req->buf_count && i < DEV_VIRTIO_REQ_MAX_BUFS; i++)
            if (!req->buf_write[i]) {
                u32 k = (u32)sizeof(m) - have;

                if (k > req->buf[i].iov_len)
                    k = (u32)req->buf[i].iov_len;
                dev_memcpy(m + have, req->buf[i].iov_base, k);
                have += k;
            }
        slot = m[1];
        len = have >= RH_HDR_LEN ? get16(m + 4) : 0;
        rtype = m[6];
        if (have >= RH_HDR_LEN && m[0] == RH_MSG_OUTPUT && slot < LKL_RAWHID_SLOTS && len != 0 && len <= LKL_RAWHID_REPORT_MAX &&
            len <= have - RH_HDR_LEN && (rtype == LKL_RAWHID_OUTPUT || rtype == LKL_RAWHID_FEATURE)) {
            lkl_host_hlock_lock(rh->lock);
            if (!rh->stopping && (rh->slot[slot].generation & 1) && rh->slot[slot].generation == get16(m + 2) &&
                rh->out_wr - rh->out_rd < RH_OUT_RING) {
                struct rh_out *o = &rh->out[rh->out_wr++ % RH_OUT_RING];

                o->slot = slot;
                o->len = len;
                o->rtype = (u8)rtype;
                dev_memcpy(o->data, m + RH_HDR_LEN, len);
            }
            lkl_host_hlock_unlock(rh->lock);
        }
        if (!lkl_host_is_dead())
            dev_virtio_req_complete(req, 0);
        return 0;
    }
    lkl_host_hlock_lock(rh->lock);
    req->next = NULL;
    if (rh->held_tail != NULL)
        rh->held_tail->next = req;
    else
        rh->held_head = req;
    rh->held_tail = req;
    lkl_host_hlock_unlock(rh->lock);
    rh_drain(rh);
    return 0;
}

static void
rh_reset(struct dev_vdev *dev)
{
    struct rh_dev *rh = (struct rh_dev *)dev;
    u32 s;

    lkl_host_hlock_lock(rh->lock);
    rh->held_head = rh->held_tail = NULL;   /* the driver's queue starts again: those buffers are void */
    for (s = 0; s < LKL_RAWHID_SLOTS; s++)  /* a new driver knows no device: plugged slots are announced again */
        rh->slot[s].sent_generation = rh->slot[s].generation & ~1u;
    rh->out_rd = rh->out_wr;                /* the old driver's reports */
    lkl_host_hlock_unlock(rh->lock);
}

static int
rh_check_features(struct dev_vdev *dev)
{
    return (dev->driver_features & ~dev->device_features) == 0 ? 0 : -LKL_EINVAL;
}

static void
rh_shutdown(struct dev_vdev *dev)
{
    struct rh_dev *rh = (struct rh_dev *)dev;

    lkl_host_hlock_lock(rh->lock);
    rh->stopping = 1;
    rh->held_head = rh->held_tail = NULL;
    lkl_host_hlock_unlock(rh->lock);
}

static void
rh_release(struct dev_vdev *dev)
{
    struct rh_dev *rh = (struct rh_dev *)dev;

    if (rh->lock != NULL)
        lkl_host_hlock_free(rh->lock);
    dev_free(rh);
}

static const struct dev_vdev_ops rh_vdev_ops = {
    .check_features = rh_check_features,
    .enqueue = rh_enqueue,
    .shutdown = rh_shutdown,
    .reset = rh_reset,
};

/* ---- API ---------------------------------------------------------------------------------------------------------------------------------------------------- */

int
lkl_dev_rawhid_add(void)
{
    struct rh_dev *rh;
    int err;

    if (dev_ki == NULL)
        return LKL_EINVAL;
    if (__atomic_load_n(&rh_dev, __ATOMIC_ACQUIRE) != NULL)
        return LKL_EBUSY;
    rh = dev_alloc(sizeof(*rh));
    if (rh == NULL)
        return LKL_ENOMEM;
    rh->lock = lkl_host_hlock_alloc();
    if (rh->lock == NULL) {
        dev_free(rh);
        return LKL_ENOMEM;
    }
    rh->dev.device_id = DEV_VIRTIO_ID_RAWHID;
    rh->dev.device_features = 0;
    rh->dev.ops = &rh_vdev_ops;
    rh->dev.async = 1;
    rh->dev.release = rh_release;
    err = dev_virtio_setup(&rh->dev, 2, 256);
    if (err != 0) {
        rh_release(&rh->dev);
        return err;
    }
    __atomic_store_n(&rh_dev, rh, __ATOMIC_RELEASE);
    return 0;
}

int
lkl_dev_rawhid_plug(lkl_u32 slot, const struct lkl_rawhid_info *info)
{
    struct rh_dev *rh;
    struct rh_slot *sl;
    u32 i;
    int err = 0;

    if (slot >= LKL_RAWHID_SLOTS || info == NULL || info->rdesc_len == 0 || info->rdesc_len > LKL_RAWHID_RDESC_MAX)
        return LKL_EINVAL;
    for (i = 0; i < LKL_RAWHID_NAME_MAX && info->name[i] != 0; i++)
        ;
    if (i == LKL_RAWHID_NAME_MAX)
        return LKL_EINVAL;
    rh = rh_get();
    if (rh == NULL)
        return LKL_ENXIO;
    sl = &rh->slot[slot];
    lkl_host_hlock_lock(rh->lock);
    if (rh->stopping) {
        err = LKL_ENXIO;
    } else if (sl->generation & 1) {
        err = LKL_EBUSY;
    } else {
        sl->info.bus = info->bus;
        sl->info.vendor = info->vendor;
        sl->info.product = info->product;
        sl->info.version = info->version;
        dev_memset(sl->info.name, 0, LKL_RAWHID_NAME_MAX);
        dev_memcpy(sl->info.name, info->name, i);
        sl->info.rdesc_len = info->rdesc_len;
        dev_memcpy(sl->info.rdesc, info->rdesc, info->rdesc_len);
        sl->generation++;
        sl->rd = sl->wr;
        rh_out_purge(rh, slot);
    }
    lkl_host_hlock_unlock(rh->lock);
    if (err == 0)
        rh_drain(rh);
    rh_put();
    return err;
}

int
lkl_dev_rawhid_unplug(lkl_u32 slot)
{
    struct rh_dev *rh;
    struct rh_slot *sl;
    int err = 0;

    if (slot >= LKL_RAWHID_SLOTS)
        return LKL_EINVAL;
    rh = rh_get();
    if (rh == NULL)
        return LKL_ENXIO;
    sl = &rh->slot[slot];
    lkl_host_hlock_lock(rh->lock);
    if (rh->stopping) {
        err = LKL_ENXIO;
    } else if (sl->generation & 1) {        /* an unplugged slot stays as it is */
        sl->generation++;
        sl->rd = sl->wr;
        rh_out_purge(rh, slot);
    }
    lkl_host_hlock_unlock(rh->lock);
    if (err == 0)
        rh_drain(rh);
    rh_put();
    return err;
}

int
lkl_dev_rawhid_input(lkl_u32 slot, const lkl_u8 *report, lkl_u32 len)
{
    struct rh_dev *rh;
    struct rh_slot *sl;
    int err = 0;

    if (slot >= LKL_RAWHID_SLOTS || report == NULL || len == 0 || len > LKL_RAWHID_REPORT_MAX)
        return LKL_EINVAL;
    rh = rh_get();
    if (rh == NULL)
        return LKL_ENXIO;
    sl = &rh->slot[slot];
    lkl_host_hlock_lock(rh->lock);
    if (rh->stopping || !(sl->generation & 1)) {
        err = LKL_ENXIO;
    } else if (sl->wr - sl->rd >= RH_SLOT_RING) {
        err = LKL_ENOSPC;
    } else {
        struct rh_report *r = &sl->ring[sl->wr++ % RH_SLOT_RING];

        r->seq = rh->seq++;
        r->len = len;
        dev_memcpy(r->data, report, len);
    }
    lkl_host_hlock_unlock(rh->lock);
    rh_drain(rh);                           /* also when full: buffers the guest posted meanwhile take the oldest */
    rh_put();
    return err;
}

int
lkl_dev_rawhid_next_output(lkl_u32 *slot, lkl_u8 *rtype, lkl_u8 *data, lkl_u32 *len)
{
    struct rh_dev *rh;
    int err = LKL_EAGAIN;

    if (slot == NULL || rtype == NULL || data == NULL || len == NULL)
        return LKL_EINVAL;
    rh = rh_get();
    if (rh == NULL)
        return LKL_ENXIO;
    lkl_host_hlock_lock(rh->lock);
    if (rh->out_rd != rh->out_wr) {
        const struct rh_out *o = &rh->out[rh->out_rd++ % RH_OUT_RING];

        *slot = o->slot;
        *rtype = o->rtype;
        *len = o->len;
        dev_memcpy(data, o->data, o->len);
        err = 0;
    }
    lkl_host_hlock_unlock(rh->lock);
    rh_put();
    return err;
}

void
dev_rawhid_fini(void)
{
    struct rh_dev *rh = __atomic_exchange_n(&rh_dev, NULL, __ATOMIC_SEQ_CST);

    if (rh == NULL)
        return;
    while (__atomic_load_n(&rh_users, __ATOMIC_ACQUIRE) != 0) {
        lkl_u32 w = 0;

        (void)lkl_host_wait_ms_teardown(&w, 0, 1);  /* nobody changes `w`: a 1 ms sleep while an API call finishes */
    }
    dev_virtio_cleanup(&rh->dev);           /* shutdown, then release frees `rh` */
}
