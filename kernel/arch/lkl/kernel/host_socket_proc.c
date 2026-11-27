// SPDX-License-Identifier: GPL-2.0
/*
 * /proc/net/{tcp,tcp6,udp,udp6} of the init netns over the LKL host sockets, in the exact row format of net/ipv4/tcp_ipv4.c (get_tcp4_sock), net/ipv4/udp.c (udp4_format_sock),
 * net/ipv6/tcp_ipv6.c (get_tcp6_sock) and net/ipv6/datagram.c (__ip6_dgram_sock_seq_show): same columns, widths, padding and header lines.  The columns the host owns
 * (retransmit timers, rto, congestion window) are printed as an idle connection's values; queues are 0 (a listener reports its backlog limit as Linux does).  Other
 * netns keep the native entries, which show their native sockets (only the init netns maps INET sockets onto host sockets, net/socket.c __sock_create).
 *
 * Each read takes a reference-holding snapshot of the matching sockets (names refreshed from the host first), then prints it: no lock is held across a host round trip.
 */
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/seq_file_net.h>
#include <net/inet_sock.h>
#include <net/ipv6.h>
#include <net/net_namespace.h>
#include <net/sock.h>
#include <net/tcp_states.h>

#include "host_socket.h"

#define TMPSZ 150

enum host_table { TCP4, TCP6, UDP4, UDP6 };

static const char *const host_table_name[] = { "tcp", "tcp6", "udp", "udp6" };

static void host_row_tcp4(struct seq_file *seq, struct sock *sk, int index)
{
	struct inet_sock *inet = inet_sk(sk);
	int state = READ_ONCE(sk->sk_state);

	seq_setwidth(seq, TMPSZ - 1);
	seq_printf(seq, "%4d: %08X:%04X %08X:%04X %02X %08X:%08X %02X:%08lX %08X %5u %8d %lu %d %pK %lu %lu %u %u %d",
		   index, sk->sk_rcv_saddr, ntohs(inet->inet_sport), sk->sk_daddr, ntohs(sk->sk_dport), state,
		   0U, 0U, 0U, 0UL, 0U, from_kuid_munged(seq_user_ns(seq), sock_i_uid(sk)), 0, sock_i_ino(sk),
		   refcount_read(&sk->sk_refcnt), sk, 0UL, 0UL, 0U, 10U, state == TCP_LISTEN ? 0 : -1);
	seq_pad(seq, '\n');
}

static void host_row_udp4(struct seq_file *seq, struct sock *sk, int index)
{
	struct inet_sock *inet = inet_sk(sk);

	seq_setwidth(seq, 127);
	seq_printf(seq, "%5d: %08X:%04X %08X:%04X %02X %08X:%08X %02X:%08lX %08X %5u %8d %lu %d %pK %u",
		   index, sk->sk_rcv_saddr, ntohs(inet->inet_sport), sk->sk_daddr, ntohs(sk->sk_dport), READ_ONCE(sk->sk_state),
		   0U, 0U, 0U, 0UL, 0U, from_kuid_munged(seq_user_ns(seq), sock_i_uid(sk)), 0, sock_i_ino(sk),
		   refcount_read(&sk->sk_refcnt), sk, atomic_read(&sk->sk_drops));
	seq_pad(seq, '\n');
}

#if IS_ENABLED(CONFIG_IPV6)
static void host_row_tcp6(struct seq_file *seq, struct sock *sk, int index)
{
	struct inet_sock *inet = inet_sk(sk);
	const struct in6_addr *dest = &sk->sk_v6_daddr, *src = &sk->sk_v6_rcv_saddr;
	int state = READ_ONCE(sk->sk_state);

	seq_printf(seq, "%4d: %08X%08X%08X%08X:%04X %08X%08X%08X%08X:%04X %02X %08X:%08X %02X:%08lX %08X %5u %8d %lu %d %pK %lu %lu %u %u %d\n",
		   index, src->s6_addr32[0], src->s6_addr32[1], src->s6_addr32[2], src->s6_addr32[3], ntohs(inet->inet_sport),
		   dest->s6_addr32[0], dest->s6_addr32[1], dest->s6_addr32[2], dest->s6_addr32[3], ntohs(sk->sk_dport), state,
		   0U, 0U, 0U, 0UL, 0U, from_kuid_munged(seq_user_ns(seq), sock_i_uid(sk)), 0, sock_i_ino(sk),
		   refcount_read(&sk->sk_refcnt), sk, 0UL, 0UL, 0U, 10U, state == TCP_LISTEN ? 0 : -1);
}

static void host_row_udp6(struct seq_file *seq, struct sock *sk, int index)
{
	struct inet_sock *inet = inet_sk(sk);
	const struct in6_addr *dest = &sk->sk_v6_daddr, *src = &sk->sk_v6_rcv_saddr;

	seq_printf(seq, "%5d: %08X%08X%08X%08X:%04X %08X%08X%08X%08X:%04X %02X %08X:%08X %02X:%08lX %08X %5u %8d %lu %d %pK %u\n",
		   index, src->s6_addr32[0], src->s6_addr32[1], src->s6_addr32[2], src->s6_addr32[3], ntohs(inet->inet_sport),
		   dest->s6_addr32[0], dest->s6_addr32[1], dest->s6_addr32[2], dest->s6_addr32[3], ntohs(sk->sk_dport), READ_ONCE(sk->sk_state),
		   0U, 0U, 0U, 0UL, 0U, from_kuid_munged(seq_user_ns(seq), sock_i_uid(sk)), 0, sock_i_ino(sk),
		   refcount_read(&sk->sk_refcnt), sk, atomic_read(&sk->sk_drops));
}
#endif

static int host_proc_show(struct seq_file *seq, void *unused)
{
	/* single_open_net() hands the netns as seq->private; the table id is the entry's data. */
	enum host_table table = (enum host_table)(unsigned long)pde_data(file_inode(seq->file));
	struct lkl_host_snapshot snapshot;
	unsigned int i;
	int index = 0, family = (table == TCP4 || table == UDP4) ? AF_INET : AF_INET6;

	switch (table) {
	case TCP4:
		seq_setwidth(seq, TMPSZ - 1);
		seq_puts(seq, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode");
		seq_pad(seq, '\n');
		break;
	case TCP6:
		seq_puts(seq, "  sl  local_address                         remote_address                        st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
		break;
	case UDP4:
		seq_setwidth(seq, 127);
		seq_puts(seq, "   sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode ref pointer drops");
		seq_pad(seq, '\n');
		break;
	default:
		seq_puts(seq, "  sl  local_address                         remote_address                        st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode ref pointer drops\n");
		break;
	}
	lkl_host_snapshot_take(seq_file_single_net(seq), (table == TCP4 || table == TCP6) ? SOCK_STREAM : SOCK_DGRAM, &snapshot);
	for (i = 0; i < snapshot.count; i++) {
		struct sock *sk = &snapshot.sock[i]->inet.sk;

		if (sk->sk_family != family)
			continue;
		switch (table) {
		case TCP4:
			host_row_tcp4(seq, sk, index++);
			break;
		case UDP4:
			host_row_udp4(seq, sk, index++);
			break;
#if IS_ENABLED(CONFIG_IPV6)
		case TCP6:
			host_row_tcp6(seq, sk, index++);
			break;
		case UDP6:
			host_row_udp6(seq, sk, index++);
			break;
#endif
		default:
			break;
		}
	}
	lkl_host_snapshot_put(&snapshot);
	return 0;
}

/* Replace the (always empty) native init-netns tables: userland sockets of the init netns are host sockets, so the native tables could only list kernel-internal sockets. */
int lkl_host_proc_init(void)
{
	static const enum host_table tables[] = {
		TCP4, UDP4,
#if IS_ENABLED(CONFIG_IPV6)
		TCP6, UDP6,
#endif
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(tables); i++) {
		const char *name = host_table_name[tables[i]];

		remove_proc_entry(name, init_net.proc_net);
		if (!proc_create_net_single(name, 0444, init_net.proc_net, host_proc_show, (void *)(unsigned long)tables[i]))
			return -ENOMEM;
	}
	return 0;
}

#ifdef HOST_SOCKET_TRACE
#include <linux/ktime.h>
#include <linux/vmalloc.h>
#include <linux/sched.h>
#include <linux/smp.h>

struct host_trace_event {
	u64 ts_us;
	u32 pid;
	u16 cpu;
	u8 op, st_before, st_after, pad[3];
	u32 handle, ino;
	s32 rc;
	u32 arg;
	u16 port, pad2;
	u32 addr;
	char comm[8];
};
#define HOST_TRACE_EVENTS 32768			/* power of two */

static struct host_trace_event *host_trace_ring;
static atomic_t host_trace_next = ATOMIC_INIT(0);

void lkl_host_trace(unsigned int op, unsigned int st_before, unsigned int st_after, unsigned long handle, unsigned long ino, int rc, unsigned int arg, unsigned int port,
		    unsigned int addr)
{
	struct host_trace_event *event;
	unsigned int index;

	if (!host_trace_ring)
		return;
	index = (unsigned int)atomic_inc_return(&host_trace_next) - 1;
	event = &host_trace_ring[index & (HOST_TRACE_EVENTS - 1)];
	event->ts_us = 0;						/* a reader skips an entry that is being rewritten */
	event->pid = current->pid;
	event->cpu = raw_smp_processor_id();
	event->op = op;
	event->st_before = st_before;
	event->st_after = st_after;
	event->handle = handle;
	event->ino = ino;
	event->rc = rc;
	event->arg = arg;
	event->port = port;
	event->addr = addr;
	memcpy(event->comm, current->comm, sizeof(event->comm));
	smp_wmb();
	event->ts_us = ktime_get_ns() / 1000 ?: 1;
}

static const char *host_trace_op_name(unsigned int op)
{
	static const char *const host_ops[] = { "?", "REGISTER_IRQ", "CREATE", "CLOSE", "BIND", "CONNECT", "LISTEN", "ACCEPT", "GETSOCKNAME", "GETPEERNAME", "SENDMSG", "RECVMSG",
		"SHUTDOWN", "SETSOCKOPT", "GETSOCKOPT", "GET_ERROR", "POLL", "IOCTL", "TRACE_COPY" };
	static const char *const guest_ops[] = { "g.ATTACH", "g.ACCEPT", "g.SHUTDOWN", "g.RELEASE", "g.GETNAME", "g.CONNECT", "g.BIND", "g.LISTEN", "g.POLL", "g.RECV_END",
		"g.SEND_ERR", "g.STATE", "g.RESET", "g.FIN" };

	if (op < ARRAY_SIZE(host_ops))
		return host_ops[op];
	if (op >= 100 && op - 100 < ARRAY_SIZE(guest_ops))
		return guest_ops[op - 100];
	return "?";
}

static const char *host_trace_state(unsigned int state)
{
	static const char *const names[] = { "-", "ESTAB", "SYN_SENT", "SYN_RECV", "FIN_WAIT1", "FIN_WAIT2", "TIME_WAIT", "CLOSE", "CLOSE_WAIT", "LAST_ACK", "LISTEN", "CLOSING" };

	return state < ARRAY_SIZE(names) ? names[state] : "?";
}

static int host_trace_show(struct seq_file *seq, void *unused)
{
	unsigned int end = (unsigned int)atomic_read(&host_trace_next), count, start, i;

	if (!host_trace_ring)
		return 0;
	count = min_t(unsigned int, end, HOST_TRACE_EVENTS);
	start = end - count;
	seq_puts(seq, "# ts_us cpu pid comm op handle ino state_before->after rc arg port addr   (host ops: rc/arg of the host call; g.* = guest-level; oldest first)\n");
	for (i = 0; i < count; i++) {
		struct host_trace_event event = host_trace_ring[(start + i) & (HOST_TRACE_EVENTS - 1)];

		if (!event.ts_us)
			continue;
		seq_printf(seq, "%llu c%u p%u %.8s %s h=%u ino=%u %s->%s rc=%d arg=%u port=%u addr=%pI4\n", event.ts_us, event.cpu, event.pid, event.comm, host_trace_op_name(event.op),
			   event.handle, event.ino, host_trace_state(event.st_before), host_trace_state(event.st_after), event.rc, event.arg, event.port, &event.addr);
	}
	return 0;
}

static int host_trace_reset_show(struct seq_file *seq, void *unused)
{
	if (host_trace_ring) {
		memset(host_trace_ring, 0, HOST_TRACE_EVENTS * sizeof(*host_trace_ring));
		atomic_set(&host_trace_next, 0);
	}
	return 0;
}

int lkl_host_trace_init(void)
{
	host_trace_ring = vzalloc(HOST_TRACE_EVENTS * sizeof(*host_trace_ring));
	if (!host_trace_ring)
		return -ENOMEM;
	if (!proc_create_net_single("lkl_host_socket_trace", 0400, init_net.proc_net, host_trace_show, NULL) ||
	    !proc_create_net_single("lkl_host_socket_trace_reset", 0400, init_net.proc_net, host_trace_reset_show, NULL))
		return -ENOMEM;
	return 0;
}
#endif
