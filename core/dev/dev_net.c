/*
 * dev_net.c - virtio-net "discard" device (K1).  The I/O layer of LKL's
 * packet netdev (src/lkl/netdev.c: bounded RX slot queue + transmit callback)
 * is replaced by nothing: every transmitted frame is completed and dropped,
 * and the RX queue never delivers (its buffers stay with the device).  The
 * real host-socket backend (K5) will replace the two queue handlers.
 */
#include "dev_internal.h"
#include "dev_net_nic.h"
#include "lkl_ft.h"
#include "lkl_target.h"
#if LKL_TARGET_NET_ICMP
#include "lkl_net.h"
#endif

#define VIRTIO_NET_F_MAC   5
#define NET_CONFIG_LEN     12           /* mac[6], status, max_virtqueue_pairs, mtu */
#define NET_QUEUE_RX       0
#define NET_QUEUE_TX       1
#define NET_HDR_LEN        12           /* struct virtio_net_hdr_mrg_rxbuf (VERSION_1) */

#define NET_RX_FIFO     8u              /* reply frames waiting for a guest RX buffer */
#define NET_FRAME_MAX   2048u           /* the largest guest frame this device reads (virtio_net_hdr + 1514 + slack) */

struct dev_net {
    struct dev_vdev dev;
    u8 config[NET_CONFIG_LEN];
    struct dev_net *next_net;
    /* the NAT variant (lkl_dev_net_add_nat): RX buffers the guest posted (held until a reply frame exists) and the replies waiting for a buffer */
    int nat;
    void *lock;                         /* lkl_host_hlock: held list, FIFO, flags */
    struct dev_vreq *held_head, *held_tail;
    u8 fifo[NET_RX_FIFO][LKL_NIC_MAX_FRAME];
    u16 fifo_len[NET_RX_FIFO];
    u32 rd, wr;                         /* indices count up */
    int draining, stopping;
    struct lkl_nic_cfg cfg;
    u64 replies, reply_drops;
};

static struct dev_net *net_list;

static int
net_check_features(struct dev_vdev *dev)
{
    return (dev->driver_features & ~dev->device_features) == 0 ? 0 : -LKL_EINVAL;
}

static int
net_enqueue(struct dev_vdev *dev, int q, struct dev_vreq *req)
{
    lkl_u64 ft0 = lkl_ft_tsc();

    (void)dev;
    if (q == NET_QUEUE_RX)
        return -1;                      /* nothing to deliver: keep the buffer */
    if (req->total_len > NET_HDR_LEN) {
        DEV_ATOMIC_ADD(&dev_stats.net_tx_packets, 1);
        DEV_ATOMIC_ADD(&dev_stats.net_tx_bytes, req->total_len - NET_HDR_LEN);
    }
    dev_virtio_req_complete(req, 0);
    LKL_FT_END("net.tx", ft0);
    return 0;
}

static const struct dev_vdev_ops net_vdev_ops = {
    .check_features = net_check_features,
    .enqueue = net_enqueue,
};

static void
net_release(struct dev_vdev *dev)
{
    dev_free(dev);                      /* dev is the first member of struct dev_net */
}

/* ---- the NAT variant: a virtual router answering ARP / DHCP / ICMP (core/dev/dev_net_nic.c), RX buffers held like virtio-input's ---------------------------------- */

/* One reply frame (no virtio_net_hdr) into a held RX buffer chain: the 12-byte header (num_buffers 1) then the frame, scattered over the writable descriptors. */
static int
net_rx_deliver(struct dev_net *n, struct dev_vreq *req, const u8 *frame, u32 flen)
{
    u8 hdr[NET_HDR_LEN];
    u32 i, done = 0, total = NET_HDR_LEN + flen, off;

    dev_memset(hdr, 0, sizeof(hdr));
    hdr[10] = 1;                        /* num_buffers (le16) */
    for (i = 0, off = 0; i < req->buf_count && i < DEV_VIRTIO_REQ_MAX_BUFS && done < total; i++) {
        u32 take, k;

        if (!req->buf_write[i])
            continue;
        take = req->buf[i].iov_len;
        if (take > total - done)
            take = total - done;
        for (k = 0; k < take; k++, off++) {
            u8 b = off < NET_HDR_LEN ? hdr[off] : frame[off - NET_HDR_LEN];

            ((volatile u8 *)req->buf[i].iov_base)[k] = b;
        }
        done += take;
    }
    if (!lkl_host_is_dead())
        dev_virtio_req_complete(req, done == total ? total : 0);
    if (done == total)
        __atomic_add_fetch(&n->replies, 1, __ATOMIC_RELAXED);
    return done == total;
}

static void
net_drain(struct dev_net *n)
{
    lkl_host_hlock_lock(n->lock);
    if (n->draining || n->stopping) {
        lkl_host_hlock_unlock(n->lock);
        return;
    }
    n->draining = 1;
    for (;;) {
        struct dev_vreq *req;
        u32 flen, slot;

        if (n->held_head == NULL || n->rd == n->wr || n->stopping) {
            n->draining = 0;
            lkl_host_hlock_unlock(n->lock);
            return;
        }
        req = n->held_head;
        n->held_head = req->next;
        if (n->held_head == NULL)
            n->held_tail = NULL;
        req->next = NULL;
        slot = n->rd % NET_RX_FIFO;
        flen = n->fifo_len[slot];
        lkl_host_hlock_unlock(n->lock);                 /* the slot stays ours until rd moves: net_queue_reply only fills slots wr - rd < NET_RX_FIFO, and one drainer runs at a time (draining) */
        {
            lkl_u64 ft0 = lkl_ft_tsc();
            int ft_ok = net_rx_deliver(n, req, n->fifo[slot], flen);

            LKL_FT_END("net.rx", ft0);              /* function timers: a reply frame copied into a held guest buffer + used ring + interrupt */
            if (ft_ok) {
                lkl_host_hlock_lock(n->lock);
                n->rd++;                    /* consumed only now: a buffer too small for the frame is handed back and the frame retried with the next one */
            } else {
                lkl_host_hlock_lock(n->lock);
            }
        }
    }
}

static void
net_queue_reply(struct dev_net *n, const u8 *frame, u32 flen)
{
    lkl_host_hlock_lock(n->lock);
    if (n->stopping || n->wr - n->rd >= NET_RX_FIFO) {
        n->reply_drops++;
        lkl_host_hlock_unlock(n->lock);
        return;
    }
    dev_memcpy(n->fifo[n->wr % NET_RX_FIFO], frame, flen);
    n->fifo_len[n->wr % NET_RX_FIFO] = (u16)flen;
    n->wr++;
    lkl_host_hlock_unlock(n->lock);
    net_drain(n);
}

#if LKL_TARGET_NET_ICMP
/* The ICMP proxy's sink (core/net/net_icmp.inc, on the lkl-net thread): a host's echo reply becomes an Ethernet frame built straight into the next RX FIFO slot (no stack copy) and is delivered
 * like any router reply.  1 = queued, 0 = dropped (FIFO full, shutting down, a message the builder refuses). */
static int
net_icmp_sink(void *ctx, const lkl_u8 src[4], lkl_u8 ttl, const lkl_u8 *icmp, lkl_u32 len)
{
    struct dev_net *n = ctx;
    u32 flen;

    lkl_host_hlock_lock(n->lock);
    if (n->stopping || n->wr - n->rd >= NET_RX_FIFO) {
        n->reply_drops++;
        lkl_host_hlock_unlock(n->lock);
        return 0;
    }
    flen = lkl_nic_icmp_frame(&n->cfg, n->config, src, ttl, icmp, len, n->fifo[n->wr % NET_RX_FIFO], LKL_NIC_MAX_FRAME);
    if (flen == 0) {
        lkl_host_hlock_unlock(n->lock);
        return 0;
    }
    n->fifo_len[n->wr % NET_RX_FIFO] = (u16)flen;
    n->wr++;
    lkl_host_hlock_unlock(n->lock);
    net_drain(n);
    return 1;
}

/* An echo request the router does not answer itself: forward it to the host or count why not. */
static void
net_icmp_forward(struct dev_net *n, const u8 *frame, u32 len)
{
    struct lkl_nic_echo e;

    switch (lkl_nic_icmp_classify(&n->cfg, frame, len, &e)) {
    case LKL_NIC_ECHO_FORWARD:     (void)lkl_net_icmp_echo(e.dst, e.icmp, e.icmp_len); break;
    case LKL_NIC_ECHO_REFUSE_DST:  lkl_net_icmp_refused(LKL_NET_ICMP_REFUSE_DST); break;
    case LKL_NIC_ECHO_REFUSE_FRAG: lkl_net_icmp_refused(LKL_NET_ICMP_REFUSE_FRAG); break;
    case LKL_NIC_ECHO_REFUSE_TTL:  lkl_net_icmp_refused(LKL_NET_ICMP_REFUSE_TTL); break;
    case LKL_NIC_ECHO_REFUSE_SIZE: lkl_net_icmp_refused(LKL_NET_ICMP_REFUSE_SIZE); break;
    default:                       break;
    }
}
#endif

/* A transmitted chain (virtio_net_hdr + Ethernet frame over the device-readable descriptors) -> the router's reply, if any. */
static void
net_nat_tx(struct dev_net *n, struct dev_vreq *req)
{
    u8 buf[NET_FRAME_MAX];
    u8 reply[LKL_NIC_MAX_REPLY];
    u32 i, got = 0, flen;

    for (i = 0; i < req->buf_count && i < DEV_VIRTIO_REQ_MAX_BUFS; i++) {
        u32 take = req->buf[i].iov_len;

        if (req->buf_write[i])
            continue;
        if (take > NET_FRAME_MAX - got)
            return;                     /* larger than the MTU allows: not ours to answer */
        dev_memcpy(buf + got, req->buf[i].iov_base, take);
        got += take;
    }
    if (got <= NET_HDR_LEN)
        return;
    flen = lkl_nic_handle(&n->cfg, buf + NET_HDR_LEN, got - NET_HDR_LEN, reply, sizeof(reply));
    if (flen != 0)
        net_queue_reply(n, reply, flen);
#if LKL_TARGET_NET_ICMP
    else
        net_icmp_forward(n, buf + NET_HDR_LEN, got - NET_HDR_LEN);
#endif
}

static int
net_nat_enqueue(struct dev_vdev *dev, int q, struct dev_vreq *req)
{
    struct dev_net *n = (struct dev_net *)dev;

    if (q == NET_QUEUE_TX) {
        lkl_u64 ft0 = lkl_ft_tsc();

        if (req->total_len > NET_HDR_LEN) {
            DEV_ATOMIC_ADD(&dev_stats.net_tx_packets, 1);
            DEV_ATOMIC_ADD(&dev_stats.net_tx_bytes, req->total_len - NET_HDR_LEN);
        }
        net_nat_tx(n, req);
        dev_virtio_req_complete(req, 0);
        LKL_FT_END("net.tx", ft0);      /* function timers: a transmitted frame handled by the virtual router + completion */
        return 0;
    }
    lkl_host_hlock_lock(n->lock);
    req->next = NULL;
    if (n->held_tail != NULL)
        n->held_tail->next = req;
    else
        n->held_head = req;
    n->held_tail = req;
    lkl_host_hlock_unlock(n->lock);
    net_drain(n);
    return 0;
}

static void
net_nat_reset(struct dev_vdev *dev)
{
    struct dev_net *n = (struct dev_net *)dev;

    lkl_host_hlock_lock(n->lock);
    n->held_head = n->held_tail = NULL; /* the driver's queue starts again: those buffers are void; waiting replies stay (a DHCP answer survives the driver's reset) */
    lkl_host_hlock_unlock(n->lock);
}

static void
net_nat_shutdown(struct dev_vdev *dev)
{
    struct dev_net *n = (struct dev_net *)dev;

    lkl_host_hlock_lock(n->lock);
    n->stopping = 1;
    n->held_head = n->held_tail = NULL;
    lkl_host_hlock_unlock(n->lock);
#if LKL_TARGET_NET_ICMP
    lkl_net_icmp_sink((lkl_net_icmp_sink_fn)0, n);     /* waits until the lkl-net thread is out of net_icmp_sink */
#endif
}

static void
net_nat_release(struct dev_vdev *dev)
{
    struct dev_net *n = (struct dev_net *)dev;

#if LKL_TARGET_NET_ICMP
    lkl_net_icmp_sink((lkl_net_icmp_sink_fn)0, n);
#endif
    if (n->lock != NULL)
        lkl_host_hlock_free(n->lock);
    dev_free(n);
}

static const struct dev_vdev_ops net_nat_ops = {
    .check_features = net_check_features,
    .enqueue = net_nat_enqueue,
    .shutdown = net_nat_shutdown,
    .reset = net_nat_reset,
};

/* The guest NIC of a target whose guests get their network from host sockets (LKL_TARGET_NET_NAT): a virtio-net device with a virtual router behind it
 * (DHCP lease of `guest_ipv4`, default 10.0.2.15; gateway 10.0.2.2; resolvers 1.1.1.1 / 8.8.8.8).  `guest_ipv4` may be NULL. */
int
lkl_dev_net_add_nat(const lkl_u8 *guest_ipv4, int *id_out)
{
    struct dev_net *n;
    int err;

    if (dev_ki == NULL)
        return LKL_EINVAL;
    n = dev_alloc(sizeof(*n));
    if (n == NULL)
        return LKL_ENOMEM;
    n->lock = lkl_host_hlock_alloc();
    if (n->lock == NULL) {
        dev_free(n);
        return LKL_ENOMEM;
    }
    n->nat = 1;
    lkl_nic_cfg_default(&n->cfg, guest_ipv4);
    n->dev.device_id = DEV_VIRTIO_ID_NET;
    n->dev.device_features = 1ull << VIRTIO_NET_F_MAC;
    n->dev.config_data = n->config;
    n->dev.config_len = NET_CONFIG_LEN;
    n->dev.ops = &net_nat_ops;
    n->dev.async = 1;
    n->dev.release = net_nat_release;
    n->config[0] = 0x02;
    n->config[1] = 0x4c; n->config[2] = 0x4b; n->config[3] = 0x4c;
    n->config[4] = 0x00; n->config[5] = 0x01;
    err = dev_virtio_setup(&n->dev, 2, 128);
    if (err != 0) {
        net_nat_release(&n->dev);
        return err;
    }
    n->next_net = net_list;
    net_list = n;
    if (id_out != NULL)
        *id_out = (int)n->dev.mmio_id;
#if LKL_TARGET_NET_ICMP
    lkl_net_icmp_sink(net_icmp_sink, n);
#endif
    return 0;
}

int
lkl_dev_net_add_discard(int *id_out)
{
    struct dev_net *n;
    int err;

    if (dev_ki == NULL)
        return LKL_EINVAL;
    n = dev_alloc(sizeof(*n));
    if (n == NULL)
        return LKL_ENOMEM;
    n->dev.device_id = DEV_VIRTIO_ID_NET;
    n->dev.device_features = 1ull << VIRTIO_NET_F_MAC;
    n->dev.config_data = n->config;
    n->dev.config_len = NET_CONFIG_LEN;
    n->dev.ops = &net_vdev_ops;
    n->dev.async = 0;
    n->dev.release = net_release;
    n->config[0] = 0x02;                /* locally administered, unicast */
    n->config[1] = 0x4c; n->config[2] = 0x4b; n->config[3] = 0x4c;  /* "LKL" */
    n->config[4] = 0x00; n->config[5] = 0x01;
    err = dev_virtio_setup(&n->dev, 2, 128);
    if (err != 0) {
        dev_free(n);
        return err;
    }
    n->next_net = net_list;
    net_list = n;
    if (id_out != NULL)
        *id_out = (int)n->dev.mmio_id;
    return 0;
}

void
dev_net_fini(void)
{
    struct dev_net *n;

    while ((n = net_list) != NULL) {
        net_list = n->next_net;
        dev_virtio_cleanup(&n->dev);
    }
}
