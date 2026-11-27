// SPDX-License-Identifier: GPL-2.0
/*
 * NETLINK_SOCK_DIAG (inet_diag) over the LKL host sockets.  The message building is the stock inet_sk_diag_fill() with icsk == NULL (the path UDP uses), the bytecode filter
 * is the stock inet_diag_bc_sk(): both work because host_socket.c keeps struct inet_sock / sock_common (addresses, ports, sk_state, shutdown, the socket inode and uid)
 * truthful.  Only the iteration differs: the sockets come from the host socket list, not from Linux's hash tables.
 */
#include <linux/inet_diag.h>
#include <linux/sock_diag.h>
#include <linux/tcp.h>
#include <linux/netlink.h>
#include <net/inet_sock.h>
#include <net/ipv6.h>
#include <net/netlink.h>
#include <net/tcp_states.h>
#include <net/sock.h>
#include <asm/host_socket_diag.h>

#include "host_socket.h"

bool lkl_host_diag_applies(struct net *net)
{
	return net_eq(net, &init_net);
}

void lkl_host_diag_info(struct sock *sk, struct inet_diag_msg *r)
{
	if (READ_ONCE(sk->sk_state) == TCP_LISTEN) {
		r->idiag_rqueue = 0;				/* the host's accept queue length is not mirrored */
		r->idiag_wqueue = READ_ONCE(sk->sk_max_ack_backlog);
	} else {
		r->idiag_rqueue = 0;
		r->idiag_wqueue = 0;
	}
}

void lkl_host_inet_diag_dump(struct sk_buff *skb, struct netlink_callback *cb, const struct inet_diag_req_v2 *r, int type)
{
	bool net_admin = netlink_net_capable(cb->skb, CAP_NET_ADMIN);
	struct inet_diag_dump_data *data = cb->data;
	struct nlattr *bc = data->inet_diag_nla_bc;
	struct net *net = sock_net(cb->skb->sk);
	struct lkl_host_snapshot snapshot;
	u32 states = r->idiag_states;
	unsigned int index, resume = cb->args[2];

	lkl_host_snapshot_take(net, type, &snapshot);
	for (index = resume; index < snapshot.count; index++) {
		struct sock *sk = &snapshot.sock[index]->inet.sk;
		struct inet_sock *inet = inet_sk(sk);
		int state = READ_ONCE(sk->sk_state);

		if (!(states & (1 << state)))
			continue;
		if (r->sdiag_family != AF_UNSPEC && sk->sk_family != r->sdiag_family)
			continue;
		if (r->id.idiag_sport && r->id.idiag_sport != inet->inet_sport)
			continue;
		if (r->id.idiag_dport && (state == TCP_LISTEN || r->id.idiag_dport != sk->sk_dport))
			continue;		/* a TCP listener is never matched by a destination port (inet_diag_dump_icsk skips the listen table) */
		if (!inet_diag_bc_sk(bc, sk))
			continue;
		if (inet_sk_diag_fill(sk, NULL, skb, cb, r, NLM_F_MULTI, net_admin) < 0)
			break;			/* the buffer is full: resume at this socket */
	}
	cb->args[2] = index;
	lkl_host_snapshot_put(&snapshot);
}

/* The lookup rule of tcp_diag/udp_diag exact requests: the request's id carries the LOCAL address/port in src/sport and the peer in dst/dport. */
static bool host_diag_match(struct sock *sk, const struct inet_diag_req_v2 *req)
{
	int state = READ_ONCE(sk->sk_state);
	bool wild_local, connected = state != TCP_LISTEN && state != TCP_CLOSE;

	if (sk->sk_num != ntohs(req->id.idiag_sport))
		return false;
#if IS_ENABLED(CONFIG_IPV6)
	if (sk->sk_family == AF_INET6) {
		if (req->sdiag_family != AF_INET6)
			return false;
		wild_local = ipv6_addr_any(&sk->sk_v6_rcv_saddr);
		if (!wild_local && memcmp(&sk->sk_v6_rcv_saddr, req->id.idiag_src, sizeof(struct in6_addr)))
			return false;
		if (connected && (sk->sk_dport != req->id.idiag_dport ||
				  memcmp(&sk->sk_v6_daddr, req->id.idiag_dst, sizeof(struct in6_addr))))
			return false;
		return true;
	}
#endif
	if (req->sdiag_family != AF_INET)
		return false;
	wild_local = sk->sk_rcv_saddr == 0;
	if (!wild_local && sk->sk_rcv_saddr != req->id.idiag_src[0])
		return false;
	if (connected && (sk->sk_dport != req->id.idiag_dport || sk->sk_daddr != req->id.idiag_dst[0]))
		return false;
	return true;
}

int lkl_host_inet_diag_dump_one(struct netlink_callback *cb, const struct inet_diag_req_v2 *req, int type)
{
	bool net_admin = netlink_net_capable(cb->skb, CAP_NET_ADMIN);
	struct net *net = sock_net(cb->skb->sk);
	struct lkl_host_snapshot snapshot;
	struct sock *found = NULL;
	struct sk_buff *rep;
	unsigned int index;
	int err;

	lkl_host_snapshot_take(net, type, &snapshot);
	/* An exact (connected) match wins over a wildcard-bound one, as the hash lookups prefer the best score. */
	for (index = 0; index < snapshot.count; index++) {
		struct sock *sk = &snapshot.sock[index]->inet.sk;

		if (!host_diag_match(sk, req))
			continue;
		if (!found || (READ_ONCE(sk->sk_state) != TCP_LISTEN && READ_ONCE(sk->sk_state) != TCP_CLOSE))
			found = sk;
	}
	err = -ENOENT;
	if (!found)
		goto out;
	err = sock_diag_check_cookie(found, req->id.idiag_cookie);
	if (err)
		goto out;
	err = -ENOMEM;
	rep = nlmsg_new(NLMSG_GOODSIZE, GFP_KERNEL);
	if (!rep)
		goto out;
	err = inet_sk_diag_fill(found, NULL, rep, cb, req, 0, net_admin);
	if (err < 0) {
		nlmsg_free(rep);
		goto out;
	}
	err = nlmsg_unicast(net->diag_nlsk, rep, NETLINK_CB(cb->skb).portid);
out:
	lkl_host_snapshot_put(&snapshot);
	return err;
}
