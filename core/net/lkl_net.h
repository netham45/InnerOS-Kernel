/*
 * lkl_net.h - the guest's network: a user-mode router behind its virtual network card.
 *
 * Every guest socket is Linux's own.  What the guest sends out of eth0 (core/dev/dev_net.c) reaches the gateway 10.0.2.2, whose far side is host sockets
 * (core/net/net_nat.c): a TCP connection is ended here and carried on by a host socket, a UDP port of the guest gets a host socket of its own, pings go
 * through one raw ICMP socket.  Containers, network namespaces, VPNs and the guest's firewall and routes work as on any Linux: they sit in front of the
 * card.  ARP, DHCP and router advertisements are answered by the router itself.
 *
 * The other way, a port the guest listens on (arch/lkl/kernel/net_ports.c reports it) is listened on by the host too, and a connection to it is carried
 * into the guest with the peer's own address.  A port the host will not give stays the guest's alone.
 *
 * The guest's loopback is the guest's.  Nothing the guest sends reaches the host's 127.0.0.1 or ::1, where services trust whoever connects - unless BOOT
 * asked to merge the loopbacks (LKL_BOOT_NETDEV_MERGE_LOOPBACK, the recipe key net.merge_loopback=1).  Then the guest's kernel sends a connection to
 * 127.0.0.1 or ::1 that no guest socket answers to the router instead (lkl_host_operations.net_loopback), which takes it to the host's loopback.
 *
 * IPv6 is offered (a private /64, by router advertisement) while the host has a route to it.
 */
#ifndef LKL_NET_H
#define LKL_NET_H

#include "lkl_core_abi.h"
#include "uapi/asm/host_ops.h"

/* BOOT: awake/sleepable context, after lkl_dev_net_add_nat(); starts the router's threads.  0 or a FreeBSD errno. */
#define LKL_NET_LOOPBACK4_HOST 2                 /* the last byte of the router's own address, and of the one that stands for the host's ::1 */
#define LKL_NET_LOOPBACK6_HOST 3
int lkl_net_init(const lkl_u8 guest_ipv4[4], int merge_loopback);

/* HALT, before Linux's own halt frees guest memory: joins the threads, which close their sockets.  0, or LKL_EBUSY: call again. */
int lkl_net_halt_prepare(void);

/* The same, then releases the rest.  0 or LKL_EBUSY. */
int lkl_net_fini(void);

/* lkl_host_operations.net_port: the guest has started (open) or stopped listening on a port.  Any thread, never sleeps. */
int lkl_net_port(int udp, unsigned port, int open);

#define LKL_NET_FLOWS 4096u     /* connections, listeners and datagram ports at once, a host socket each */

struct lkl_net_stats {
    lkl_u64 created, accepted, closed;
    lkl_u64 sent_bytes, received_bytes;
    lkl_u32 sockets_live;
    lkl_u32 upcalls_armed;              /* soupcall_set minus soupcall_clear (LIFECYCLE nupcall) */
};
void lkl_net_stats(struct lkl_net_stats *out);

#endif
