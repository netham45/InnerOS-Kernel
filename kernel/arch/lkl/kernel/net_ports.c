// SPDX-License-Identifier: GPL-2.0
/*
 * What the router behind the virtual network card (core/net/net_nat.c) has to know about this machine's sockets.
 *
 * Ports.  A TCP port somebody listens on, or a UDP port somebody has bound by number, is opened on the host as well, so other machines reach it at the
 * host's address - if the card reaches it here: a socket of the initial network namespace, bound to no address, or to the card's.  The hooks (udp.c,
 * inet_connection_sock.c) only say that something changed on a port; the work item looks at the port as it is then, so order and repetition do not matter.
 * Ephemeral ports are not opened: the router gives a port that sends something its own way back.
 *
 * Loopback.  When the user has merged the two loopbacks (lkl_ops->net_loopback), a connection to 127.0.0.1 or ::1 that nobody here would answer goes to the
 * host's instead.  Otherwise the host's loopback does not exist for this machine.
 */
#include <linux/bitmap.h>
#include <linux/device.h>
#include <linux/inetdevice.h>
#include <linux/netdevice.h>
#include <linux/socket.h>
#include <linux/udp.h>
#include <linux/workqueue.h>
#include <net/addrconf.h>
#include <net/inet6_hashtables.h>
#include <net/inet_hashtables.h>
#include <net/ipv6.h>
#include <net/tcp.h>
#include <net/udp.h>

#include <asm/host_ops.h>
#include <asm/net_ports.h>

enum { TCP_PORTS, UDP_PORTS, PORT_KINDS };

static DECLARE_BITMAP(changed_tcp, 65536);
static DECLARE_BITMAP(changed_udp, 65536);
static DECLARE_BITMAP(opened_tcp, 65536);
static DECLARE_BITMAP(opened_udp, 65536);
static unsigned long *const changed[PORT_KINDS] = { changed_tcp, changed_udp };
static unsigned long *const opened[PORT_KINDS] = { opened_tcp, opened_udp };

static bool is_card(const struct net_device *dev)
{
	return dev && dev->dev.parent && !strcmp(dev_driver_string(dev->dev.parent), "virtio_net");
}

/* The card reaches this bound socket.  Under RCU. */
static bool port_reachable(const struct sock *sk)
{
	struct net_device *dev;
	__be32 addr = sk->sk_rcv_saddr;

	if (sk->sk_bound_dev_if && !is_card(dev_get_by_index_rcu(&init_net, sk->sk_bound_dev_if)))
		return false;
#if IS_ENABLED(CONFIG_IPV6)
	if (sk->sk_family == AF_INET6) {
		const struct in6_addr *addr6 = &sk->sk_v6_rcv_saddr;

		if (ipv6_addr_any(addr6))
			return true;
		if (!ipv6_addr_v4mapped(addr6)) {
			for_each_netdev_rcu(&init_net, dev)
				if (is_card(dev) && ipv6_chk_addr(&init_net, addr6, dev, 0))
					return true;
			return false;
		}
		addr = addr6->s6_addr32[3];
	}
#endif
	return !addr || is_card(__ip_dev_find(&init_net, addr, false));
}

static bool tcp_port_open(unsigned int port)
{
	struct inet_hashinfo *info = init_net.ipv4.tcp_death_row.hashinfo;
	struct inet_bind_hashbucket *head = &info->bhash[inet_bhashfn(&init_net, port, info->bhash_size)];
	struct inet_bind2_bucket *tb2;
	struct inet_bind_bucket *tb;
	struct sock *sk;
	bool found = false;

	rcu_read_lock();
	spin_lock_bh(&head->lock);
	inet_bind_bucket_for_each(tb, &head->chain) {
		if (tb->port != port || !net_eq(ib_net(tb), &init_net))
			continue;
		hlist_for_each_entry(tb2, &tb->bhash2, bhash_node)
			sk_for_each_bound(sk, &tb2->owners)
				if (READ_ONCE(sk->sk_state) == TCP_LISTEN && port_reachable(sk))
					found = true;
	}
	spin_unlock_bh(&head->lock);
	rcu_read_unlock();
	return found;
}

static bool udp_port_open(unsigned int port)
{
	struct udp_hslot *slot = udp_hashslot(init_net.ipv4.udp_table, &init_net, port);
	struct sock *sk;
	bool found = false;

	rcu_read_lock();
	spin_lock_bh(&slot->lock);
	sk_for_each(sk, &slot->head)
		if (net_eq(sock_net(sk), &init_net) && udp_sk(sk)->udp_port_hash == port && port_reachable(sk))
			found = true;
	spin_unlock_bh(&slot->lock);
	rcu_read_unlock();
	return found;
}

static void ports_work_fn(struct work_struct *work)
{
	unsigned int kind, port;

	for (kind = 0; kind < PORT_KINDS; kind++)
		for_each_set_bit(port, changed[kind], 65536) {
			bool open;

			clear_bit(port, changed[kind]);
			smp_mb__after_atomic();		/* a change from here on queues the work again */
			open = kind == TCP_PORTS ? tcp_port_open(port) : udp_port_open(port);
			if (open == test_bit(port, opened[kind]))
				continue;
			assign_bit(port, opened[kind], open);
			lkl_ops->net_port(kind == UDP_PORTS, port, open);
		}
}
static DECLARE_WORK(ports_work, ports_work_fn);

void lkl_port_changed(const struct sock *sk, u16 port)
{
	unsigned int kind = sk->sk_protocol == IPPROTO_UDP ? UDP_PORTS : TCP_PORTS;

	if (!port || !lkl_ops->net_port || !net_eq(sock_net(sk), &init_net) ||
	    (sk->sk_protocol != IPPROTO_UDP && sk->sk_protocol != IPPROTO_TCP))
		return;
	set_bit(port, changed[kind]);
	queue_work(system_unbound_wq, &ports_work);
}

/* Only a port that is open on the host needs another look. */
void lkl_port_released(const struct sock *sk, u16 port)
{
	if (test_bit(port, opened[sk->sk_protocol == IPPROTO_UDP]) || test_bit(port, changed[sk->sk_protocol == IPPROTO_UDP]))
		lkl_port_changed(sk, port);
}

/* Somebody here answers this loopback destination. */
static bool loopback_answered(const struct sock *sk, const struct sockaddr_storage *address, bool v6)
{
	struct inet_hashinfo *info = init_net.ipv4.tcp_death_row.hashinfo;
	bool udp = sk->sk_protocol == IPPROTO_UDP, found;
	struct sock *peer;

	rcu_read_lock();
	if (v6) {
#if IS_ENABLED(CONFIG_IPV6)
		const struct sockaddr_in6 *to = (const void *)address;

		peer = udp ? __udp6_lib_lookup(&init_net, &to->sin6_addr, 0, &to->sin6_addr, to->sin6_port, LOOPBACK_IFINDEX, 0,
					       init_net.ipv4.udp_table, NULL) :
			     inet6_lookup_listener(&init_net, info, NULL, 0, &to->sin6_addr, 0, &to->sin6_addr, ntohs(to->sin6_port), LOOPBACK_IFINDEX, 0);
#else
		peer = NULL;
#endif
	} else {
		__be16 port = ((const struct sockaddr_in *)address)->sin_port;	/* the same place in both families */

		peer = udp ? __udp4_lib_lookup(&init_net, htonl(INADDR_LOOPBACK), 0, htonl(INADDR_LOOPBACK), port, LOOPBACK_IFINDEX, 0,
					       init_net.ipv4.udp_table, NULL) :
			     __inet_lookup_listener(&init_net, info, NULL, 0, htonl(INADDR_LOOPBACK), 0, htonl(INADDR_LOOPBACK), ntohs(port),
						    LOOPBACK_IFINDEX, 0);
	}
	found = peer != NULL;
	rcu_read_unlock();
	return found;
}

void lkl_loopback_connect(struct socket *sock, struct sockaddr_storage *address, int length)
{
	const struct sock *sk = sock->sk;

	if (!lkl_ops->net_loopback[0] || !net_eq(sock_net(sk), &init_net) ||
	    (sk->sk_family != AF_INET && sk->sk_family != AF_INET6) ||
	    (sk->sk_protocol != IPPROTO_TCP && sk->sk_protocol != IPPROTO_UDP))
		return;
	if (address->ss_family == AF_INET && length >= (int)sizeof(struct sockaddr_in)) {
		struct sockaddr_in *to = (void *)address;

		if (to->sin_addr.s_addr == htonl(INADDR_LOOPBACK) && !loopback_answered(sk, address, false))
			to->sin_addr.s_addr = lkl_ops->net_loopback[0];
	} else if (address->ss_family == AF_INET6 && length >= SIN6_LEN_RFC2133 && !sk->sk_ipv6only) {
		struct sockaddr_in6 *to = (void *)address;
		bool mapped = ipv6_addr_v4mapped(&to->sin6_addr) && to->sin6_addr.s6_addr32[3] == htonl(INADDR_LOOPBACK);

		if ((mapped || ipv6_addr_loopback(&to->sin6_addr)) && !loopback_answered(sk, address, !mapped))
			ipv6_addr_set_v4mapped(lkl_ops->net_loopback[mapped ? 0 : 1], &to->sin6_addr);
	}
}
