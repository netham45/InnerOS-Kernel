/*
 * dev_net.c - the guest's virtio-net card.  Behind it is the router of core/net/net_nat.c: a transmitted frame goes to one of its threads, which gives the
 * request back when it is done with it, and frames for the guest are written into the buffers the guest has posted (net_nat.h).
 *
 * The card takes unfinished checksums and segments up to 64 KiB in both directions and spreads a received frame over as many buffers as it needs, so a
 * bulk transfer costs one frame, one copy and one checksum-free pass per 64 KiB.  The driver must take those features: the router never computes a
 * checksum for a TCP segment or a datagram.
 */
#include "dev_internal.h"
#include "net_nat.h"

#define NET_F_CSUM         (1ull << 0)
#define NET_F_GUEST_CSUM   (1ull << 1)
#define NET_F_MAC          (1ull << 5)
#define NET_F_GUEST_TSO4   (1ull << 7)
#define NET_F_GUEST_TSO6   (1ull << 8)
#define NET_F_HOST_TSO4    (1ull << 11)
#define NET_F_HOST_TSO6    (1ull << 12)
#define NET_F_MRG_RXBUF    (1ull << 15)
#define NET_F_NEEDED       (NET_F_CSUM | NET_F_GUEST_CSUM | NET_F_GUEST_TSO4 | NET_F_GUEST_TSO6 | NET_F_MRG_RXBUF)
#define NET_CONFIG_LEN     12           /* mac[6], status, max_virtqueue_pairs, mtu */
#define NET_QUEUE_RX       0
#define NET_QUEUE_TX       1
#define NET_QUEUE_SIZE     256
#define NET_MAX_CHAIN      64           /* descriptors of one transmitted frame: Linux uses at most 19 */

static struct dev_net {
    struct dev_vdev dev;
    u8 config[NET_CONFIG_LEN];
    void *lock;                         /* lkl_host_hlock: the posted receive buffers */
    struct dev_vreq *posted;
    u32 room;                           /* bytes in them */
    u32 held;                           /* receive buffers the router is filling */
} *net;

static int
net_check_features(struct dev_vdev *dev)
{
    if ((dev->driver_features & ~dev->device_features) != 0 || (dev->driver_features & NET_F_NEEDED) != NET_F_NEEDED)
        return -LKL_EINVAL;
    return 0;
}

const lkl_u8 *
dev_net_mac(void)
{
    return net->config;
}

int
dev_net_rx_have(lkl_u32 bytes)
{
    return DEV_ATOMIC_LOAD(&net->room) >= bytes;
}

int
dev_net_rx_get(struct nat_rx *rx, lkl_u32 bytes)
{
    u32 got = 0;

    rx->n = 0;
    lkl_host_hlock_lock(net->lock);
    if (net->room >= bytes)
        while (got < bytes && rx->n < NAT_RX_BUFS && net->posted != NULL) {
            struct dev_vreq *req = net->posted;

            net->posted = req->next;
            rx->req[rx->n++] = req;
            got += req->total_len;
        }
    if (got < bytes) {                  /* too few, or too small to hold the frame in NAT_RX_BUFS of them */
        while (rx->n != 0) {
            struct dev_vreq *req = rx->req[--rx->n];

            req->next = net->posted;
            net->posted = req;
        }
    } else {
        DEV_ATOMIC_STORE(&net->room, net->room - got);
        DEV_ATOMIC_ADD(&net->held, 1);
    }
    lkl_host_hlock_unlock(net->lock);
    return rx->n != 0;
}

int
dev_net_rx_put(struct nat_rx *rx, lkl_u32 bytes)
{
    int irq = dev_virtio_req_complete_all(rx->req, rx->n, bytes);

    DEV_ATOMIC_SUB(&net->held, 1);
    if (net->dev.status == 0)
        lkl_host_wake(&net->held);
    return irq;
}

int
dev_net_tx_done(struct dev_vreq *req)
{
    return dev_virtio_req_complete_all(&req, 1, 0);
}

void
dev_net_irq(int here)
{
    dev_virtio_interrupt(&net->dev, here);
}

static int
net_enqueue(struct dev_vdev *dev, int q, struct dev_vreq *req)
{
    (void)dev;
    if (q == NET_QUEUE_TX) {
        DEV_ATOMIC_ADD(&dev_stats.net_tx_packets, 1);
        DEV_ATOMIC_ADD(&dev_stats.net_tx_bytes, req->total_len > NAT_VNET_HDR ? req->total_len - NAT_VNET_HDR : 0);
        lkl_nat_tx(req);
        return 0;
    }
    lkl_host_hlock_lock(net->lock);
    req->next = net->posted;
    net->posted = req;
    DEV_ATOMIC_STORE(&net->room, net->room + req->total_len);
    lkl_host_hlock_unlock(net->lock);
    lkl_nat_rx_ready();
    return 0;
}

/* The driver starts over: its buffers are void.  The router's threads may be writing into some; they are done within one copy. */
static void
net_reset(struct dev_vdev *dev)
{
    u32 held;

    dev->status = 0;
    lkl_host_hlock_lock(net->lock);
    net->posted = NULL;
    DEV_ATOMIC_STORE(&net->room, 0);
    lkl_host_hlock_unlock(net->lock);
    while ((held = DEV_ATOMIC_LOAD(&net->held)) != 0)
        (void)lkl_host_wait_ms_teardown(&net->held, held, 1);
    lkl_nat_reset();
}

static void
net_release(struct dev_vdev *dev)
{
    struct dev_net *n = (struct dev_net *)dev;

    if (n->lock != NULL)
        lkl_host_hlock_free(n->lock);
    dev_free(n);
}

static const struct dev_vdev_ops net_ops = {
    .check_features = net_check_features,
    .enqueue = net_enqueue,
    .reset = net_reset,
};

int
lkl_dev_net_add(void)
{
    static const u8 mac[6] = { 0x02, 0x4c, 0x4b, 0x4c, 0x00, 0x01 };
    struct dev_net *n;
    int err;

    if (dev_ki == NULL || net != NULL)
        return LKL_EINVAL;
    n = dev_alloc(sizeof(*n));
    if (n == NULL)
        return LKL_ENOMEM;
    n->lock = lkl_host_hlock_alloc();
    if (n->lock == NULL) {
        dev_free(n);
        return LKL_ENOMEM;
    }
    n->dev.device_id = DEV_VIRTIO_ID_NET;
    n->dev.device_features = NET_F_NEEDED | NET_F_MAC | NET_F_HOST_TSO4 | NET_F_HOST_TSO6 | 1ull << DEV_VIRTIO_F_INDIRECT_DESC;
    n->dev.config_data = n->config;
    n->dev.config_len = NET_CONFIG_LEN;
    n->dev.ops = &net_ops;
    n->dev.async = 1;
    n->dev.bufs_lazy = 1;
    n->dev.max_chain = NET_MAX_CHAIN;
    n->dev.release = net_release;
    dev_memcpy(n->config, mac, sizeof(mac));
    err = dev_virtio_setup(&n->dev, 2, NET_QUEUE_SIZE);
    if (err != 0) {
        net_release(&n->dev);
        return err;
    }
    net = n;
    return 0;
}

/* The router's threads are gone (lkl_net_fini). */
void
dev_net_fini(void)
{
    struct dev_net *n = net;

    net = NULL;
    if (n != NULL)
        dev_virtio_cleanup(&n->dev);
}
