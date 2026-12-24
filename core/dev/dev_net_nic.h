/*
 * dev_net_nic.h - the frames the guest's virtual router (core/net/net_nat.c) answers itself: one reply frame per transmitted Ethernet frame at most.
 *   ARP request for the gateway      -> ARP reply (the gateway MAC); with loopback merging also for the two loopback addresses of lkl_net.h
 *   DHCP DISCOVER / REQUEST / INFORM -> OFFER / ACK (or NAK for a request of another address); RELEASE / DECLINE are ignored
 *   ICMP echo request to the gateway -> echo reply
 *   IPv6, while the host has it (v6_up): router solicitation -> router advertisement, neighbour solicitation for the gateway -> advertisement
 * Everything else gets no reply here.  Pure functions: no allocation, no global state, no libc.
 */
#ifndef LKL_DEV_NET_NIC_H
#define LKL_DEV_NET_NIC_H

#include "lkl_core_abi.h"

struct lkl_nic_cfg {
    lkl_u8  guest_ip[4];                /* the address DHCP leases (the BOOT netdev_ipv4, default 10.0.2.15) */
    lkl_u8  gw_ip[4];                   /* the router / DHCP server (default 10.0.2.2) */
    lkl_u8  mask[4];                    /* default 255.255.255.0 */
    lkl_u8  dns[2][4];                  /* resolvers handed out (default 1.1.1.1, 8.8.8.8) */
    lkl_u8  gw_mac[6];                  /* default 52:55:0a:00:02:02 */
    lkl_u32 lease_s;                    /* default 86400 */
    lkl_u8  net6[16];                   /* the guest's /64 (default fd4c:4b4c:0:2::) */
    lkl_u8  gw6[16];                    /* the router in it (::2) */
    lkl_u8  gw6_link[16];               /* ... and on the link: the source of its advertisements */
    lkl_u32 v6_up;                      /* the host has an IPv6 route */
    lkl_u32 loopback_arp;               /* answer ARP for LKL_NET_LOOPBACK4_HOST and LKL_NET_LOOPBACK6_HOST of the guest's subnet */
};

/* Defaults (QEMU user-mode network numbering); `guest_ip` of NULL or 0.0.0.0 keeps 10.0.2.15. */
void lkl_nic_cfg_default(struct lkl_nic_cfg *cfg, const lkl_u8 *guest_ip);

#define LKL_NIC_MAX_REPLY 400           /* the largest reply lkl_nic_handle builds (DHCP ACK/OFFER) */
#define LKL_NIC_RA_LIFETIME 1800        /* seconds a router advertisement holds */
#define LKL_NIC_MAX_FRAME 1514          /* a full Ethernet frame: the largest frame this module builds (an ICMP echo reply of the proxy, below) */

/* One frame the guest transmitted (Ethernet header first, no virtio_net_hdr).  Returns the length of the reply frame written to out[] (cap >= LKL_NIC_MAX_REPLY), or 0 for no reply. */
lkl_u32 lkl_nic_handle(const struct lkl_nic_cfg *cfg, const lkl_u8 *frame, lkl_u32 len, lkl_u8 *out, lkl_u32 cap);

/* A router advertisement to all nodes (ETH + 40 + 48 bytes): `lifetime` seconds, 0 when the host's IPv6 is gone. */
lkl_u32 lkl_nic_advertise(const struct lkl_nic_cfg *cfg, lkl_u32 lifetime, lkl_u8 *out, lkl_u32 cap);

/* An echo request to any other host is classified here and sent on by the caller. */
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
