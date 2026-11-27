/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The host sockets (arch/lkl/kernel/host_socket.c) as seen by NETLINK_SOCK_DIAG: net/ipv4/{tcp,udp}_diag.c call these for the init netns, whose TCP/UDP sockets
 * are FreeBSD sockets that Linux's own hash tables never contain.  See arch/lkl/kernel/host_socket.h.
 */
#ifndef _ASM_LKL_HOST_SOCKET_DIAG_H
#define _ASM_LKL_HOST_SOCKET_DIAG_H

#include <linux/types.h>

struct net;
struct sock;
struct sk_buff;
struct netlink_callback;
struct inet_diag_req_v2;
struct inet_diag_msg;

/* True for a host socket (its struct sock is not a tcp_sock/udp_sock: the stock handlers must not read protocol-specific fields of it). */
bool lkl_host_sock_is(const struct sock *sk);
/* Only the init netns has host sockets; every other netns keeps the native tables (and sockets). */
bool lkl_host_diag_applies(struct net *net);
/* Queue fields of the diag message of a host socket (idiag_get_info replacement). */
void lkl_host_diag_info(struct sock *sk, struct inet_diag_msg *r);
/* One dump callback / one exact lookup over the host sockets of the caller's netns; type is SOCK_STREAM (tcp_diag) or SOCK_DGRAM (udp_diag). */
void lkl_host_inet_diag_dump(struct sk_buff *skb, struct netlink_callback *cb, const struct inet_diag_req_v2 *r, int type);
int lkl_host_inet_diag_dump_one(struct netlink_callback *cb, const struct inet_diag_req_v2 *req, int type);

#endif
