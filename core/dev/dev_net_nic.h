/*
 * dev_net_nic.h - the "virtual router" of the guest's virtio-net device (core/dev/dev_net.c, LKL_TARGET_NET_NAT).
 *
 * The guest's sockets never use the NIC (every AF_INET/AF_INET6 stream and datagram socket is a host socket, core/net/net_sock.c), so the NIC only has to look like a
 * configured link to stock network management: NetworkManager / systemd-networkd / dhclient must obtain an address, a default route and DNS servers by DHCP, find the
 * gateway by ARP and may ping it.  This module answers exactly that, per transmitted Ethernet frame, with at most one reply frame:
 *   ARP request for the gateway   -> ARP reply (the gateway MAC)
 *   DHCP DISCOVER / REQUEST / INFORM -> OFFER / ACK (or NAK for a request of another address); RELEASE / DECLINE are ignored
 *   ICMP echo request to the gateway -> echo reply
 * Everything else (IPv6, mDNS, ARP probes of the guest's own address, traffic to other hosts) gets no reply.  Pure functions: no allocation, no global state, no libc.
 */
#ifndef LKL_DEV_NET_NIC_H
#define LKL_DEV_NET_NIC_H

#include "lkl_core_abi.h"

struct lkl_nic_cfg {
    lkl_u8  guest_ip[4];                /* the address DHCP leases (the BOOT netdev_ipv4, default 10.0.2.15) */
    lkl_u8  gw_ip[4];                   /* the router / DHCP server (default 10.0.2.2) */
    lkl_u8  mask[4];                    /* default 255.255.255.0 */
    lkl_u8  dns[2][4];                  /* resolvers handed out (default 1.1.1.1, 8.8.8.8); the guest reaches them through host sockets */
    lkl_u8  gw_mac[6];                  /* default 52:55:0a:00:02:02 */
    lkl_u32 lease_s;                    /* default 86400 */
};

/* Defaults (QEMU user-mode network numbering); `guest_ip` of NULL or 0.0.0.0 keeps 10.0.2.15. */
void lkl_nic_cfg_default(struct lkl_nic_cfg *cfg, const lkl_u8 *guest_ip);

#define LKL_NIC_MAX_REPLY 400           /* the largest reply this module builds (DHCP ACK/OFFER) */

/* One frame the guest transmitted (Ethernet header first, no virtio_net_hdr).  Returns the length of the reply frame written to out[] (cap >= LKL_NIC_MAX_REPLY), or 0 for no reply. */
lkl_u32 lkl_nic_handle(const struct lkl_nic_cfg *cfg, const lkl_u8 *frame, lkl_u32 len, lkl_u8 *out, lkl_u32 cap);

#endif
