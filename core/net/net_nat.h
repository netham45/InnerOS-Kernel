/*
 * net_nat.h - between the guest's virtual network card (core/dev/dev_net.c) and the gateway behind it (core/net/net_nat.c).
 *
 * A transmitted frame is the request that carries it (struct dev_vreq: virtio header + Ethernet frame in guest memory).  It stays the gateway's until
 * dev_net_tx_done().  A frame for the guest is written into buffers the guest posted: dev_net_rx_get() takes enough of them for one frame,
 * dev_net_rx_put() hands them over filled.  Nothing here allocates.
 *
 * Both hand-overs return whether the guest wants to be interrupted for it.  The caller then owes one dev_net_irq() for all it has handed over.
 */
#ifndef LKL_NET_NAT_H
#define LKL_NET_NAT_H

#include "lkl_core_abi.h"

struct dev_vreq;

#define NAT_VNET_HDR 12u                         /* struct virtio_net_hdr_mrg_rxbuf */
#define NAT_RX_BUFS 64u                          /* the most guest buffers one frame spreads over */

struct nat_rx {
    struct dev_vreq *req[NAT_RX_BUFS];
    lkl_u32 n;
};

/* ---- the card, called by the gateway's threads ---- */

/* Buffers for `bytes` (virtio header included): 1, or 0 when the guest has not posted enough. */
int  dev_net_rx_get(struct nat_rx *rx, lkl_u32 bytes);
/* The guest has posted room for `bytes` now (another thread may take it first). */
int  dev_net_rx_have(lkl_u32 bytes);
/* The frame in rx, `bytes` long in all. */
int  dev_net_rx_put(struct nat_rx *rx, lkl_u32 bytes);
int  dev_net_tx_done(struct dev_vreq *req);
/* `here`: the guest's handler and its network stack run on the calling thread, which must be a gateway thread without a lock or a frame in hand; else
 * another thread is woken for it. */
void dev_net_irq(int here);
const lkl_u8 *dev_net_mac(void);

/* ---- the gateway, called by the card on a guest thread; none of these sleeps ---- */

void lkl_nat_tx(struct dev_vreq *req);
/* The guest posted receive buffers. */
void lkl_nat_rx_ready(void);
/* The guest's driver starts over: requests not yet looked at are void. */
void lkl_nat_reset(void);

#endif
