/*
 * dev_net_nic.h - the "virtual router" of the guest's virtio-net device (core/dev/dev_net.c, LKL_TARGET_NET_NAT).
 *
 * The guest's sockets never use the NIC (every AF_INET/AF_INET6 stream and datagram socket is a host socket, core/net/net_sock.c), so the NIC only has to look like a
 * configured link to stock network management: NetworkManager / systemd-networkd / dhclient must obtain an address, a default route and DNS servers by DHCP, find the
 * gateway by ARP and may ping it.  This module answers exactly that, per transmitted Ethernet frame, with at most one reply frame:
 *   ARP request for the gateway   -> ARP reply (the gateway MAC)
 *   DHCP DISCOVER / REQUEST / INFORM -> OFFER / ACK (or NAK for a request of another address); RELEASE / DECLINE are ignored
 *   ICMP echo request to the gateway -> echo reply
 * Everything else (IPv6, mDNS, ARP probes of the guest's own address, traffic to other hosts) gets no reply from lkl_nic_handle; an ICMP echo request to another host is classified for the optional echo
 * proxy (LKL_TARGET_NET_ICMP, docs/PS5_NET_ICMP.md) by lkl_nic_icmp_classify below.  Pure functions: no allocation, no global state, no libc.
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

#define LKL_NIC_MAX_REPLY 400           /* the largest reply lkl_nic_handle builds (DHCP ACK/OFFER) */
#define LKL_NIC_MAX_FRAME 1514          /* a full Ethernet frame: the largest frame this module builds (an ICMP echo reply of the proxy, below) */

/* One frame the guest transmitted (Ethernet header first, no virtio_net_hdr).  Returns the length of the reply frame written to out[] (cap >= LKL_NIC_MAX_REPLY), or 0 for no reply. */
lkl_u32 lkl_nic_handle(const struct lkl_nic_cfg *cfg, const lkl_u8 *frame, lkl_u32 len, lkl_u8 *out, lkl_u32 cap);

/*
 * ICMP echo proxy (LKL_TARGET_NET_ICMP, core/net/net_icmp.inc).  lkl_nic_handle answers an echo to the gateway itself; an echo request to any other host is classified here and
 * forwarded by the caller (dev_net.c) to the host.  Pure functions like the rest of this module.
 */
#define LKL_NIC_ICMP_MAX 1480           /* the largest ICMP message of an unfragmented 1500-byte-MTU packet */

enum {
    LKL_NIC_ECHO_NONE = 0,              /* not an ICMP echo request routed to this router (or not IPv4/ICMP at all): nothing to count */
    LKL_NIC_ECHO_FORWARD = 1,           /* forward it: e->dst, e->icmp, e->icmp_len are set */
    LKL_NIC_ECHO_REFUSE_DST = 2,        /* destination not forwardable: the guest itself, the subnet (other than the gateway), loopback, 0/8, multicast, class E, broadcast */
    LKL_NIC_ECHO_REFUSE_FRAG = 3,       /* a fragment (MF or offset): only whole packets are proxied */
    LKL_NIC_ECHO_REFUSE_TTL = 4,        /* TTL <= 1: a router would have expired it, the proxy does not propagate TTL */
    LKL_NIC_ECHO_REFUSE_SIZE = 5,       /* malformed or longer than LKL_NIC_ICMP_MAX */
};

struct lkl_nic_echo {
    lkl_u8 dst[4];
    lkl_u8 ttl;
    lkl_u32 icmp_len;
    const lkl_u8 *icmp;                 /* points into the frame passed to lkl_nic_icmp_classify */
};

/* One frame the guest transmitted, returns LKL_NIC_ECHO_*.  Only a frame addressed to the router's MAC is considered; the gateway's own echoes are lkl_nic_handle's. */
int lkl_nic_icmp_classify(const struct lkl_nic_cfg *cfg, const lkl_u8 *frame, lkl_u32 len, struct lkl_nic_echo *e);

/* The Ethernet frame to the guest (`guest_mac`, the virtio-net MAC) that carries `icmp` (n bytes, a host's echo reply) from `src_ip` with `ttl`; returns its length or 0 when out[] (cap) is too small or n > LKL_NIC_ICMP_MAX. */
lkl_u32 lkl_nic_icmp_frame(const struct lkl_nic_cfg *cfg, const lkl_u8 *guest_mac, const lkl_u8 *src_ip, lkl_u8 ttl, const lkl_u8 *icmp, lkl_u32 n, lkl_u8 *out, lkl_u32 cap);

#endif
