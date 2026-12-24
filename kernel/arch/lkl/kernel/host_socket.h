/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Internal interface of the LKL host sockets (host_socket.c) shared with the /proc/net views (host_socket_proc.c) and the NETLINK_SOCK_DIAG views
 * (host_socket_diag.c).
 *
 * Every non-kernel INET stream/datagram socket of the INIT netns is a FreeBSD socket owned by the core (net/socket.c __sock_create); Linux's own TCP/UDP hash tables never
 * see it, so the stock /proc/net/{tcp,tcp6,udp,udp6} and tcp_diag/udp_diag are empty for it.  The Linux side already owns the identity (a real struct sock with its
 * socket inode, which is what `socket:[ino]` in /proc/PID/fd and st_ino show); what the views need is the bound/peer address and a TCP state, which this mirror keeps in
 * the standard struct sock / struct inet_sock fields, so the stock inet_diag helpers (inet_diag_bc_sk, inet_sk_diag_fill with icsk == NULL) work unchanged.
 *
 * Names are mirrored LAZILY: bind/connect/accept only mark them stale (LKL_HS_{LOCAL,PEER}_STALE); the next view asks the host once (GETSOCKNAME/GETPEERNAME), so the socket
 * fast paths never pay a host round trip for an observer that may never come.  The state (sk_state) is kept eagerly where the Linux side already learns the result.
 */
#ifndef _LKL_HOST_SOCKET_H
#define _LKL_HOST_SOCKET_H

#include <linux/list.h>
#include <linux/ipv6.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/socket.h>
#include <linux/workqueue.h>
#include <net/inet_sock.h>

/*
 * Socket EVENT RING (debug, compiled out unless HOST_SOCKET_TRACE is defined: uncomment the line below in a debug tree).  Every host call and the guest-level life events of a
 * host socket (attach, accept, shutdown, release, getname, connect, bind, listen, poll-result changes, errors of recv/send, mirror-state transitions) go into one global
 * ring: monotonic us, cpu, pid, comm, op, handle, socket inode, mirror state before/after, rc, argument, port/address.  Dump: `cat /proc/net/lkl_host_socket_trace` (oldest
 * first; `cat /proc/net/lkl_host_socket_trace_reset` dumps nothing and empties the ring).  Nothing is printed to the console; the ring costs one atomic add and a 56-byte store.
 */
/* #define HOST_SOCKET_TRACE 1 */

#define LKL_HS_LOCAL_STALE 0	/* bit numbers of lkl_host_sock.flags */
#define LKL_HS_PEER_EOF 1	/* recv() returned 0 on a stream socket: the peer's FIN arrived */
#define LKL_HS_PEER_STALE 2

struct lkl_host_sock {
	struct inet_sock inet;		/* FIRST: &inet.sk is the struct sock (host_sk(), inet_sk()) */
	struct list_head link;
	unsigned long handle;
	struct socket *dhcp;		/* published after the first successful DHCP bind */
	int family;
	int protocol;
	int unicast_ifindex;
	int ip_tos;			/* preserved on the DHCP packet-to-UDP switch */
	bool recv_pktinfo;
	bool recv_hoplimit;
	bool recv_tos;			/* IP_RECVTOS */
	bool recv_tclass;		/* IPV6_RECVTCLASS */
	bool recv_origdst;		/* IP_RECVORIGDSTADDR / IPV6_RECVORIGDSTADDR */
	unsigned long flags;		/* LKL_HS_* */
	int sndbuf_synced, rcvbuf_synced;	/* SO_SNDBUF / SO_RCVBUF values the host socket was last told (0 = none); see host_sync_buffers */
	/* Protected by ready_lock; generations live in the guest-owned IRQ map. */
	spinlock_t ready_lock;
	u32 seen_rcv_gen, seen_snd_gen;
	u32 irq_rcv_gen, irq_snd_gen;
	u32 ready_epoch;
	unsigned int ready_mask;
	bool ready_valid;
	unsigned int reuse_synced;	/* bit0 SO_REUSEADDR, bit1 SO_REUSEPORT: what the host socket was last told (see host_sync_reuse) */
	/*
	 * Data held back by MSG_MORE / TCP_CORK / UDP_CORK (Linux holds it in the socket's write queue; the FreeBSD socket has no cork that matches, and the core
	 * keeps TCP_NODELAY on).  cork_lock serializes every cork-involved send; cork_buf is allocated on the first held byte.  Stream data is flushed by the next send
	 * without MSG_MORE, uncorking, shutdown, close or the 200 ms timer (cork_work); a datagram is flushed by the next send, uncorking, and discarded on close.
	 */
	struct mutex cork_lock;
	void *cork_buf;
	unsigned int cork_len;
	struct sockaddr_storage cork_addr;	/* a datagram's destination: that of the FIRST held send (udp_sendmsg uses the pending one) */
	int cork_alen;
	bool cork_on;			/* TCP_CORK / UDP_CORK */
	int cork_shutdown;		/* shutdown(2) waiting for the held bytes to be sent first: how + 1, 0 = none (the work item issues it) */
	struct delayed_work cork_work;
	struct delayed_work retry_work;	/* a non-blocking send found no host memory: no writable event follows, this one does */
	struct mutex name_mutex;	/* one reader refreshes the mirrored names at a time */
#ifdef HOST_SOCKET_TRACE
	unsigned int ht_poll_last;	/* event ring: the last poll result logged for this socket (+1; 0 = none) */
#endif
#if IS_ENABLED(CONFIG_IPV6)
	struct ipv6_pinfo inet6;	/* storage behind inet.pinet6 of an AF_INET6 socket (the stock diag attrs read inet6_sk(sk)->tclass) */
#endif
};

static inline struct lkl_host_sock *lkl_host_from_sk(const struct sock *sk)
{
	return container_of(sk, struct lkl_host_sock, inet.sk);
}

/* A reference-holding array of the host sockets of one netns and socket type (SOCK_STREAM / SOCK_DGRAM); names refreshed.  Sleepable. */
struct lkl_host_snapshot {
	struct lkl_host_sock **sock;
	unsigned int count;
};
void lkl_host_snapshot_take(struct net *net, int type, struct lkl_host_snapshot *snapshot);
void lkl_host_snapshot_put(struct lkl_host_snapshot *snapshot);

int lkl_host_proc_init(void);
struct socket *lkl_host_socket_adopt(unsigned long handle);

#ifdef HOST_SOCKET_TRACE
enum lkl_host_trace_guest_op {
	LKL_HT_ATTACH = 100, LKL_HT_ACCEPT, LKL_HT_SHUTDOWN, LKL_HT_RELEASE, LKL_HT_GETNAME, LKL_HT_CONNECT, LKL_HT_BIND, LKL_HT_LISTEN, LKL_HT_POLL, LKL_HT_RECV_END,
	LKL_HT_SEND_ERR, LKL_HT_STATE, LKL_HT_RESET, LKL_HT_FIN,
};
void lkl_host_trace(unsigned int op, unsigned int st_before, unsigned int st_after, unsigned long handle, unsigned long ino, int rc, unsigned int arg, unsigned int port,
		    unsigned int addr);
int lkl_host_trace_init(void);
#define HT(...) lkl_host_trace(__VA_ARGS__)
#else
static inline int lkl_host_trace_init(void) { return 0; }
#define HT(...) do { } while (0)
#endif

#endif
