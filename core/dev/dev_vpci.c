/*
 * dev_vpci.c - modern virtio-PCI (virtio 1.x, "non-transitional") transport for a core/dev virtio device.
 *
 * Why: Mesa's Asahi Vulkan ICD accepts any virtio-gpu render node whose libdrm bustype is DRM_BUS_PLATFORM (a virtio-mmio parent) and then dereferences NULL;
 * a virtio-gpu-pci function (DRM_BUS_PCI, 1af4:1050) is what Venus expects.  Only the GPU moves to PCI; blk/net/snd stay virtio-mmio.
 *
 * The LKL kernel side is arch/lkl/drivers/pci.c: it scans ONE device (bus 0 devfn 0) through lkl_dev_pci_ops, overrides the BAR resources whose probed
 * base is nonzero with the address resource_alloc() returns, takes the device's irq from lkl_get_free_irq() (irq_init), and uses map_page() as the DMA
 * address of a kernel pointer (identity: LKL "physical" == kernel virtual).  Everything is INTx; there is no MSI/MSI-X (msi_init stays NULL).
 *
 * Layout (virtio 1.x capabilities, one vendor capability each, config space capabilities list at 0x40):
 *   BAR0  32-bit memory, 16 KiB, registered in the dev_iomem registry (so ioremap/iomem_access reach it like a virtio-mmio window):
 *         0x0000 common cfg (struct virtio_pci_common_cfg, 56 bytes)   0x1000 ISR (1 byte, read clears)
 *         0x2000 device cfg (config_data)                              0x3000 notify (queue q at 0x3000 + 4*q; notify_off_multiplier = 4)
 *   BAR2/3  64-bit prefetchable memory, size = round-up-pow2(shm region 1 length): NOT in the registry; resource_alloc(2) returns the region base
 *         (the identity window address the virtio-gpu host_visible_region adds its offset to).  Present only when the device has a shm region.
 * The register file is a re-expression of the virtio-mmio one: the feature / status / queue logic is shared through dev_virtio_*() (dev_virtio.c).
 *
 * Every guest-reachable access (config space, BAR0) is validated by width and bound; a failed access returns a negative errno and changes nothing.
 */
#include "dev_internal.h"

#define VPCI_VENDOR          0x1af4u
#define VPCI_DEVICE_BASE     0x1040u        /* modern ids: 0x1040 + virtio device id */
#define VPCI_SUBSYS_VENDOR   0x1af4u
#define VPCI_SUBSYS_DEVICE   0x1100u
#define VPCI_REVISION        1u
#define VPCI_CLASS           0x038000u      /* display controller, other (not VGA) */
#define VPCI_CFG_SIZE        256

/* PCI config space */
#define PCI_COMMAND_MASK     0x0406u        /* memory space, bus master, INTx disable (stored, not acted on) */
#define PCI_STATUS_CAPLIST   0x0010u
#define PCI_BAR0             0x10
#define PCI_BAR2             0x18
#define PCI_BAR3             0x1c
#define PCI_CAP_PTR          0x40
#define BAR2_FLAGS           0x0cu          /* 64-bit memory, prefetchable */
#define BAR0_INIT            0x10000000u
#define BAR2_INIT            0x20000000ull

/* virtio vendor capabilities */
#define VIRTIO_PCI_CAP_COMMON_CFG   1u
#define VIRTIO_PCI_CAP_NOTIFY_CFG   2u
#define VIRTIO_PCI_CAP_ISR_CFG      3u
#define VIRTIO_PCI_CAP_DEVICE_CFG   4u
#define VIRTIO_PCI_CAP_SHARED_MEMORY_CFG 8u
#define VPCI_SHM_ID                 1u      /* the region virtio-gpu calls VIRTIO_GPU_SHM_ID_HOST_VISIBLE */
#define NOTIFY_MULTIPLIER           4u

/* BAR0 sub-regions */
#define BAR0_COMMON     0x0000
#define BAR0_ISR        0x1000
#define BAR0_DEVICE     0x2000
#define BAR0_NOTIFY     0x3000
#define BAR0_SUB_SIZE   0x1000
#define COMMON_SIZE     56

/* struct virtio_pci_common_cfg */
#define C_DEV_FEAT_SEL   0x00
#define C_DEV_FEAT       0x04
#define C_DRV_FEAT_SEL   0x08
#define C_DRV_FEAT       0x0c
#define C_MSIX_CONFIG    0x10
#define C_NUM_QUEUES     0x12
#define C_STATUS         0x14
#define C_CONFIG_GEN     0x15
#define C_Q_SEL          0x16
#define C_Q_SIZE         0x18
#define C_Q_MSIX         0x1a
#define C_Q_ENABLE       0x1c
#define C_Q_NOTIFY_OFF   0x1e
#define C_Q_DESC_LO      0x20
#define C_Q_DESC_HI      0x24
#define C_Q_AVAIL_LO     0x28
#define C_Q_AVAIL_HI     0x2c
#define C_Q_USED_LO      0x30
#define C_Q_USED_HI      0x34
#define NO_VECTOR        0xffffu

#define ISR_QUEUE        0x1u               /* the same bit numbers as the mmio interrupt status */
#define ISR_CONFIG       0x2u

struct vpci {
    char name[16];
    u32 command;                            /* 16 bit */
    u32 cache_line, int_line;               /* 8 bit, writable and otherwise unused */
    u32 bar0, bar2_lo, bar2_hi;
    int has_shm;
    u64 shm_base, shm_len, bar2_size;
};

/* The one PCI function.  The kernel's PCI layer is handed this device only. */
static struct dev_vdev *vpci_slot;

static inline struct vpci *
vp_of(struct dev_vdev *dev)
{
    return dev->pci;
}

static u64
load_val(const void *p, int size)
{
    u64 v = 0;

    dev_memcpy(&v, p, (unsigned long)size);     /* little-endian host */
    return v;
}

static void
store_val(void *p, int size, u64 v)
{
    dev_memcpy(p, &v, (unsigned long)size);
}

static int
width_ok(int size)
{
    return size == 1 || size == 2 || size == 4;
}

/* ---- BAR geometry ---------------------------------------------------------------------------------------------------------------------------- */

static u64
bar2_mask(const struct vpci *vp)
{
    return ~(vp->bar2_size - 1);
}

static u32 bar0_mask(void) { return ~(u32)(DEV_VPCI_BAR0_SIZE - 1); }

/* ---- config space ----------------------------------------------------------------------------------------------------------------------------- */

static void put8(u8 *img, int off, u32 v) { img[off] = (u8)v; }
static void put16(u8 *img, int off, u32 v) { img[off] = (u8)v; img[off + 1] = (u8)(v >> 8); }
static void put32(u8 *img, int off, u32 v) { put16(img, off, v & 0xffffu); put16(img, off + 2, v >> 16); }

/* One virtio_pci_cap at `pos`: returns the position of the next one. */
static int
put_cap(u8 *img, int pos, int len, u32 type, u32 bar, u32 id, u32 offset, u32 length, int more)
{
    put8(img, pos + 0, 0x09);                   /* PCI_CAP_ID_VNDR */
    put8(img, pos + 1, more ? (u32)(pos + len) : 0);
    put8(img, pos + 2, (u32)len);
    put8(img, pos + 3, type);
    put8(img, pos + 4, bar);
    put8(img, pos + 5, id);
    put32(img, pos + 8, offset);
    put32(img, pos + 12, length);
    return pos + len;
}

/* The whole 256-byte config space as the guest sees it right now. */
static void
build_cfg(struct dev_vdev *dev, u8 *img)
{
    struct vpci *vp = vp_of(dev);
    int pos = PCI_CAP_PTR;
    int has_dev_cfg = dev->config_len > 0;

    dev_memset(img, 0, VPCI_CFG_SIZE);
    put16(img, 0x00, VPCI_VENDOR);
    put16(img, 0x02, VPCI_DEVICE_BASE + dev->device_id);
    put16(img, 0x04, vp->command);
    put16(img, 0x06, PCI_STATUS_CAPLIST);
    put32(img, 0x08, (VPCI_CLASS << 8) | VPCI_REVISION);
    put8(img, 0x0c, vp->cache_line);
    put8(img, 0x0e, 0);                         /* header type 0, single function */
    put32(img, PCI_BAR0, vp->bar0);
    if (vp->has_shm) {
        put32(img, PCI_BAR2, vp->bar2_lo | BAR2_FLAGS);
        put32(img, PCI_BAR3, vp->bar2_hi);
    }
    put16(img, 0x2c, VPCI_SUBSYS_VENDOR);
    put16(img, 0x2e, VPCI_SUBSYS_DEVICE);
    put8(img, 0x34, PCI_CAP_PTR);
    put8(img, 0x3c, vp->int_line);
    put8(img, 0x3d, 1);                         /* INTA# */
    pos = put_cap(img, pos, 16, VIRTIO_PCI_CAP_COMMON_CFG, 0, 0, BAR0_COMMON, COMMON_SIZE, 1);
    {
        int at = pos;

        pos = put_cap(img, pos, 20, VIRTIO_PCI_CAP_NOTIFY_CFG, 0, 0, BAR0_NOTIFY, BAR0_SUB_SIZE, 1);
        put32(img, at + 16, NOTIFY_MULTIPLIER);
    }
    pos = put_cap(img, pos, 16, VIRTIO_PCI_CAP_ISR_CFG, 0, 0, BAR0_ISR, 1, has_dev_cfg || vp->has_shm);
    if (has_dev_cfg)
        pos = put_cap(img, pos, 16, VIRTIO_PCI_CAP_DEVICE_CFG, 0, 0, BAR0_DEVICE, (u32)dev->config_len, vp->has_shm);
    if (vp->has_shm) {
        put_cap(img, pos, 24, VIRTIO_PCI_CAP_SHARED_MEMORY_CFG, 2, VPCI_SHM_ID, 0, (u32)vp->shm_len, 0);
        put32(img, pos + 16, 0);                /* offset_hi: the region starts at the BAR base */
        put32(img, pos + 20, (u32)(vp->shm_len >> 32));
    }
}

static u32
img_dword(const u8 *img, int off)
{
    return (u32)img[off] | (u32)img[off + 1] << 8 | (u32)img[off + 2] << 16 | (u32)img[off + 3] << 24;
}

/* Apply a write of the bytes selected by `be` (0xff per byte) of the dword at `off`.  Everything not modelled ignores the write. */
static void
cfg_write_dword(struct dev_vdev *dev, const u8 *img, int off, u32 val, u32 be)
{
    struct vpci *vp = vp_of(dev);
    u32 merged = (img_dword(img, off) & ~be) | (val & be);

    switch (off) {
    case 0x04:
        if (be & 0xffffu)
            vp->command = merged & PCI_COMMAND_MASK;        /* the status half is read-only here */
        break;
    case 0x0c:
        if (be & 0xffu)
            vp->cache_line = merged & 0xffu;
        break;
    case PCI_BAR0:
        vp->bar0 = merged & bar0_mask();
        break;
    case PCI_BAR2:
        if (vp->has_shm)
            vp->bar2_lo = merged & (u32)bar2_mask(vp) & 0xfffffff0u;
        break;
    case PCI_BAR3:
        if (vp->has_shm)
            vp->bar2_hi = merged & (u32)(bar2_mask(vp) >> 32);
        break;
    case 0x3c:
        if (be & 0xffu)
            vp->int_line = merged & 0xffu;
        break;
    default:
        break;
    }
}

static int
vpci_cfg_read(struct dev_vdev *dev, int where, int size, void *val)
{
    u8 img[VPCI_CFG_SIZE];
    u32 v = 0;
    int i;

    if (!width_ok(size) || where < 0)
        return -LKL_EINVAL;
    build_cfg(dev, img);
    for (i = 0; i < size; i++) {
        int at = where + i;
        u32 b = at < VPCI_CFG_SIZE ? img[at] : 0xffu;       /* beyond the modelled space: all ones, like an absent function's bus */

        v |= b << (8 * i);
    }
    *(u32 *)val = v;
    return size;
}

static int
vpci_cfg_write(struct dev_vdev *dev, int where, int size, const void *val)
{
    u8 img[VPCI_CFG_SIZE];
    u32 v, first, last, d;

    if (!width_ok(size) || where < 0)
        return -LKL_EINVAL;
    if (where >= VPCI_CFG_SIZE)
        return size;                                        /* ignored */
    v = *(const u32 *)val;
    build_cfg(dev, img);
    first = (u32)where & ~3u;
    last = (u32)(where + size - 1) & ~3u;
    for (d = first; d <= last && d < VPCI_CFG_SIZE; d += 4) {
        u32 dv = 0, be = 0;
        int i;

        for (i = 0; i < size; i++) {
            u32 at = (u32)(where + i);

            if ((at & ~3u) != d)
                continue;
            dv |= ((v >> (8 * i)) & 0xffu) << (8 * (at & 3u));
            be |= 0xffu << (8 * (at & 3u));
        }
        cfg_write_dword(dev, img, (int)d, dv, be);
    }
    return size;
}

/* ---- BAR0: common cfg ------------------------------------------------------------------------------------------------------------------------- */

/* Value of the selected queue's 64-bit address registers; q is valid. */
static u64
q_addr(struct dev_vdev *dev, int field)
{
    return dev_virtio_queue_get(dev, dev->queue_sel, field);
}

static int
common_read(struct dev_vdev *dev, int off, void *res, int size)
{
    int qvalid = dev->queue_sel < dev->nqueues;
    u32 q = dev->queue_sel;
    u64 v;

    switch (off) {
    case C_DEV_FEAT_SEL: if (size != 4) return -LKL_EINVAL; v = dev->device_features_sel; break;
    case C_DEV_FEAT:     if (size != 4) return -LKL_EINVAL; v = dev_virtio_features_read(dev); break;
    case C_DRV_FEAT_SEL: if (size != 4) return -LKL_EINVAL; v = dev->driver_features_sel; break;
    case C_DRV_FEAT:
        if (size != 4)
            return -LKL_EINVAL;
        v = dev->driver_features_sel ? (u32)(dev->driver_features >> 32) : (u32)dev->driver_features;
        break;
    case C_MSIX_CONFIG:  if (size != 2) return -LKL_EINVAL; v = NO_VECTOR; break;
    case C_NUM_QUEUES:   if (size != 2) return -LKL_EINVAL; v = dev->nqueues; break;
    case C_STATUS:       if (size != 1) return -LKL_EINVAL; v = dev->status & 0xffu; break;
#ifdef LKL_SMP
    case C_CONFIG_GEN:   if (size != 1) return -LKL_EINVAL; v = __atomic_load_n(&dev->config_gen, __ATOMIC_ACQUIRE) & 0xffu; break;
#else
    case C_CONFIG_GEN:   if (size != 1) return -LKL_EINVAL; v = dev->config_gen & 0xffu; break;
#endif
    case C_Q_SEL:        if (size != 2) return -LKL_EINVAL; v = dev->queue_sel & 0xffffu; break;
    case C_Q_SIZE:
        if (size != 2)
            return -LKL_EINVAL;
        /* before the driver writes a size the register reads as the maximum (virtio 1.x 4.1.4.3); an absent queue reads 0 */
        v = !qvalid ? 0 : dev_virtio_queue_get(dev, q, DEV_VQ_NUM) ? dev_virtio_queue_get(dev, q, DEV_VQ_NUM) : dev_virtio_queue_get(dev, q, DEV_VQ_NUM_MAX);
        break;
    case C_Q_MSIX:       if (size != 2) return -LKL_EINVAL; v = NO_VECTOR; break;
    case C_Q_ENABLE:     if (size != 2) return -LKL_EINVAL; v = qvalid ? dev_virtio_queue_get(dev, q, DEV_VQ_READY) : 0; break;
    case C_Q_NOTIFY_OFF: if (size != 2) return -LKL_EINVAL; v = qvalid ? q : 0; break;
    case C_Q_DESC_LO:
    case C_Q_AVAIL_LO:
    case C_Q_USED_LO: {
        int f = off == C_Q_DESC_LO ? DEV_VQ_DESC : off == C_Q_AVAIL_LO ? DEV_VQ_AVAIL : DEV_VQ_USED;

        if (size != 4 && size != 8)
            return -LKL_EINVAL;
        v = qvalid ? q_addr(dev, f) : 0;
        if (size == 4)
            v = (u32)v;
        break;
    }
    case C_Q_DESC_HI:
    case C_Q_AVAIL_HI:
    case C_Q_USED_HI: {
        int f = off == C_Q_DESC_HI ? DEV_VQ_DESC : off == C_Q_AVAIL_HI ? DEV_VQ_AVAIL : DEV_VQ_USED;

        if (size != 4)
            return -LKL_EINVAL;
        v = qvalid ? (u32)(q_addr(dev, f) >> 32) : 0;
        break;
    }
    default:
        return -LKL_EINVAL;
    }
    store_val(res, size, v);
    return 0;
}

static int
common_write(struct dev_vdev *dev, int off, const void *res, int size)
{
    u64 v = load_val(res, size);
    u32 q = dev->queue_sel;

    switch (off) {
    case C_DEV_FEAT_SEL:
        if (size != 4 || v > 1)
            return -LKL_EINVAL;
        dev->device_features_sel = (u32)v;
        return 0;
    case C_DRV_FEAT_SEL:
        if (size != 4 || v > 1)
            return -LKL_EINVAL;
        dev->driver_features_sel = (u32)v;
        return 0;
    case C_DRV_FEAT:
        if (size != 4)
            return -LKL_EINVAL;
        dev_virtio_features_write(dev, (u32)v);
        return 0;
    case C_MSIX_CONFIG:
        if (size != 2)
            return -LKL_EINVAL;
        return 0;                               /* no MSI-X: the vector always reads NO_VECTOR */
    case C_STATUS:
        if (size != 1)
            return -LKL_EINVAL;
        if (v == 0)
            dev_virtio_reset(dev);
        else
            dev_virtio_status_set(dev, (u32)v);
        return 0;
    case C_Q_SEL:
        if (size != 2)
            return -LKL_EINVAL;
        dev->queue_sel = (u32)v;
        return 0;
    case C_NUM_QUEUES:
    case C_DEV_FEAT:
    case C_CONFIG_GEN:
    case C_Q_NOTIFY_OFF:
        return -LKL_EINVAL;                     /* read-only */
    default:
        break;
    }
    /* Everything below addresses the selected queue. */
    switch (off) {
    case C_Q_SIZE:
        if (size != 2)
            return -LKL_EINVAL;
        return dev_virtio_queue_set(dev, q, DEV_VQ_NUM, v);
    case C_Q_MSIX:
        if (size != 2)
            return -LKL_EINVAL;
        return q < dev->nqueues ? 0 : -LKL_EINVAL;
    case C_Q_ENABLE:
        if (size != 2 || v > 1)
            return -LKL_EINVAL;
        return dev_virtio_queue_set(dev, q, DEV_VQ_READY, v);
    case C_Q_DESC_LO:
    case C_Q_AVAIL_LO:
    case C_Q_USED_LO: {
        int f = off == C_Q_DESC_LO ? DEV_VQ_DESC : off == C_Q_AVAIL_LO ? DEV_VQ_AVAIL : DEV_VQ_USED;

        if (size != 4 && size != 8)
            return -LKL_EINVAL;
        if (q >= dev->nqueues)
            return -LKL_EINVAL;
        if (size == 8)
            return dev_virtio_queue_set(dev, q, f, v);
        return dev_virtio_queue_set(dev, q, f, (q_addr(dev, f) & 0xFFFFFFFF00000000ull) | (u32)v);
    }
    case C_Q_DESC_HI:
    case C_Q_AVAIL_HI:
    case C_Q_USED_HI: {
        int f = off == C_Q_DESC_HI ? DEV_VQ_DESC : off == C_Q_AVAIL_HI ? DEV_VQ_AVAIL : DEV_VQ_USED;

        if (size != 4)
            return -LKL_EINVAL;
        if (q >= dev->nqueues)
            return -LKL_EINVAL;
        return dev_virtio_queue_set(dev, q, f, (q_addr(dev, f) & 0x00000000FFFFFFFFull) | (v << 32));
    }
    default:
        return -LKL_EINVAL;
    }
}

/* ---- BAR0 dispatch ---------------------------------------------------------------------------------------------------------------------------- */

static int
bar0_read_unlocked(void *data, int offset, void *res, int size)
{
    struct dev_vdev *dev = data;

    if (offset < 0 || size <= 0 || size > 8)
        return -LKL_EINVAL;
    if (offset < BAR0_COMMON + COMMON_SIZE)
        return common_read(dev, offset - BAR0_COMMON, res, size);
    if (offset >= BAR0_ISR && offset < BAR0_ISR + BAR0_SUB_SIZE) {
        u32 isr;

        if (offset != BAR0_ISR || size != 1)
            return -LKL_EINVAL;
        /* reading the ISR acknowledges it: the interrupt latch (mmio INT_VRING / INT_CONFIG) is cleared atomically with the read */
        {
#ifdef LKL_SMP
            u32 old = dev_virtio_irq_ack(dev, ISR_QUEUE | ISR_CONFIG);
#else
            u32 old = __atomic_fetch_and(&dev->int_status, ~(ISR_QUEUE | ISR_CONFIG), __ATOMIC_ACQ_REL);

            dev_virtio_irq_acked(dev, old, ISR_QUEUE | ISR_CONFIG);
#endif

            isr = old & (ISR_QUEUE | ISR_CONFIG);
        }
        store_val(res, 1, isr);
        return 0;
    }
    if (offset >= BAR0_DEVICE && offset < BAR0_DEVICE + BAR0_SUB_SIZE) {
        int rel = offset - BAR0_DEVICE;

        if (dev->config_len <= 0 || rel + size > dev->config_len)
            return -LKL_EINVAL;
        dev_cfg_read(res, (char *)dev->config_data + rel, (unsigned long)size);
        return 0;
    }
    if (offset >= BAR0_NOTIFY && offset < BAR0_NOTIFY + BAR0_SUB_SIZE) {
        if (size != 1 && size != 2 && size != 4)
            return -LKL_EINVAL;
        store_val(res, size, 0);                /* the notify area is write-only; it reads as zero */
        return 0;
    }
    return -LKL_EINVAL;
}

static int
bar0_write_unlocked(void *data, int offset, void *res, int size)
{
    struct dev_vdev *dev = data;

    if (offset < 0 || size <= 0 || size > 8)
        return -LKL_EINVAL;
    if (offset < BAR0_COMMON + COMMON_SIZE)
        return common_write(dev, offset - BAR0_COMMON, res, size);
    if (offset >= BAR0_DEVICE && offset < BAR0_DEVICE + BAR0_SUB_SIZE) {
        int rel = offset - BAR0_DEVICE;
#ifdef LKL_SMP
        int i;
#endif

        if (dev->config_len <= 0 || rel + size > dev->config_len)
            return -LKL_EINVAL;
#ifdef LKL_SMP
        if (dev->device_id == DEV_VIRTIO_ID_GPU &&
            (rel < 4 || rel + size > 8))
            return -LKL_EINVAL;
#endif
#ifdef LKL_SMP
        for (i = 0; i < size; i++)
            __atomic_store_n((u8 *)dev->config_data + rel + i, ((u8 *)res)[i], __ATOMIC_RELAXED);
#else
        dev_memcpy((char *)dev->config_data + rel, res, (unsigned long)size);
#endif
        if (dev->ops->config_write != NULL)
            dev->ops->config_write(dev, rel, size);
        return 0;
    }
    if (offset >= BAR0_NOTIFY && offset < BAR0_NOTIFY + BAR0_SUB_SIZE) {
        u32 q = (u32)(offset - BAR0_NOTIFY) / NOTIFY_MULTIPLIER;    /* the address selects the queue (queue_notify_off == index) */

        if (q >= dev->nqueues)
            return -LKL_EINVAL;
        dev_virtio_process_queue(dev, q);
        return 0;
    }
    return -LKL_EINVAL;                         /* the ISR is read-only; the rest of BAR0 does not exist */
}

static int
bar0_read(void *data, int offset, void *res, int size)
{
#ifdef LKL_SMP
    struct dev_vdev *dev = data;
    int ret;

    dev_ops->mutex_lock(dev->reg_lock);
    ret = bar0_read_unlocked(data, offset, res, size);
    dev_ops->mutex_unlock(dev->reg_lock);
    return ret;
#else
    return bar0_read_unlocked(data, offset, res, size);
#endif
}

static int
bar0_write(void *data, int offset, void *res, int size)
{
#ifdef LKL_SMP
    struct dev_vdev *dev = data;
    int ret;

    if (offset >= BAR0_NOTIFY && offset < BAR0_NOTIFY + BAR0_SUB_SIZE)
        return bar0_write_unlocked(data, offset, res, size);
    dev_ops->mutex_lock(dev->reg_lock);
    ret = bar0_write_unlocked(data, offset, res, size);
    dev_ops->mutex_unlock(dev->reg_lock);
    return ret;
#else
    return bar0_write_unlocked(data, offset, res, size);
#endif
}

const struct dev_iomem_ops dev_vpci_iomem_ops = {
    .read = bar0_read,
    .write = bar0_write,
};

/* ---- lkl_dev_pci_ops -------------------------------------------------------------------------------------------------------------------------- */

static int
name_eq(const char *a, const char *b)
{
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static struct dev_vdev *
slot_dev(struct lkl_pci_dev *p)
{
    struct dev_vdev *dev = (struct dev_vdev *)p;

    return dev != NULL && dev == vpci_slot && dev->pci != NULL ? dev : NULL;
}

static void
reset_config(struct vpci *vp)
{
    u64 base;

    vp->command = 0;
    vp->cache_line = 0;
    vp->int_line = 0;
    vp->bar0 = BAR0_INIT & bar0_mask();
    vp->bar2_lo = vp->bar2_hi = 0;
    if (vp->has_shm) {
        /* nonzero, aligned to the BAR size (the kernel's override only touches a BAR whose probed base is nonzero) */
        base = vp->bar2_size > BAR2_INIT ? vp->bar2_size : BAR2_INIT;
        vp->bar2_lo = (u32)base & (u32)bar2_mask(vp) & 0xfffffff0u;
        vp->bar2_hi = (u32)(base >> 32) & (u32)(bar2_mask(vp) >> 32);
    }
}

static struct lkl_pci_dev *
op_add(const char *name, void *kernel_ram, unsigned long ram_size)
{
    struct dev_vdev *dev = vpci_slot;

    (void)kernel_ram;
    (void)ram_size;
    if (name == NULL || dev == NULL || dev->pci == NULL || !name_eq(name, vp_of(dev)->name))
        return NULL;
    reset_config(vp_of(dev));               /* a (re)started kernel finds the function as it powered up */
    return (struct lkl_pci_dev *)dev;
}

static void
op_remove(struct lkl_pci_dev *p)
{
    struct dev_vdev *dev = slot_dev(p);

    if (dev != NULL)
        __atomic_store_n(&dev->irq, -1, __ATOMIC_RELEASE);    /* the kernel is going away: nothing may trigger its irq any more */
}

static int
op_irq_init(struct lkl_pci_dev *p, int irq)
{
    struct dev_vdev *dev = slot_dev(p);

    if (dev == NULL || irq <= 0)
        return -LKL_EINVAL;
    __atomic_store_n(&dev->irq, irq, __ATOMIC_RELEASE);      /* the irq source was allocated at setup; irq_fire follows this number */
    return 0;
}

static int
op_read(struct lkl_pci_dev *p, int where, int size, void *val)
{
    struct dev_vdev *dev = slot_dev(p);

    if (dev == NULL || val == NULL)
        return -LKL_EINVAL;
#ifdef LKL_SMP
    {
        int ret;

        dev_ops->mutex_lock(dev->reg_lock);
        ret = vpci_cfg_read(dev, where, size, val);
        dev_ops->mutex_unlock(dev->reg_lock);
        return ret;
    }
#else
    return vpci_cfg_read(dev, where, size, val);
#endif
}

static int
op_write(struct lkl_pci_dev *p, int where, int size, void *val)
{
    struct dev_vdev *dev = slot_dev(p);

    if (dev == NULL || val == NULL)
        return -LKL_EINVAL;
#ifdef LKL_SMP
    {
        int ret;

        dev_ops->mutex_lock(dev->reg_lock);
        ret = vpci_cfg_write(dev, where, size, val);
        dev_ops->mutex_unlock(dev->reg_lock);
        return ret;
    }
#else
    return vpci_cfg_write(dev, where, size, val);
#endif
}

static void *
op_resource_alloc(struct lkl_pci_dev *p, unsigned long resource_size, int resource_index)
{
    struct dev_vdev *dev = slot_dev(p);
    struct vpci *vp;

    if (dev == NULL)
        return NULL;
    vp = vp_of(dev);
    if (resource_index == 0 && resource_size == DEV_VPCI_BAR0_SIZE)
        return dev->base;                       /* the iomem token: ioremap/iomem_access address the window through it */
    if (resource_index == 2 && vp->has_shm && resource_size == vp->bar2_size)
        return (void *)(unsigned long)vp->shm_base;     /* identity window: Linux physical == the address the device's region op reports */
    return NULL;                                /* the kernel marks the resource disabled */
}

static unsigned long long
op_map_page(struct lkl_pci_dev *p, void *vaddr, unsigned long size)
{
    (void)p;
    (void)size;
    return (unsigned long long)(unsigned long)vaddr;        /* identity: LKL physical == kernel virtual */
}

static void
op_unmap_page(struct lkl_pci_dev *p, unsigned long long dma_handle, unsigned long size)
{
    (void)p;
    (void)dma_handle;
    (void)size;
}

static struct lkl_dev_pci_ops vpci_pci_ops = {
    .add = op_add,
    .remove = op_remove,
    .irq_init = op_irq_init,
    .msi_init = NULL,
    .msi_teardown = NULL,
    .read = op_read,
    .write = op_write,
    .resource_alloc = op_resource_alloc,
    .map_page = op_map_page,
    .unmap_page = op_unmap_page,
};

struct lkl_dev_pci_ops *
dev_vpci_pci_ops(void)
{
    return &vpci_pci_ops;
}

/* ---- slot ownership ----------------------------------------------------------------------------------------------------------------------------- */

static int
name_ok(const char *name)
{
    int n;

    for (n = 0; name[n] != '\0'; n++) {
        char c = name[n];

        if (n >= (int)sizeof(((struct vpci *)0)->name) - 1)
            return 0;
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return 0;
    }
    return n > 0;
}

int
dev_vpci_attach(struct dev_vdev *dev, const char *name)
{
    struct vpci *vp;
    u64 base = 0, len = 0, bar = 1;
    int i;

    if (vpci_slot != NULL)
        return LKL_EBUSY;                       /* LKL's PCI layer has one function */
    if (name == NULL || !name_ok(name) || dev->config_len < 0 || dev->config_len > BAR0_SUB_SIZE)
        return LKL_EINVAL;
    vp = dev_alloc(sizeof(*vp));
    if (vp == NULL)
        return LKL_ENOMEM;
    for (i = 0; name[i] != '\0'; i++)
        vp->name[i] = name[i];
    if (dev->ops != NULL && dev->ops->shm_region != NULL && dev->ops->shm_region(dev, VPCI_SHM_ID, &base, &len) == 0 && len != 0) {
        if (len > (1ull << 62)) {
            dev_free(vp);
            return LKL_EINVAL;
        }
        while (bar < len)
            bar <<= 1;
        vp->has_shm = 1;
        vp->shm_base = base;
        vp->shm_len = len;
        vp->bar2_size = bar;
    }
    reset_config(vp);
    dev->pci = vp;
    vpci_slot = dev;
    return 0;
}

void
dev_vpci_detach(struct dev_vdev *dev)
{
    if (vpci_slot == dev)
        vpci_slot = NULL;
    if (dev->pci != NULL) {
        dev_free(dev->pci);
        dev->pci = NULL;
    }
}

void
dev_vpci_reset(void)
{
    vpci_slot = NULL;
}
