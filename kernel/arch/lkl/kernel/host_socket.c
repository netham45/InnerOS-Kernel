// SPDX-License-Identifier: GPL-2.0
#include <linux/file.h>
#include <asm/cpu.h>
#include <asm/cpu_acct.h>
#include <asm/lkl_pf.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/inetdevice.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <linux/net.h>
#include <linux/poll.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/capability.h>
#include <linux/compat.h>
#include <linux/filter.h>
#include <linux/delay.h>
#include <linux/sched/mm.h>
#include <linux/socket.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/workqueue.h>
#include <linux/sockios.h>
#include <linux/uaccess.h>
#include <linux/uio.h>
#include <linux/mm.h>
#include <net/sock.h>
#include <net/ip.h>
#include <net/route.h>
#include <net/ipv6.h>
#include <net/addrconf.h>
#include <net/ip6_route.h>
#include <asm/host_ops.h>
#include <asm/external_tasks.h>
#include <asm/ioctls.h>
#include <asm/irq.h>

#include <asm/host_socket_diag.h>

#include "host_socket.h"

/*
 * The TCP-state mirror re-derives itself at every observation (poll, TCP_INFO, snapshots: host_state_heal()).  That is a defence in depth; the actors' own folds (recv EOF, shutdown,
 * accept, connect completion, SYN_SENT -> ESTABLISHED) are the mechanism and must hold without it: build with -DHOST_SOCKET_NO_SELFHEAL to prove it (loopsmp_stress at 0 bad states).
 */
#ifdef HOST_SOCKET_NO_SELFHEAL
#define host_state_heal(socket) do { } while (0)
#else
#define host_state_heal(socket) host_state_update(socket)
#endif

#define HOST_IO_BYTES (64U * 1024U)
#define HOST_STREAM_BYTES (1024U * 1024U)
#define HOST_OPTION_BYTES 256U

static LIST_HEAD(host_sockets);
static DEFINE_SPINLOCK(host_sockets_lock);
static struct lkl_host_sock *host_slots[LKL_HOST_SOCKET_SLOTS];
static struct lkl_host_socket_ready host_ready_map;
static int host_socket_irq;

static unsigned int host_slot(unsigned long handle)
{
	return (u32)handle - 1;
}

static struct lkl_host_sock *host_sk(struct socket *sock)
{
	return lkl_host_from_sk(sock->sk);
}

#ifdef HOST_SOCKET_TRACE
/* The event ring's host-call hook: arg = what identifies the call (length / how / events / level<<16|option / ioctl command / new handle), port+addr when the request carries a v4 address. */
static void host_trace_call(int operation, struct lkl_host_socket_request *request, int rc)
{
	unsigned int arg = 0, port = 0, addr = 0;
	const struct sockaddr_in *name = request->address;

	switch (operation) {
	case LKL_HOST_SOCKET_SENDMSG:
	case LKL_HOST_SOCKET_RECVMSG:
		arg = request->length;
		break;
	case LKL_HOST_SOCKET_SHUTDOWN:
		arg = request->how;
		break;
	case LKL_HOST_SOCKET_SETSOCKOPT:
	case LKL_HOST_SOCKET_GETSOCKOPT:
		arg = (unsigned int)request->level << 16 | (request->option_name & 0xffff);
		break;
	case LKL_HOST_SOCKET_IOCTL:
		arg = request->command;
		break;
	case LKL_HOST_SOCKET_ACCEPT:
	case LKL_HOST_SOCKET_CREATE:
		arg = request->result_handle;
		break;
	case LKL_HOST_SOCKET_POLL:		/* the guest-level poll event carries the result and only logs a change */
		return;
	default:
		break;
	}
	if (name && request->address_length >= sizeof(*name) && name->sin_family == AF_INET && (rc >= 0 || operation == LKL_HOST_SOCKET_CONNECT || operation == LKL_HOST_SOCKET_BIND)) {
		port = ntohs(name->sin_port);
		addr = name->sin_addr.s_addr;
	}
	HT(operation, 0, 0, request->handle, 0, rc, arg, port, addr);
}
#endif

static void host_call_record(int operation, struct lkl_host_socket_request *request,
			    int result, u64 begin, int cpu_in, bool parked)
{
#if defined(LKL_PF) && LKL_PF
	u64 end;

	if (!begin)
		return;
	end = lkl_pf_now_ns();
	lkl_pf_rec(0x700, lkl_pf_gtid(), begin, end, request->handle,
		   ((u64)request->length << 8) | (operation & 255),
		   (u32)result | ((u64)parked << 62) |
		   ((u64)(cpu_in & 255) << 40) |
		   ((u64)(lkl_cpu_self() & 255) << 48));
#else
	(void)operation; (void)request; (void)result;
	(void)begin; (void)cpu_in; (void)parked;
#endif
}

/*
 * The host never makes a call wait behind a busy socket (another thread's call in the same direction, or a close / connect / accept): it answers BUSY and the
 * caller sleeps here, releasing its guest CPU, and calls again.  The holder is a non-blocking native call, so the first pauses are short.
 */
static void host_busy_pause(unsigned int *delay)
{
	usleep_range(*delay, *delay * 2);
	if (*delay < 2000)
		*delay *= 2;
}

static int host_call_once(int operation, struct lkl_host_socket_request *request)
{
	int result;
	u64 start = lkl_pf_active() && lkl_pf_target() ? lkl_pf_now_ns() : 0;
	int cpu_in = start ? lkl_cpu_self() : 0;

	if (!lkl_ops->host_socket)
		return -EAFNOSUPPORT;
	result = LKL_CPU_HOSTOP(100, lkl_ops->host_socket(lkl_ops->host_socket_opaque, operation, request));
	host_call_record(operation, request, result, start, cpu_in, false);
#ifdef HOST_SOCKET_TRACE
	host_trace_call(operation, request, result);
#endif
	return result;
}

static int host_call(int operation, struct lkl_host_socket_request *request)
{
	unsigned int delay = 20;
	int result;

	while ((result = host_call_once(operation, request)) == LKL_HOST_SOCKET_BUSY)
		host_busy_pause(&delay);
	return result;
}

/* Sleepable proto_ops callers opt in; cork and orphan workers do not park. */
static int host_call_park_once(int operation, struct lkl_host_socket_request *request)
{
#ifdef CONFIG_LKL_SMP
	struct lkl_hostop_park state;
	u64 start = lkl_pf_active() && lkl_pf_target() ? lkl_pf_now_ns() : 0;
	u64 put = 0, request_time = 0, acquired = 0;
	int cpu_in = start ? lkl_cpu_self() : 0;
	int result;

	if (!lkl_ops->host_socket)
		return -EAFNOSUPPORT;
	if (task_is_running(current) && READ_ONCE(current->thread.ext_user_parked))
		might_sleep();
	if (!lkl_cpu_hostop_release(&state))
		return host_call_once(operation, request);
	put = start ? lkl_pf_now_ns() : 0;
	result = lkl_ops->host_socket(lkl_ops->host_socket_opaque, operation, request);
	request_time = put ? lkl_pf_now_ns() : 0;
	lkl_cpu_hostop_reacquire(&state);
	acquired = put ? lkl_pf_now_ns() : 0;
	if (put)
		lkl_pf_rec(0x701, lkl_pf_gtid(), put, acquired, request->handle,
			   (u32)(request_time - put) |
			   ((u64)(u32)(acquired - request_time) << 32),
			   (cpu_in & 255) | ((u64)(lkl_cpu_self() & 255) << 8));
	host_call_record(operation, request, result, start, cpu_in, true);
#ifdef HOST_SOCKET_TRACE
	host_trace_call(operation, request, result);
#endif
	return result;
#else
	return host_call_once(operation, request);
#endif
}

static int host_call_park(int operation, struct lkl_host_socket_request *request)
{
	unsigned int delay = 20;
	int result;

	while ((result = host_call_park_once(operation, request)) == LKL_HOST_SOCKET_BUSY)
		host_busy_pause(&delay);
	return result;
}

#ifdef HOST_SOCKET_TRACE
static inline unsigned long host_trace_ino(const struct sock *sk)
{
	return sk->sk_socket ? SOCK_INODE(sk->sk_socket)->i_ino : 0;
}
#endif

/* ---- the /proc/net + sock_diag mirror (see host_socket.h) ------------------------------------------------------------------------------------------------------- */

static void host_names_stale(struct lkl_host_sock *socket)
{
	set_bit(LKL_HS_LOCAL_STALE, &socket->flags);
	set_bit(LKL_HS_PEER_STALE, &socket->flags);
}

static void host_name_store(struct sock *sk, const struct sockaddr_storage *name, bool peer)
{
	struct inet_sock *inet = inet_sk(sk);

	if (name->ss_family == AF_INET) {
		const struct sockaddr_in *address = (const void *)name;

		if (peer) {
			sk->sk_daddr = address->sin_addr.s_addr;
			sk->sk_dport = address->sin_port;
		} else {
			sk->sk_rcv_saddr = address->sin_addr.s_addr;
			inet->inet_saddr = address->sin_addr.s_addr;
			inet->inet_sport = address->sin_port;
			sk->sk_num = ntohs(address->sin_port);
		}
		return;
	}
#if IS_ENABLED(CONFIG_IPV6)
	if (name->ss_family == AF_INET6) {
		const struct sockaddr_in6 *address = (const void *)name;

		if (peer) {
			sk->sk_v6_daddr = address->sin6_addr;
			sk->sk_dport = address->sin6_port;
		} else {
			sk->sk_v6_rcv_saddr = address->sin6_addr;
			inet->inet_sport = address->sin6_port;
			sk->sk_num = ntohs(address->sin6_port);
		}
		return;
	}
#endif
	/* The host knows no such name (unbound, not connected): the empty address. */
	if (peer) {
		sk->sk_daddr = 0;
		sk->sk_dport = 0;
#if IS_ENABLED(CONFIG_IPV6)
		memset(&sk->sk_v6_daddr, 0, sizeof(sk->sk_v6_daddr));
#endif
	} else {
		sk->sk_rcv_saddr = 0;
		inet->inet_saddr = 0;
		inet->inet_sport = 0;
		sk->sk_num = 0;
#if IS_ENABLED(CONFIG_IPV6)
		memset(&sk->sk_v6_rcv_saddr, 0, sizeof(sk->sk_v6_rcv_saddr));
#endif
	}
}

/* Ask the host for a name once after anything that can change it (bind, connect, accept).  Sleepable, under the socket's name_mutex. */
static void host_name_refresh(struct lkl_host_sock *socket, bool peer)
{
	struct sockaddr_storage name = {};
	struct lkl_host_socket_request request = {
		.handle = socket->handle,
		.address = (struct sockaddr *)&name,
		.address_length = sizeof(name),
	};

	if (!test_and_clear_bit(peer ? LKL_HS_PEER_STALE : LKL_HS_LOCAL_STALE, &socket->flags))
		return;
	if (host_call_park(peer ? LKL_HOST_SOCKET_GETPEERNAME : LKL_HOST_SOCKET_GETSOCKNAME, &request))
		memset(&name, 0, sizeof(name));
	host_name_store(&socket->inet.sk, &name, peer);
}

/*
 * The TCP state of an established stream socket from what this side has seen: our shutdown(SHUT_WR/RDWR) and the peer's FIN.  An approximation of FreeBSD's state machine (no
 * FIN_WAIT1 vs FIN_WAIT2 timing, no TIME_WAIT: a closed socket leaves the table at once).
 *
 * The state is a pure function of the two facts (sk_shutdown & SEND_SHUTDOWN, LKL_HS_PEER_EOF), and every actor sets its fact FIRST and then calls this: the loop converges on
 * f(final facts) whatever the interleaving (the old read-modify-write let a stale thread overwrite CLOSE_WAIT with ESTABLISHED forever, and an EOF learned while the connect
 * was still being finished - state not yet ESTABLISHED - was never folded in: a 2-vCPU loopback stress saw 1-3 % of rounds with TCP_INFO state 1 after recv() == 0).
 */
static void host_state_update(struct lkl_host_sock *socket)
{
	struct sock *sk = &socket->inet.sk;

	if (sk->sk_type != SOCK_STREAM)
		return;
	for (;;) {
		unsigned char old = READ_ONCE(sk->sk_state), state;
		bool sent, eof;

		if (old != TCP_ESTABLISHED && old != TCP_FIN_WAIT2 && old != TCP_CLOSE_WAIT && old != TCP_LAST_ACK)
			return;
		smp_mb();				/* order our caller's fact (set_bit / sk_shutdown) before the reads below */
		sent = READ_ONCE(sk->sk_shutdown) & SEND_SHUTDOWN;
		eof = test_bit(LKL_HS_PEER_EOF, &socket->flags);
		if (sent && eof)
			state = TCP_LAST_ACK;
		else if (sent)
			state = TCP_FIN_WAIT2;
		else if (eof)
			state = TCP_CLOSE_WAIT;
		else
			state = TCP_ESTABLISHED;
		if (state == old)
			return;
		if (cmpxchg(&sk->sk_state, old, state) == old) {
			HT(LKL_HT_STATE, old, state, socket->handle, host_trace_ino(sk), 0, sent << 1 | eof, 0, 0);
			return;
		}
	}
}

/*
 * tcp_reset() -> tcp_done(): a reset connection is TCP_CLOSE with both directions shut, whichever half-closed state it was in.  The host reports it as a pending socket error
 * (POLL ERROR, or recv -ECONNRESET/-EPIPE/-ECONNABORTED/-ETIMEDOUT); the mirror follows, so TCP_INFO / ss agree with the error the guest just read.
 */
static void host_note_reset(struct lkl_host_sock *socket)
{
	struct sock *sk = &socket->inet.sk;

	if (sk->sk_type != SOCK_STREAM)
		return;
	for (;;) {
		unsigned char old = READ_ONCE(sk->sk_state);

		if (old != TCP_ESTABLISHED && old != TCP_FIN_WAIT2 && old != TCP_CLOSE_WAIT && old != TCP_LAST_ACK)
			return;
		if (cmpxchg(&sk->sk_state, old, TCP_CLOSE) == old) {
			HT(LKL_HT_RESET, old, TCP_CLOSE, socket->handle, host_trace_ino(sk), 0, 0, 0, 0);
			WRITE_ONCE(sk->sk_shutdown, SHUTDOWN_MASK);
			return;
		}
	}
}

/*
 * A non-blocking connect() leaves the mirror in SYN_SENT until something polls (host_poll moves it).  A recv()/send() that moved data - or recv() == 0, the peer's FIN - proves the
 * connection completed: without this a program that never polls its connecting socket (it just calls recv) kept TCP_INFO / ss at SYN_SENT forever, even after the FIN.
 */
static void host_connect_done(struct socket *sock)
{
	struct sock *sk = sock->sk;

	if (sk->sk_type != SOCK_STREAM || READ_ONCE(sk->sk_state) != TCP_SYN_SENT)
		return;
	if (cmpxchg(&sk->sk_state, TCP_SYN_SENT, TCP_ESTABLISHED) != TCP_SYN_SENT)
		return;
	if (sock->state == SS_CONNECTING)
		sock->state = SS_CONNECTED;
	host_names_stale(host_sk(sock));
	host_state_update(host_sk(sock));
}

/*
 * The peer's FIN is visible to the host the moment it arrives, not when the guest next reads: poll/ss/TCP_INFO see CLOSE_WAIT as Linux's state machine has it.  `events` is a POLL
 * result of the host (EPOLLRDHUP = the core's "peer FIN seen").
 */
static void host_learn_fin(struct lkl_host_sock *socket, int events)
{
	struct sock *sk = &socket->inet.sk;

	/* our own shutdown(SHUT_RD) also reads as EOF at the host, and does not move Linux's state */
	if (events > 0 && (events & EPOLLRDHUP) && sk->sk_type == SOCK_STREAM && !(READ_ONCE(sk->sk_shutdown) & RCV_SHUTDOWN)) {
#ifdef HOST_SOCKET_NO_SELFHEAL
		if (!test_and_set_bit(LKL_HS_PEER_EOF, &socket->flags))
			host_state_update(socket);
#else
		set_bit(LKL_HS_PEER_EOF, &socket->flags);
		host_state_update(socket);		/* idempotent: also when another actor set the bit first (an earlier fold may have raced a state write) */
#endif
	}
}

/* ss / /proc/net/tcp must show the peer's FIN even when nobody reads or polls the socket: ask the host once per snapshot for an ESTABLISHED stream socket. */
static void host_probe_fin(struct lkl_host_sock *socket)
{
	struct lkl_host_socket_request poll = { .handle = socket->handle, .events = LKL_HOST_SOCKET_READABLE };

	if (socket->inet.sk.sk_type == SOCK_STREAM && READ_ONCE(socket->inet.sk.sk_state) == TCP_ESTABLISHED)
		host_learn_fin(socket, host_call_park(LKL_HOST_SOCKET_POLL, &poll));
	host_state_heal(socket);
}

/* `views`: the peer names and FIN state the /proc/net and sock_diag views show.  A bind() conflict check needs only the local names, and waits for no
 * other socket's peer. */
static void host_snapshot_collect(struct net *net, int type, struct lkl_host_snapshot *snapshot, bool views)
{
	struct lkl_host_sock *socket, **array = NULL;
	unsigned int count = 0, capacity = 0, i;

	snapshot->sock = NULL;
	snapshot->count = 0;
	rcu_read_lock();
	list_for_each_entry_rcu(socket, &host_sockets, link)
		count++;
	rcu_read_unlock();
	capacity = count + 16;
	array = kvcalloc(capacity, sizeof(*array), GFP_KERNEL);
	if (!array)
		return;
	count = 0;
	rcu_read_lock();
	list_for_each_entry_rcu(socket, &host_sockets, link) {
		struct sock *sk = &socket->inet.sk;

		if (count == capacity || sk->sk_type != type || !net_eq(sock_net(sk), net))
			continue;
		if (!refcount_inc_not_zero(&sk->sk_refcnt))
			continue;
		array[count++] = socket;
	}
	rcu_read_unlock();
	for (i = 0; i < count; i++) {
		/* per socket: a second reader must not see a name the first one is still writing */
		mutex_lock(&array[i]->name_mutex);
		host_name_refresh(array[i], false);
		if (views)
			host_name_refresh(array[i], true);
		mutex_unlock(&array[i]->name_mutex);
		if (views)
			host_probe_fin(array[i]);
	}
	snapshot->sock = array;
	snapshot->count = count;
}

void lkl_host_snapshot_take(struct net *net, int type, struct lkl_host_snapshot *snapshot)
{
	host_snapshot_collect(net, type, snapshot, true);
}

void lkl_host_snapshot_put(struct lkl_host_snapshot *snapshot)
{
	unsigned int i;

	for (i = 0; i < snapshot->count; i++)
		sock_put(&snapshot->sock[i]->inet.sk);
	kvfree(snapshot->sock);
	snapshot->sock = NULL;
	snapshot->count = 0;
}

static void host_sync_reuse(struct socket *sock);

static u32 host_ready_generation(struct socket *sock, int direction)
{
	unsigned int slot = host_slot(host_sk(sock)->handle);

	return direction == LKL_HOST_SOCKET_READABLE ?
		smp_load_acquire(&host_ready_map.rcv_gen[slot]) :
		smp_load_acquire(&host_ready_map.snd_gen[slot]);
}

/*
 * The guest's half of the IRQ mitigation (struct lkl_host_socket_ready): a direction is armed when this side has seen it not ready.  An upcall advances the
 * generation, issues a full barrier, and raises the IRQ only if it clears the arm bit.  Here: set the bit, full barrier, re-read the generation.  Either the
 * re-read sees the upcall's new generation (and the caller looks again), or the upcall sees the bit and raises.  A bit that is already set needs no recheck:
 * the upcall that clears it raises the IRQ.
 */
static unsigned long *host_arm_bits(int direction)
{
	BUILD_BUG_ON(sizeof(unsigned long) != sizeof(host_ready_map.rcv_arm[0]));
	return (unsigned long *)(direction == LKL_HOST_SOCKET_READABLE ? host_ready_map.rcv_arm : host_ready_map.snd_arm);
}

/* True when this call set the bit: the caller must then re-read the generation. */
static bool host_arm(unsigned int slot, int direction)
{
	unsigned long *arm = host_arm_bits(direction);

	if (test_bit(slot, arm))
		return false;
	set_bit(slot, arm);
	smp_mb__after_atomic();
	return true;
}

/* Every poll event a direction can carry. */
static unsigned int host_direction_events(int direction)
{
	return direction == LKL_HOST_SOCKET_READABLE ?
		EPOLLIN | EPOLLRDNORM | EPOLLPRI | EPOLLRDHUP | EPOLLERR | EPOLLHUP :
		EPOLLOUT | EPOLLWRNORM | EPOLLERR | EPOLLHUP;
}

/* An upcall ran between a call's generation sample and the arm: nobody raised the IRQ for it.  Wake the pollers ourselves; a spurious wake costs them one re-poll. */
static void host_wake_direction(struct socket *sock, int direction)
{
	struct socket_wq *wq;

	rcu_read_lock();
	wq = rcu_dereference(sock->sk->sk_wq);
	if (skwq_has_sleeper(wq))
		wake_up_interruptible_poll(&wq->wait, host_direction_events(direction));
	rcu_read_unlock();
}

/* After a data call: arm the direction (a no-op while the bit is still set), and if an upcall slipped in since the call's generation sample, wake the pollers ourselves.  Armed whatever
 * the answer: an epoll ET reader that stopped after a partial read, with bytes still queued, is told by the NEXT arrival exactly as Linux does; the saving is that no IRQ is raised
 * for arrivals between one call and the next arming. */
static void host_arm_after_call(struct socket *sock, int direction, u32 generation)
{
	unsigned int slot = host_slot(host_sk(sock)->handle);

	if (host_arm(slot, direction) && host_ready_generation(sock, direction) != generation)
		host_wake_direction(sock, direction);
}

/*
 * A completed data call (or accept) can consume the last byte or fill the last send slot.  `post` is the host's word for the call's direction after the call
 * (LKL_HOST_SOCKET_POST_VALID | its READABLE/WRITABLE bit, 0 = unknown), applied to the cache only while the generation is still the one sampled before the call: an
 * upcall that moved it carries a newer mask, and a stale negative would be a hang.  `arm`: tell the next change - every receive (an edge-triggered reader waits
 * for the next arrival), but only a short or refused send (Linux raises EPOLLOUT only after a send ran out of room; an ACK is no event).
 */
static void host_ready_used(struct socket *sock, int direction, u32 generation,
			    int result, u32 post, bool arm)
{
	struct lkl_host_sock *socket = host_sk(sock);
	unsigned int slot = host_slot(socket->handle);
	unsigned long flags;

	if (result < 0 && result != -EAGAIN)
		return;
	spin_lock_irqsave(&socket->ready_lock, flags);
	socket->ready_epoch++;
	if (result >= 0) {
		bool fresh = (post & LKL_HOST_SOCKET_POST_VALID) &&
			host_ready_generation(sock, direction) == generation;

		if (socket->ready_valid) {
			if (fresh) {
				socket->ready_mask = (socket->ready_mask & ~direction) | (post & direction);
				if (direction == LKL_HOST_SOCKET_READABLE)
					socket->seen_rcv_gen = generation;
				else
					socket->seen_snd_gen = generation;
			} else {
				socket->ready_valid = false;
			}
		}
	} else if (socket->ready_valid) {
		if (direction == LKL_HOST_SOCKET_READABLE ?
		    socket->seen_rcv_gen == generation &&
		    smp_load_acquire(&host_ready_map.rcv_gen[slot]) == generation :
		    socket->seen_snd_gen == generation &&
		    smp_load_acquire(&host_ready_map.snd_gen[slot]) == generation)
			socket->ready_mask &= ~direction;
	}
	spin_unlock_irqrestore(&socket->ready_lock, flags);
	if (arm)
		host_arm_after_call(sock, direction, generation);
}

/*
 * A receive on a socket the cache knows to be empty needs no host call (and no pinned pages): arm it and answer EAGAIN here.  True only while the cache is
 * current and nothing arrived since the arm, as host_arm_after_call() pairs with the upcall.
 */
static bool host_known_empty(struct socket *sock)
{
	struct lkl_host_sock *socket = host_sk(sock);
	unsigned int slot = host_slot(socket->handle);
	unsigned long flags;
	u32 generation = host_ready_generation(sock, LKL_HOST_SOCKET_READABLE);
	bool empty;

	if (READ_ONCE(sock->sk->sk_shutdown) & RCV_SHUTDOWN)
		return false;				/* the host answers 0 */
	spin_lock_irqsave(&socket->ready_lock, flags);
	empty = socket->ready_valid && socket->seen_rcv_gen == generation &&
		!(socket->ready_mask & LKL_HOST_SOCKET_READABLE);
	spin_unlock_irqrestore(&socket->ready_lock, flags);
	if (!empty)
		return false;
	(void)host_arm(slot, LKL_HOST_SOCKET_READABLE);
	smp_mb();
	return host_ready_generation(sock, LKL_HOST_SOCKET_READABLE) == generation;
}

/* Readiness as of the generations sampled on entry (returned through *rcv and *snd): the cache while it is valid, else the host's POLL. */
static int host_ready_eval(struct socket *sock, int events, u32 *rcv, u32 *snd)
{
	struct lkl_host_sock *socket = host_sk(sock);
	unsigned int slot = host_slot(socket->handle);
	struct lkl_host_socket_request request = {
		.handle = socket->handle,
		.events = LKL_HOST_SOCKET_READABLE | LKL_HOST_SOCKET_WRITABLE |
			LKL_HOST_SOCKET_ERROR | LKL_HOST_SOCKET_HANGUP |
			(sock->type == SOCK_STREAM ? EPOLLPRI : 0),
	};
	/* A listener is cacheable too: its upcall moves the generation with an unknown mask, so a new connection always forces a real POLL (which pre-accepts it),
	 * and host_accept_impl invalidates the cache when it hands the connection out. */
	bool cacheable = sock->type == SOCK_DGRAM ||
		(sock->type == SOCK_STREAM &&
		 ((sock->state == SS_CONNECTED &&
		   READ_ONCE(sock->sk->sk_state) != TCP_SYN_SENT) ||
		  READ_ONCE(sock->sk->sk_state) == TCP_LISTEN));
	unsigned long flags;
	u32 rcv_gen, snd_gen, epoch;
	int result;
	u64 start = lkl_pf_active() && lkl_pf_target() ? lkl_pf_now_ns() : 0;

	host_sync_reuse(sock);
	rcv_gen = smp_load_acquire(&host_ready_map.rcv_gen[slot]);
	snd_gen = smp_load_acquire(&host_ready_map.snd_gen[slot]);
	spin_lock_irqsave(&socket->ready_lock, flags);
	epoch = socket->ready_epoch;
	if (cacheable && socket->ready_valid) {
		if (socket->seen_rcv_gen != rcv_gen) {
			u32 mask = smp_load_acquire(&host_ready_map.rcv_mask[slot]);

			if (!(mask & LKL_HOST_SOCKET_READY_UNKNOWN) &&
			    smp_load_acquire(&host_ready_map.rcv_gen[slot]) == rcv_gen) {
				socket->ready_mask =
					(socket->ready_mask & ~LKL_HOST_SOCKET_READABLE) |
					(mask & LKL_HOST_SOCKET_READABLE);
				socket->seen_rcv_gen = rcv_gen;
			}
		}
		if (socket->seen_snd_gen != snd_gen) {
			u32 mask = smp_load_acquire(&host_ready_map.snd_mask[slot]);

			if (!(mask & LKL_HOST_SOCKET_READY_UNKNOWN) &&
			    smp_load_acquire(&host_ready_map.snd_gen[slot]) == snd_gen) {
				socket->ready_mask =
					(socket->ready_mask & ~LKL_HOST_SOCKET_WRITABLE) |
					(mask & LKL_HOST_SOCKET_WRITABLE);
				socket->seen_snd_gen = snd_gen;
			}
		}
	}
	if (cacheable && socket->ready_valid &&
	    socket->seen_rcv_gen == rcv_gen && socket->seen_snd_gen == snd_gen &&
	    smp_load_acquire(&host_ready_map.rcv_gen[slot]) == rcv_gen &&
	    smp_load_acquire(&host_ready_map.snd_gen[slot]) == snd_gen) {
		result = socket->ready_mask;
		spin_unlock_irqrestore(&socket->ready_lock, flags);
		if (start)
			lkl_pf_rec(0x704, lkl_pf_gtid(), start, lkl_pf_now_ns(),
				   request.handle, events, (u32)result | BIT_ULL(32));
	} else {
		spin_unlock_irqrestore(&socket->ready_lock, flags);
		if (!cacheable)
			request.events = events;
		result = host_call_park(LKL_HOST_SOCKET_POLL, &request);
		if (cacheable) {
			spin_lock_irqsave(&socket->ready_lock, flags);
			if (result >= 0 && socket->ready_epoch == epoch &&
			    !(result & (LKL_HOST_SOCKET_ERROR | LKL_HOST_SOCKET_HANGUP |
					 EPOLLPRI | EPOLLRDHUP)) &&
			    smp_load_acquire(&host_ready_map.rcv_gen[slot]) == rcv_gen &&
			    smp_load_acquire(&host_ready_map.snd_gen[slot]) == snd_gen) {
				socket->seen_rcv_gen = rcv_gen;
				socket->seen_snd_gen = snd_gen;
				socket->ready_mask = result;
				socket->ready_valid = true;
			} else {
				socket->ready_valid = false;
			}
			spin_unlock_irqrestore(&socket->ready_lock, flags);
		}
		if (start)
			lkl_pf_rec(0x704, lkl_pf_gtid(), start, lkl_pf_now_ns(),
				   request.handle, events, (u32)result);
	}
	*rcv = rcv_gen;
	*snd = snd_gen;
	return result;
}

/*
 * Readiness for `events`, with the generations it was computed from.  A direction the caller wants and the answer says is not ready is armed (one-shot IRQ),
 * and if that arming was new the generations are re-read: an upcall that ran before the bit was visible has moved them and the answer is computed again.
 * The receive direction is armed even when readable while no close or error has been reported: a FIN or reset behind unread data is otherwise never
 * announced to a waiter for hang-up alone.
 */
static int host_ready(struct socket *sock, int events, u32 *rcv_gen, u32 *snd_gen)
{
	struct lkl_host_sock *socket = host_sk(sock);
	unsigned int slot = host_slot(socket->handle);
	int result;

	for (;;) {
		bool armed = false, watch = false;

		result = host_ready_eval(sock, events, rcv_gen, snd_gen);
		if (result < 0)
			break;
		if (!(result & (LKL_HOST_SOCKET_ERROR | LKL_HOST_SOCKET_HANGUP))) {
			if ((events & (LKL_HOST_SOCKET_READABLE | LKL_HOST_SOCKET_ERROR | LKL_HOST_SOCKET_HANGUP)) &&
			    !(result & EPOLLRDHUP)) {
				if (!(result & LKL_HOST_SOCKET_READABLE))
					armed |= host_arm(slot, LKL_HOST_SOCKET_READABLE);
				else
					watch = host_arm(slot, LKL_HOST_SOCKET_READABLE);
			}
			if ((events & LKL_HOST_SOCKET_WRITABLE) && !(result & LKL_HOST_SOCKET_WRITABLE))
				armed |= host_arm(slot, LKL_HOST_SOCKET_WRITABLE);
		}
		if (watch && smp_load_acquire(&host_ready_map.rcv_gen[slot]) != *rcv_gen)
			host_wake_direction(sock, LKL_HOST_SOCKET_READABLE);	/* a change slipped in before the arm: the waiters look again */
		if (!armed ||
		    (smp_load_acquire(&host_ready_map.rcv_gen[slot]) == *rcv_gen &&
		     smp_load_acquire(&host_ready_map.snd_gen[slot]) == *snd_gen))
			break;
	}
	host_learn_fin(socket, result);
	host_state_heal(socket);
	return result;
}

/*
 * Sleep until something changes after the readiness probe that sampled `rcv_gen` / `snd_gen` (and sk_shutdown / sk_err).  The probe runs with the task
 * running, so it released its guest CPU around any host call; only then is the task put on the wait queue.
 */
static void host_sleep(struct socket *sock, u32 rcv_gen, u32 snd_gen, u8 shutdown, int error, long *timeo)
{
	struct sock *sk = sock->sk;
	unsigned int slot = host_slot(host_sk(sock)->handle);
	DEFINE_WAIT(wait);

	prepare_to_wait(sk_sleep(sk), &wait, TASK_INTERRUPTIBLE);
	if (smp_load_acquire(&host_ready_map.rcv_gen[slot]) == rcv_gen &&
	    smp_load_acquire(&host_ready_map.snd_gen[slot]) == snd_gen &&
	    READ_ONCE(sk->sk_shutdown) == shutdown && READ_ONCE(sk->sk_err) == error)
		*timeo = schedule_timeout(*timeo);
	finish_wait(sk_sleep(sk), &wait);
}

/*
 * Wait until the host reports `events` (or an error / hangup, or - for a sender - our own shutdown(SHUT_WR)).  *timeo is the remaining
 * sock_rcvtimeo()/sock_sndtimeo() budget in jiffies, updated as it runs down (MAX_SCHEDULE_TIMEOUT = wait forever, the SO_RCVTIMEO/SO_SNDTIMEO default); it
 * is spent across the callers' retry rounds like Linux's sk_wait_data().  An expired budget is -EAGAIN (connect maps it to -EINPROGRESS), a signal
 * -ERESTARTSYS with no timeout and -EINTR with one (sock_intr_errno()).
 */
static int host_wait(struct socket *sock, int events, long *timeo)
{
	for (;;) {
		u8 shutdown = READ_ONCE(sock->sk->sk_shutdown);
		int error = READ_ONCE(sock->sk->sk_err);
		u32 rcv_gen, snd_gen;
		int result = host_ready(sock, events, &rcv_gen, &snd_gen);

		if (result < 0 || (result & (events | LKL_HOST_SOCKET_ERROR | LKL_HOST_SOCKET_HANGUP)))
			return result;
		if ((events & LKL_HOST_SOCKET_WRITABLE) && (shutdown & SEND_SHUTDOWN))
			return result | LKL_HOST_SOCKET_WRITABLE;
		if (signal_pending(current))
			return *timeo == MAX_SCHEDULE_TIMEOUT ? -ERESTARTSYS : -EINTR;
		if (!*timeo)
			return -EAGAIN;
		host_sleep(sock, rcv_gen, snd_gen, shutdown, error, timeo);
	}
}

/*
 * A host_wait that reports ready while the retried call still answers -EAGAIN makes no progress (MSG_ERRQUEUE was one such case).  The retry
 * loops below must never monopolise the lease: after a few ready-but-EAGAIN rounds sleep a tick between rounds, interruptibly, so signals
 * still end the syscall and every other guest thread runs.
 */
static int host_retry_pause(unsigned int *rounds)
{
	if (++*rounds <= 8)
		return 0;
	if (signal_pending(current))
		return -ERESTARTSYS;
	schedule_timeout_interruptible(1);
	return 0;
}


/*
 * A stream call that already moved bytes returns their count; a socket error that ended it then stays pending for the next call, as tcp_sendmsg() /
 * tcp_recvmsg() leave sk_err (the host call that reported it consumed it).  EAGAIN and signals are not socket errors; EPIPE comes back by itself.
 */
static void host_keep_error(struct socket *sock, int error)
{
	if (error < 0 && error != -EAGAIN && error != -EPIPE && error != -EINTR && error != -ERESTARTSYS && error != -ENOMEM && error != -EFAULT)
		WRITE_ONCE(sock->sk->sk_err, -error);
}

/* One host send: what it moved, -EAGAIN (no room; armed), LKL_HOST_SOCKET_NOBUFS (no host memory, no event will follow), or why none could. */
static int host_send_once(struct socket *sock, struct lkl_host_socket_request *request)
{
	u32 gen = host_ready_generation(sock, LKL_HOST_SOCKET_WRITABLE);
	int result;

	request->post_mask = 0;
	result = host_call_park(LKL_HOST_SOCKET_SENDMSG, request);
	host_ready_used(sock, LKL_HOST_SOCKET_WRITABLE, gen, result, request->post_mask,
			result < 0 || (u32)result < request->length);
	return result;
}

/*
 * A non-blocking send found no host memory: the send buffer has room, so no upcall will announce it.  One jiffy later drop the cached readiness and wake the
 * writers, so a poll asks the host again (and an edge-triggered waiter gets its edge).
 */
static void host_retry_work(struct work_struct *work)
{
	struct lkl_host_sock *socket = container_of(to_delayed_work(work), struct lkl_host_sock, retry_work);
	struct socket *sock = READ_ONCE(socket->inet.sk.sk_socket);
	unsigned long flags;

	if (!sock)
		return;
	spin_lock_irqsave(&socket->ready_lock, flags);
	socket->ready_epoch++;
	socket->ready_valid = false;
	spin_unlock_irqrestore(&socket->ready_lock, flags);
	host_wake_direction(sock, LKL_HOST_SOCKET_WRITABLE);
}

/*
 * A send that moved nothing, with *timeo left: wait for what stopped it - room, or (NOBUFS) a timer - and say whether to send again (0) or end with an
 * error.  A positive return is the hang-up / error bits the wait ended with: one more send reports it.
 */
static int host_send_wait(struct socket *sock, int result, long *timeo, unsigned int *rounds)
{
	if (result == LKL_HOST_SOCKET_NOBUFS) {
		if (signal_pending(current))
			return *timeo == MAX_SCHEDULE_TIMEOUT ? -ERESTARTSYS : -EINTR;
		if (*timeo == MAX_SCHEDULE_TIMEOUT)
			schedule_timeout_interruptible(1);
		else
			*timeo -= 1 - min(schedule_timeout_interruptible(1), 1L);
		return 0;
	}
	result = host_wait(sock, LKL_HOST_SOCKET_WRITABLE, timeo);
	if (result < 0)
		return result;
	if (result & (LKL_HOST_SOCKET_HANGUP | LKL_HOST_SOCKET_ERROR))
		return result & (LKL_HOST_SOCKET_HANGUP | LKL_HOST_SOCKET_ERROR);
	return host_retry_pause(rounds);
}

/* A send that ends without room (no budget left): EAGAIN, and for NOBUFS the timed writable event. */
static int host_send_again(struct socket *sock, int result)
{
	if (result != LKL_HOST_SOCKET_NOBUFS)
		return result;
	schedule_delayed_work(&host_sk(sock)->retry_work, 1);
	return -EAGAIN;
}

/*
 * MSG_MORE / TCP_CORK / UDP_CORK: the data is held here (struct lkl_host_sock) and goes out with the next send without MSG_MORE (one segment / one datagram, as Linux's
 * write queue would build it), when the socket is uncorked, on shutdown/close, or - streams - after Linux's 200 ms.  A full buffer (HOST_IO_BYTES: a datagram's maximum,
 * what Linux's MSS-sized segments would already have gone out as) is sent at once.  All of it is guest-side: the host socket never sees a cork (the core keeps TCP_NODELAY on).
 */
#define HOST_CORK_DELAY msecs_to_jiffies(200)

/* cork_lock held; never waits.  Stream: the unsent tail stays held; datagram: sent whole or dropped. */
static int host_cork_flush(struct socket *sock)
{
	struct lkl_host_sock *socket = host_sk(sock);
	struct lkl_host_socket_request request = {
		.handle = socket->handle,
		.address = socket->cork_alen ? (struct sockaddr *)&socket->cork_addr : NULL,
		.address_length = socket->cork_alen,
		.buffer = socket->cork_buf,
		.length = socket->cork_len,
	};
	int result;

	if (!socket->cork_len)
		return 0;
	result = host_send_once(sock, &request);
	if (result == LKL_HOST_SOCKET_NOBUFS)
		result = -EAGAIN;			/* the caller's timer retries */
	if (sock->type == SOCK_STREAM && (result == -EAGAIN || (result > 0 && (unsigned int)result < socket->cork_len))) {
		if (result > 0) {
			memmove(socket->cork_buf, socket->cork_buf + result, socket->cork_len - result);
			socket->cork_len -= result;
		}
		return result;
	}
	socket->cork_len = 0;
	socket->cork_alen = 0;
	return result;
}

/*
 * cork_lock held.  Linux's close()/shutdown()/uncork never wait for the peer: the held bytes are pushed asynchronously.  One non-blocking attempt now, the rest from the work item
 * (every tick) - a non-blocking flush that met EAGAIN used to DROP the tail of a sendfile()/MSG_MORE stream (Go's net.TestSendfile: 524168 of 567198 bytes arrived).
 */
static void host_cork_flush_async(struct socket *sock)
{
	struct lkl_host_sock *socket = host_sk(sock);

	(void)host_cork_flush(sock);
	if (socket->cork_len)
		mod_delayed_work(system_wq, &socket->cork_work, 1);
}

/* a closed socket whose held bytes could not all be sent yet: the work item owns the host handle until they are out (or the deadline), then closes it */
struct host_orphan {
	struct delayed_work work;
	unsigned long handle;
	void *buffer;
	unsigned int length, offset;
	unsigned long deadline;
};

static void host_orphan_work(struct work_struct *work)
{
	struct host_orphan *orphan = container_of(to_delayed_work(work), struct host_orphan, work);
	struct lkl_host_socket_request request = { .handle = orphan->handle };

	while (orphan->offset < orphan->length) {
		int sent;

		request.buffer = orphan->buffer + orphan->offset;
		request.length = orphan->length - orphan->offset;
		sent = host_call(LKL_HOST_SOCKET_SENDMSG, &request);
		if (sent > 0) {
			orphan->offset += sent;
			continue;
		}
		if ((sent == -EAGAIN || sent == LKL_HOST_SOCKET_NOBUFS) && time_before(jiffies, orphan->deadline)) {
			schedule_delayed_work(&orphan->work, 1);
			return;
		}
		break;
	}
	memset(&request, 0, sizeof(request));
	request.handle = orphan->handle;
	(void)host_call(LKL_HOST_SOCKET_CLOSE, &request);
	kvfree(orphan->buffer);
	kfree(orphan);
}

static void host_cork_timer(struct work_struct *work)
{
	struct lkl_host_sock *socket = container_of(to_delayed_work(work), struct lkl_host_sock, cork_work);
	struct socket *sock = READ_ONCE(socket->inet.sk.sk_socket);
	int result;

	if (!sock)
		return;
	mutex_lock(&socket->cork_lock);
	result = host_cork_flush(sock);
	if (socket->cork_len) {
		schedule_delayed_work(&socket->cork_work, result == -EAGAIN ? 1 : 0);	/* the host buffer is full or the flush was partial: try again */
	} else if (socket->cork_shutdown) {
		struct lkl_host_socket_request request = { .handle = socket->handle, .how = socket->cork_shutdown - 1 };

		socket->cork_shutdown = 0;						/* the FIN follows the last held byte */
		(void)host_call(LKL_HOST_SOCKET_SHUTDOWN, &request);
	} else if (result < 0) {
		WRITE_ONCE(socket->inet.sk.sk_err, -result);			/* tcp_write_timer reports a failed deferred send through sk_err */
		sk_error_report(&socket->inet.sk);
	}
	mutex_unlock(&socket->cork_lock);
}

/* The poll events a direction's upcall mask stands for. */
static unsigned int host_changed_events(int direction, u32 mask)
{
	unsigned int events = 0;

	if (mask & (LKL_HOST_SOCKET_READY_UNKNOWN | LKL_HOST_SOCKET_ERROR))
		return host_direction_events(direction);
	if (direction == LKL_HOST_SOCKET_WRITABLE)
		return mask & LKL_HOST_SOCKET_WRITABLE ? EPOLLOUT | EPOLLWRNORM : 0;
	if (mask & LKL_HOST_SOCKET_READABLE)
		events |= EPOLLIN | EPOLLRDNORM;
	if (mask & EPOLLRDHUP)
		events |= EPOLLIN | EPOLLRDNORM | EPOLLRDHUP;
	return events;
}

static irqreturn_t host_socket_interrupt(int irq, void *opaque)
{
	u64 words = xchg(&host_ready_map.words, 0);
	unsigned long flags;
	u64 started = lkl_pf_active() && lkl_pf_target() ? lkl_pf_now_ns() : 0;
	u64 initial_words = words;
	unsigned int woken = 0;

	if (!words)
		return IRQ_HANDLED;
	/*
	 * Keep d001f155a's waitqueue lifetime rule: release removes the slot
	 * before sock_orphan() clears sk_wq. A pending bit for a reused slot
	 * can only cause an extra poll of the replacement socket.
	 */
	spin_lock_irqsave(&host_sockets_lock, flags);
	while (words) {
		unsigned int word = __ffs64(words);
		u64 slots = xchg(&host_ready_map.slots[word], 0);

		words &= words - 1;
		while (slots) {
			unsigned int slot = word * 64 + __ffs64(slots);
			struct lkl_host_sock *socket = host_slots[slot];
			struct socket_wq *wq;
			u32 rcv_gen, snd_gen;
			unsigned int events = 0;

			slots &= slots - 1;
			if (!socket)
				continue;
			rcv_gen = smp_load_acquire(&host_ready_map.rcv_gen[slot]);
			snd_gen = smp_load_acquire(&host_ready_map.snd_gen[slot]);
			/* Only the bits that apply: ERR/HUP always pass every poll filter, so they are sent only for an error or a close, and an
			 * acknowledgement wakes no one waiting for input. */
			if (rcv_gen != socket->irq_rcv_gen)
				events |= host_changed_events(LKL_HOST_SOCKET_READABLE,
							      smp_load_acquire(&host_ready_map.rcv_mask[slot]));
			if (snd_gen != socket->irq_snd_gen)
				events |= host_changed_events(LKL_HOST_SOCKET_WRITABLE,
							      smp_load_acquire(&host_ready_map.snd_mask[slot]));
			socket->irq_rcv_gen = rcv_gen;
			socket->irq_snd_gen = snd_gen;
			if (!events)
				continue;
			woken++;
			wq = rcu_dereference_protected(socket->inet.sk.sk_wq,
				lockdep_is_held(&host_sockets_lock));
			if (skwq_has_sleeper(wq))
				wake_up_interruptible_poll(&wq->wait, events);
		}
	}
	spin_unlock_irqrestore(&host_sockets_lock, flags);
	if (started)
		lkl_pf_rec(0x706, lkl_pf_gtid(), started, lkl_pf_now_ns(),
			   hweight64(initial_words), woken, lkl_cpu_self());
	return IRQ_HANDLED;
}

static int host_socket_initialize(void)
{
	struct lkl_host_socket_request request = {0};
	int result;

	if (!lkl_ops->host_socket)
		return 0;
	host_socket_irq = lkl_get_free_irq("host-socket");
	if (host_socket_irq < 0)
		return host_socket_irq;
	result = request_irq(host_socket_irq, host_socket_interrupt, 0,
		"host-socket", &host_sockets);
	if (result)
		goto release_irq;
	request.irq = host_socket_irq;
	request.buffer = &host_ready_map;
	request.length = sizeof(host_ready_map);
	result = host_call(LKL_HOST_SOCKET_REGISTER_IRQ, &request);
	if (result)
		goto release_handler;
	result = lkl_host_proc_init();	/* /proc/net/{tcp,tcp6,udp,udp6} of the init netns */
	if (result)
		pr_warn("host sockets: /proc/net tables not installed: %d\n", result);
	if (lkl_host_trace_init())
		pr_warn("host sockets: event ring not installed\n");
	return 0;

release_handler:
	free_irq(host_socket_irq, &host_sockets);
release_irq:
	lkl_put_irq(host_socket_irq, "host-socket");
	host_socket_irq = 0;
	return result;
}
late_initcall(host_socket_initialize);

static struct proto host_socket_proto = {
	.name = "HOSTSOCK",
	.owner = THIS_MODULE,
	.obj_size = sizeof(struct lkl_host_sock),
};

bool lkl_host_sock_is(const struct sock *sk)
{
	return sk->sk_prot == &host_socket_proto;
}

static int host_attach(struct net *net, struct socket *sock, int family,
	int protocol, unsigned long handle, int kern)
{
	struct lkl_host_sock *socket;
	struct sock *sk;
	unsigned long flags;
	unsigned int slot = host_slot(handle);

	if (slot >= ARRAY_SIZE(host_slots))
		return -EBADF;
	sk = sk_alloc(net, family, GFP_KERNEL, &host_socket_proto, kern);
	if (!sk)
		return -ENOMEM;
	sock_init_data(sock, sk);
	set_bit(SOCK_CUSTOM_SOCKOPT, &sock->flags);		/* SOL_SOCKET options go through host_setsockopt (see there) */
	mutex_init(&host_sk(sock)->cork_lock);
	mutex_init(&host_sk(sock)->name_mutex);
	INIT_DELAYED_WORK(&host_sk(sock)->cork_work, host_cork_timer);
	INIT_DELAYED_WORK(&host_sk(sock)->retry_work, host_retry_work);
	spin_lock_init(&host_sk(sock)->ready_lock);
	sk->sk_family = family;
	sk->sk_protocol = protocol;
	socket = host_sk(sock);
	socket->handle = handle;
	socket->family = family;
	socket->protocol = protocol;
	socket->irq_rcv_gen = smp_load_acquire(&host_ready_map.rcv_gen[slot]);
	socket->irq_snd_gen = smp_load_acquire(&host_ready_map.snd_gen[slot]);
	/* The views below (and sock_diag) read these under RCU or a reference: free through an RCU grace period, publish the mirror before the list. */
	sock_set_flag(sk, SOCK_RCU_FREE);
	sk->sk_state = TCP_CLOSE;
#if IS_ENABLED(CONFIG_IPV6)
	if (family == AF_INET6)
		inet_sk(sk)->pinet6 = &socket->inet6;
#endif
	host_names_stale(socket);
	spin_lock_irqsave(&host_sockets_lock, flags);
	list_add_tail_rcu(&socket->link, &host_sockets);
	host_slots[slot] = socket;
	spin_unlock_irqrestore(&host_sockets_lock, flags);
	HT(LKL_HT_ATTACH, 0, TCP_CLOSE, handle, 0, kern, family << 16 | protocol, 0, 0);
	return 0;
}

static void host_unpublish(struct lkl_host_sock *socket)
{
	unsigned long flags;

	spin_lock_irqsave(&host_sockets_lock, flags);
	host_slots[host_slot(socket->handle)] = NULL;
	list_del_rcu(&socket->link);
	spin_unlock_irqrestore(&host_sockets_lock, flags);
}

static struct socket *host_dhcp(struct socket *sock)
{
	return smp_load_acquire(&host_sk(sock)->dhcp);
}

struct sock *lkl_host_socket_effective_sk(struct socket *sock);
struct sock *lkl_host_socket_effective_sk(struct socket *sock)
{
	struct sock *sk = sock->sk;
	struct socket *local;

	if (!lkl_host_sock_is(sk))
		return sk;
	local = host_dhcp(sock);
	return local ? local->sk : sk;
}

static int host_release_impl(struct socket *sock)
{
	struct lkl_host_socket_request request = {0};
	struct sock *sk = sock->sk;
	struct lkl_host_sock *socket;
	struct host_orphan *orphaned = NULL;
	int result;

	if (!sk)
		return 0;
	socket = host_sk(sock);
	if (socket->dhcp) {
		sock_release(socket->dhcp);
		result = 0;
		goto drop_sock;
	}
	request.handle = socket->handle;
	cancel_delayed_work_sync(&socket->cork_work);
	cancel_delayed_work_sync(&socket->retry_work);
	if (socket->cork_len && sk->sk_type == SOCK_STREAM && !(sock_flag(sk, SOCK_LINGER) && !sk->sk_lingertime)) {
		mutex_lock(&socket->cork_lock);					/* tcp_close sends what is held before the FIN; a datagram is dropped (udp_destroy_sock) */
		(void)host_cork_flush(sock);
		if (socket->cork_len) {
			struct host_orphan *orphan = kzalloc(sizeof(*orphan), GFP_KERNEL);

			if (orphan) {
				INIT_DELAYED_WORK(&orphan->work, host_orphan_work);
				orphan->handle = socket->handle;
				orphan->buffer = socket->cork_buf;		/* the work item owns the rest, and with it the host handle */
				orphan->length = socket->cork_len;
				orphan->deadline = jiffies + 30 * HZ;
				socket->cork_buf = NULL;
				socket->cork_len = 0;
				orphaned = orphan;
			}
		}
		mutex_unlock(&socket->cork_lock);
	}
	kvfree(socket->cork_buf);
	socket->cork_buf = NULL;
	socket->cork_len = 0;
	if (sock_flag(sk, SOCK_LINGER) && !sk->sk_lingertime && sk->sk_type == SOCK_STREAM) {
		/*
		 * SO_LINGER {1,0} is an abortive close (RST).  sock_setsockopt() keeps it on the guest sock and never tells the host, so the peer saw a clean FIN/EOF
		 * instead of ECONNRESET.  Only the zero linger is passed on: a lingering close of N seconds would sleep inside the host.
		 */
		int linger[2] = { 1, 0 };
		struct lkl_host_socket_request abort = {
			.handle = socket->handle,
			.level = SOL_SOCKET,
			.option_name = SO_LINGER,
			.option = linger,
			.option_length = sizeof(linger),
		};

		(void)host_call_park(LKL_HOST_SOCKET_SETSOCKOPT, &abort);
	}
	host_unpublish(socket);
	if (orphaned) {
		schedule_delayed_work(&orphaned->work, 0);
		result = 0;
	} else {
		result = host_call_park(LKL_HOST_SOCKET_CLOSE, &request);
	}
drop_sock:
	sock_orphan(sk);
	sock->sk = NULL;
	sock_put(sk);
	return result;
}

/*
 * Check bind conflicts in the guest address space, before the host
 * translates explicit loopback aliases or guest interfaces. SO_REUSEADDR
 * and SO_REUSEPORT use the Linux sock flags and uid: both sockets must
 * request reuse, and TCP's SO_REUSEADDR does not permit a second listener.
 */
static bool host_bind_overlap(struct sock *self, struct sock *other, const struct sockaddr *address)
{
	bool other_any, wild;

	if (address->sa_family == AF_INET) {
		__be32 want = ((const struct sockaddr_in *)address)->sin_addr.s_addr;

		if (other->sk_family == AF_INET)
			return !want || !other->sk_rcv_saddr || want == other->sk_rcv_saddr;
#if IS_ENABLED(CONFIG_IPV6)
		if (other->sk_family == AF_INET6) {		/* a dual-stack :: listener holds every IPv4 address */
			other_any = ipv6_addr_any(&other->sk_v6_rcv_saddr);
			return other_any && !other->sk_ipv6only;
		}
#endif
		return false;
	}
#if IS_ENABLED(CONFIG_IPV6)
	if (address->sa_family == AF_INET6) {
		const struct in6_addr *want = &((const struct sockaddr_in6 *)address)->sin6_addr;

		if (other->sk_family == AF_INET6)
			return ipv6_addr_any(want) || ipv6_addr_any(&other->sk_v6_rcv_saddr) || ipv6_addr_equal(want, &other->sk_v6_rcv_saddr);
		if (other->sk_family == AF_INET) {
			wild = ipv6_addr_any(want) && !self->sk_ipv6only;
			return wild || (ipv6_addr_v4mapped(want) && want->s6_addr32[3] == other->sk_rcv_saddr);
		}
	}
#endif
	return false;
}

/*
 * SOL_SOCKET options are applied by the generic sock_setsockopt() to the guest's struct sock and never reach this driver, so the host socket never learned them: SO_REUSEADDR /
 * SO_REUSEPORT (a listener restart while a connection of the old listener is open - systemctl restart ssh.socket - got EADDRINUSE from the host), SO_OOBINLINE (the urgent
 * byte of python's ftplib abort() / telnet stayed out of the stream), SO_KEEPALIVE, SO_BROADCAST, SO_DONTROUTE.  Tell the host what the guest set, lazily: a compare of
 * six bits on the fast paths (bind, listen, connect, send, recv, poll), one host call per CHANGED option.  Buffer sizes (SO_SNDBUF/SO_RCVBUF) are not forwarded.
 */
static const struct { int option; unsigned int bit; } host_sync_table[] = {
	{ SO_REUSEADDR, 0 }, { SO_REUSEPORT, 1 }, { SO_OOBINLINE, 2 }, { SO_KEEPALIVE, 3 }, { SO_BROADCAST, 4 }, { SO_DONTROUTE, 5 },
};

static unsigned int host_options_wanted(struct sock *sk)
{
	return (sk->sk_reuse ? 1U : 0) | (sk->sk_reuseport ? 2U : 0) | (sock_flag(sk, SOCK_URGINLINE) ? 4U : 0) | (sock_flag(sk, SOCK_KEEPOPEN) ? 8U : 0) |
	       (sock_flag(sk, SOCK_BROADCAST) ? 16U : 0) | (sock_flag(sk, SOCK_LOCALROUTE) ? 32U : 0);
}

/*
 * SO_SNDBUF / SO_RCVBUF only reach the guest's struct sock (sock_setsockopt), so the host socket kept its large auto-tuned buffers: a program that sets 4 KiB buffers to make
 * the sender block (python's test_asyncio test_sendfile_close_peer_in_the_middle_of_receiving: 256 KiB sent into a peer that reads 1 KiB and closes) saw the whole transfer fit
 * into the host's buffers, and no error, in about 1 of 150 runs.  The value is Linux's effective one (doubled, clamped, SOCK_xxxBUF_LOCK set); a refusal (FreeBSD's maxsockbuf)
 * is ignored like Linux clamps to rmem_max.  Sent before the next bind/listen/connect/send/recv, i.e. before the handshake or the data it limits.
 */
static void host_sync_buffers(struct socket *sock)
{
	struct sock *sk = sock->sk;
	struct lkl_host_sock *socket = host_sk(sock);
	int value;

	if ((sk->sk_userlocks & SOCK_SNDBUF_LOCK) && READ_ONCE(socket->sndbuf_synced) != (value = READ_ONCE(sk->sk_sndbuf))) {
		struct lkl_host_socket_request request = { .handle = socket->handle, .level = SOL_SOCKET, .option_name = SO_SNDBUF, .option = &value, .option_length = sizeof(value) };

		(void)host_call_park(LKL_HOST_SOCKET_SETSOCKOPT, &request);
		WRITE_ONCE(socket->sndbuf_synced, value);
	}
	if ((sk->sk_userlocks & SOCK_RCVBUF_LOCK) && READ_ONCE(socket->rcvbuf_synced) != (value = READ_ONCE(sk->sk_rcvbuf))) {
		struct lkl_host_socket_request request = { .handle = socket->handle, .level = SOL_SOCKET, .option_name = SO_RCVBUF, .option = &value, .option_length = sizeof(value) };

		(void)host_call_park(LKL_HOST_SOCKET_SETSOCKOPT, &request);
		WRITE_ONCE(socket->rcvbuf_synced, value);
	}
}

static void host_sync_reuse(struct socket *sock)
{
	struct lkl_host_sock *socket = host_sk(sock);
	unsigned int want, diff;

	host_sync_buffers(sock);
	want = host_options_wanted(sock->sk);
	diff = want ^ READ_ONCE(socket->reuse_synced);

	if (likely(!diff))
		return;
	for (int i = 0; i < ARRAY_SIZE(host_sync_table); i++) {
		int value = !!(want & (1U << host_sync_table[i].bit));
		struct lkl_host_socket_request request = {
			.handle = socket->handle,
			.level = SOL_SOCKET,
			.option_name = host_sync_table[i].option,
			.option = &value,
			.option_length = sizeof(value),
		};

		if (!(diff & (1U << host_sync_table[i].bit)))
			continue;
		if (!host_call_park(LKL_HOST_SOCKET_SETSOCKOPT, &request))
			socket->reuse_synced ^= 1U << host_sync_table[i].bit;
	}
}

static int host_bind_conflict(struct socket *sock, const struct sockaddr *address, int length)
{
	struct sock *self = sock->sk;
	struct lkl_host_snapshot snapshot;
	unsigned int index;
	int port = 0, result = 0;

	if (length < (int)sizeof(address->sa_family))
		return 0;
	if (address->sa_family == AF_INET && length >= (int)sizeof(struct sockaddr_in))
		port = ntohs(((const struct sockaddr_in *)address)->sin_port);
#if IS_ENABLED(CONFIG_IPV6)
	else if (address->sa_family == AF_INET6 && length >= (int)sizeof(struct sockaddr_in6))
		port = ntohs(((const struct sockaddr_in6 *)address)->sin6_port);
#endif
	if (!port)
		return 0;				/* an ephemeral port is the host's to pick */
	/* Check guest privilege before asking the host to bind the port. */
	if (inet_port_requires_bind_service(sock_net(self), port) && !ns_capable(sock_net(self)->user_ns, CAP_NET_BIND_SERVICE))
		return -EACCES;
	host_snapshot_collect(sock_net(self), self->sk_type, &snapshot, false);
	for (index = 0; index < snapshot.count; index++) {
		struct sock *other = &snapshot.sock[index]->inet.sk;

		if (other == self || other->sk_num != port || !host_bind_overlap(self, other, address))
			continue;
		if (self->sk_reuseport && other->sk_reuseport && uid_eq(sock_i_uid(self), sock_i_uid(other)))
			continue;
		if (self->sk_reuse && other->sk_reuse && (self->sk_type != SOCK_STREAM || READ_ONCE(other->sk_state) != TCP_LISTEN))
			continue;
		result = -EADDRINUSE;
		break;
	}
	lkl_host_snapshot_put(&snapshot);
	return result;
}

/*
 * Linux validates the address argument of bind/connect/sendto before the protocol does anything (inet_bind, inet6_bind, tcp_v4_connect, ip4_datagram_connect,
 * udp_sendmsg ...); the host would translate the bytes and answer in its own errnos (a short address was EAFNOSUPPORT, a non-local one just worked).  The guest's own
 * FIB knows which addresses are local, so the non-local bind check is Linux's (inet_addr_valid_or_nonlocal / ipv6_chk_addr).
 */
static int host_check_bind_address(struct socket *sock, const struct sockaddr *address, int length)
{
	struct sock *sk = sock->sk;
	struct net *net = sock_net(sk);

	if (length < (int)sizeof(address->sa_family))
		return -EINVAL;
	if (sk->sk_family == AF_INET) {
		const struct sockaddr_in *sin = (const void *)address;

		if (length < (int)sizeof(*sin))
			return -EINVAL;
		if (sin->sin_family != AF_INET && (sin->sin_family != AF_UNSPEC || sin->sin_addr.s_addr != htonl(INADDR_ANY)))
			return -EAFNOSUPPORT;
		if (!inet_addr_valid_or_nonlocal(net, &host_sk(sock)->inet, sin->sin_addr.s_addr,
		    inet_addr_type_table(net, sin->sin_addr.s_addr, RT_TABLE_LOCAL)))
			return -EADDRNOTAVAIL;
		return 0;
	}
#if IS_ENABLED(CONFIG_IPV6)
	if (sk->sk_family == AF_INET6) {
		const struct sockaddr_in6 *sin6 = (const void *)address;
		int type;

		if (length < SIN6_LEN_RFC2133)
			return -EINVAL;
		if (sin6->sin6_family != AF_INET6)
			return -EAFNOSUPPORT;
		type = ipv6_addr_type(&sin6->sin6_addr);
		if ((type & IPV6_ADDR_MULTICAST) && sk->sk_type == SOCK_STREAM)
			return -EINVAL;
		if (type == IPV6_ADDR_MAPPED) {
			if (sk->sk_ipv6only)
				return -EINVAL;
			if (!inet_addr_valid_or_nonlocal(net, &host_sk(sock)->inet, sin6->sin6_addr.s6_addr32[3],
			    inet_addr_type_table(net, sin6->sin6_addr.s6_addr32[3], RT_TABLE_LOCAL)))
				return -EADDRNOTAVAIL;
		} else if (type != IPV6_ADDR_ANY && !(type & (IPV6_ADDR_MULTICAST | IPV6_ADDR_LINKLOCAL)) &&
			   !ipv6_can_nonlocal_bind(net, &host_sk(sock)->inet) && !ipv6_chk_addr(net, &sin6->sin6_addr, NULL, 0)) {
			return -EADDRNOTAVAIL;
		}
	}
#endif
	return 0;
}

/* connect(): AF_UNSPEC is a disconnect and goes through; a connected stream socket is EISCONN before any address check (__inet_stream_connect). */
static int host_check_connect_address(struct socket *sock, const struct sockaddr *address, int length)
{
	struct sock *sk = sock->sk;

	if (length < (int)sizeof(address->sa_family))
		return -EINVAL;
	if (address->sa_family == AF_UNSPEC || (sock->type == SOCK_STREAM && sock->state != SS_UNCONNECTED))
		return 0;
	if (sk->sk_family == AF_INET) {
		if (length < (int)sizeof(struct sockaddr_in))
			return -EINVAL;
		return address->sa_family == AF_INET ? 0 : -EAFNOSUPPORT;
	}
#if IS_ENABLED(CONFIG_IPV6)
	if (sk->sk_family == AF_INET6) {
		if (address->sa_family == AF_INET && sock->type == SOCK_DGRAM)		/* ip6_datagram_connect: a v4-mapped destination */
			return length < (int)sizeof(struct sockaddr_in) ? -EINVAL : 0;
		if (length < SIN6_LEN_RFC2133)
			return -EINVAL;
		return address->sa_family == AF_INET6 ? 0 : -EAFNOSUPPORT;
	}
#endif
	return 0;
}

/* sendto()/sendmsg() destination of a datagram socket (udp_sendmsg / udpv6_sendmsg). */
static int host_check_dgram_address(struct socket *sock, const struct sockaddr *address, int length)
{
	if (length < (int)sizeof(address->sa_family))
		return -EINVAL;
	if (sock->sk->sk_family == AF_INET) {
		if (length < (int)sizeof(struct sockaddr_in))
			return -EINVAL;
		return address->sa_family == AF_INET || address->sa_family == AF_UNSPEC ? 0 : -EAFNOSUPPORT;
	}
#if IS_ENABLED(CONFIG_IPV6)
	if (sock->sk->sk_family == AF_INET6) {
		if (address->sa_family == AF_INET6)
			return length < SIN6_LEN_RFC2133 ? -EINVAL : 0;
		return address->sa_family == AF_INET || address->sa_family == AF_UNSPEC ? 0 : -EAFNOSUPPORT;
	}
#endif
	return 0;
}

static int host_getname_impl(struct socket *sock, struct sockaddr *address, int peer);

static bool host_dhcp_port(struct socket *sock, const struct sockaddr *addr, int len)
{
	__be16 port;

	if (sock->type != SOCK_DGRAM ||
	    (host_sk(sock)->protocol && host_sk(sock)->protocol != IPPROTO_UDP))
		return false;
	if (host_sk(sock)->family == AF_INET && len >= (int)sizeof(struct sockaddr_in) &&
	    (addr->sa_family == AF_INET || addr->sa_family == AF_UNSPEC))
		port = ((const struct sockaddr_in *)addr)->sin_port;
	else if (host_sk(sock)->family == AF_INET6 && len >= SIN6_LEN_RFC2133 &&
		 addr->sa_family == AF_INET6)
		port = ((const struct sockaddr_in6 *)addr)->sin6_port;
	else
		return false;
	return port == htons(67) || port == htons(68) ||
	       port == htons(546) || port == htons(547);
}

static int host_dhcp_copy_options(struct lkl_host_sock *host, struct socket *local)
{
	struct sock *old = &host->inet.sk, *sk = local->sk;
	struct sk_filter *filter;
	bool charged = true;
	int on = 1, err;
	static const int flags[] = { SOCK_BROADCAST, SOCK_LOCALROUTE, SOCK_FILTER_LOCKED };

	lock_sock(old);
	sk->sk_uid = old->sk_uid;
	sk->sk_bound_dev_if = old->sk_bound_dev_if;
	sk->sk_reuse = old->sk_reuse;
	sk->sk_reuseport = old->sk_reuseport;
	sk->sk_mark = old->sk_mark;
	sk->sk_priority = old->sk_priority;
	sk->sk_rcvbuf = old->sk_rcvbuf;
	sk->sk_sndbuf = old->sk_sndbuf;
	sk->sk_userlocks = old->sk_userlocks;
	sk->sk_rcvtimeo = old->sk_rcvtimeo;
	sk->sk_sndtimeo = old->sk_sndtimeo;
	sk->sk_ipv6only = old->sk_ipv6only;
	for (int i = 0; i < ARRAY_SIZE(flags); i++)
		if (sock_flag(old, flags[i]))
			sock_set_flag(sk, flags[i]);
	filter = rcu_dereference_protected(old->sk_filter, lockdep_sock_is_held(old));
	if (filter) {
		charged = sk_filter_charge(sk, filter);
		if (charged)
			RCU_INIT_POINTER(sk->sk_filter, filter);
	}
	release_sock(old);
	if (!charged)
		return -ENOMEM;

	/* DHCP clients configure these options before switching to UDP. */
	if (host->family == AF_INET) {
		if (host->ip_tos) {
			err = ip_setsockopt(sk, IPPROTO_IP, IP_TOS, KERNEL_SOCKPTR(&host->ip_tos), sizeof(int));
			if (err)
				return err;
		}
		if (host->recv_pktinfo)
			return ip_setsockopt(sk, IPPROTO_IP, IP_PKTINFO, KERNEL_SOCKPTR(&on), sizeof(on));
	}
#if IS_ENABLED(CONFIG_IPV6)
	if (host->family == AF_INET6 && host->recv_pktinfo)
		return ipv6_setsockopt(sk, IPPROTO_IPV6, IPV6_RECVPKTINFO,
				       KERNEL_SOCKPTR(&on), sizeof(on));
#endif
	return 0;
}

static int host_dhcp_bind(struct socket *sock, struct sockaddr *addr, int len)
{
	struct lkl_host_sock *host = host_sk(sock);
	struct lkl_host_socket_request close = { .handle = host->handle };
	struct sockaddr_storage name;
	struct socket *local;
	int err;

	/* Keep the outer waitqueue for epoll registrations made before bind. */
	mutex_lock(&host->cork_lock);
	local = host_dhcp(sock);
	if (local) {
		err = local->ops->bind(local, addr, len);
		goto out;
	}
	err = host_getname_impl(sock, (struct sockaddr *)&name, 0);
	if (err < 0)
		goto out;
	/* sin_port and sin6_port occupy the same position. */
	if (((struct sockaddr_in *)&name)->sin_port) {
		err = -EINVAL;
		goto out;
	}
	err = sock_create_kern(sock_net(sock->sk), host->family, SOCK_DGRAM,
			       IPPROTO_UDP, &local);
	if (err)
		goto out;
	err = host_dhcp_copy_options(host, local);
	if (!err)
		err = local->ops->bind(local, addr, len);
	if (err) {
		sock_release(local);
		goto out;
	}
	rcu_assign_pointer(local->sk->sk_wq, &sock->wq);
	host_unpublish(host);
	smp_store_release(&host->dhcp, local);
	wake_up_interruptible_all(&sock->wq.wait);
	(void)host_call_park(LKL_HOST_SOCKET_CLOSE, &close);
out:
	mutex_unlock(&host->cork_lock);
	return err;
}

static int host_bind_impl(struct socket *sock, struct sockaddr *address, int length)
{
	struct lkl_host_socket_request request = {
		.handle = host_sk(sock)->handle,
		.address = address,
		.address_length = length,
	};
	struct socket *local = host_dhcp(sock);
	int result;

	if (local)
		return local->ops->bind(local, address, length);
	if (host_dhcp_port(sock, address, length))
		return host_dhcp_bind(sock, address, length);
	result = host_check_bind_address(sock, address, length);

	if (result)
		return result;
	result = host_bind_conflict(sock, address, length);

	if (result)
		return result;
	host_sync_reuse(sock);
	result = host_call_park(LKL_HOST_SOCKET_BIND, &request);

	if (!result)
		host_names_stale(host_sk(sock));
	return result;
}

/*
 * The guest's own routing table decides whether IPv6 can be used.  The bridge hands every AF_INET6 destination to the HOST's stack, which knows nothing of
 * the guest's configuration: the guest here has no IPv6 address or route (netplan link-local: [], disable_ipv6), but the host may have a default route that
 * leads nowhere (qemu user networking advertises one), so a connect to a global IPv6 address sat in SYN retransmission for minutes and every client that does
 * not race address families (python, apt, git, java...) stalled on the AAAA record before trying IPv4.  Linux answers -ENETUNREACH at once when it has no
 * route: do the same lookup in the guest FIB and fail the same way.  IPv4-mapped destinations are IPv4 and loopback keeps going to the host's loopback.
 */
static int host_ipv6_route_error(struct socket *sock, const struct sockaddr *address, int length)
{
#if IS_ENABLED(CONFIG_IPV6)
	const struct sockaddr_in6 *destination = (const void *)address;
	struct flowi6 flow = {};
	struct dst_entry *dst;
	int error;

	if (!address || sock->sk->sk_family != AF_INET6 || length < (int)sizeof(*destination) ||
	    destination->sin6_family != AF_INET6)
		return 0;
	if (ipv6_addr_any(&destination->sin6_addr) || ipv6_addr_loopback(&destination->sin6_addr) ||
	    ipv6_addr_v4mapped(&destination->sin6_addr))
		return 0;
	flow.daddr = destination->sin6_addr;
	if (ipv6_addr_type(&flow.daddr) & IPV6_ADDR_LINKLOCAL)
		flow.flowi6_oif = destination->sin6_scope_id;
	dst = ip6_route_output(sock_net(sock->sk), sock->sk, &flow);
	error = dst->error;
	dst_release(dst);
	return error;
#else
	return 0;
#endif
}

static int host_connect_impl(struct socket *sock, struct sockaddr *address,
	int length, int flags)
{
	struct lkl_host_socket_request request = {
		.handle = host_sk(sock)->handle,
		.address = address,
		.address_length = length,
	};
	struct socket *local = host_dhcp(sock);
	int result;

	if (local)
		return local->ops->connect(local, address, length, flags);
	result = host_check_connect_address(sock, address, length);

	if (result)
		return result;
	result = host_ipv6_route_error(sock, address, length);

	if (result)
		return result;
	host_sync_reuse(sock);
	/* Both directions armed before the attempt: a waiter already registered (an edge-triggered one added before connect) hears the outcome. */
	(void)host_arm(host_slot(host_sk(sock)->handle), LKL_HOST_SOCKET_READABLE);
	(void)host_arm(host_slot(host_sk(sock)->handle), LKL_HOST_SOCKET_WRITABLE);
	smp_mb();
	result = host_call_park(LKL_HOST_SOCKET_CONNECT, &request);
	/*
	 * A non-blocking TCP connect() never returns 0 on Linux (tcp_v4_connect only sends the SYN; the handshake completes in softirq, the caller sees -EINPROGRESS and
	 * POLLOUT), even on loopback.  The host often finishes the handshake inside the call and says 0 (2-27 % of loopback connects): Wine's wineserver takes 0 for "connected, no
	 * FD_CONNECT will follow" and Chromium's TCPSocketWin then waits for FD_CONNECT forever (the Steam websocket stall).  Report -EINPROGRESS; host_poll promotes the
	 * mirror to ESTABLISHED on the first POLLOUT, and recv/send before any poll do it too (host_connect_done).  A datagram connect() is 0 on Linux and stays so.
	 */
	if (!result && sock->type == SOCK_STREAM && (flags & O_NONBLOCK))
		result = -EINPROGRESS;

	if (result == -EINPROGRESS && !(flags & O_NONBLOCK)) {
		int error = 0, ready;

		request.option = &error;
		request.option_length = sizeof(error);
		long timeo = sock_sndtimeo(sock->sk, false);

		ready = host_wait(sock, LKL_HOST_SOCKET_WRITABLE, &timeo);
		if (ready == -EAGAIN)
			ready = -EINPROGRESS;		/* inet_stream_connect(): the SO_SNDTIMEO budget ran out, the connection attempt goes on */
		result = ready < 0 ? ready : 0;
		if (!result) {
			result = host_call_park(LKL_HOST_SOCKET_GET_ERROR, &request);
			if (!result)
				result = error ? -error :
					(ready & (LKL_HOST_SOCKET_ERROR |
					LKL_HOST_SOCKET_HANGUP)) ? -ECONNRESET : 0;
		}
	}
	if (!result && address->sa_family == AF_UNSPEC && sock->type == SOCK_DGRAM) {
		sock->state = SS_UNCONNECTED;				/* inet_dgram_connect(AF_UNSPEC): the association is dissolved */
		host_names_stale(host_sk(sock));
		return 0;
	}
	if (!result)
		sock->state = SS_CONNECTED;
	else if (result == -EINPROGRESS)
		sock->state = SS_CONNECTING;
	if (!result || result == -EINPROGRESS) {
		host_names_stale(host_sk(sock));
		WRITE_ONCE(sock->sk->sk_state, result ? TCP_SYN_SENT : TCP_ESTABLISHED);
		host_state_update(host_sk(sock));		/* an EOF / shutdown seen by another thread before this write is folded in now */
	}
	return result;
}

static int host_listen_impl(struct socket *sock, int backlog)
{
	struct lkl_host_socket_request request = {
		.handle = host_sk(sock)->handle,
		.backlog = backlog,
	};
	int result;

	host_sync_reuse(sock);
	result = host_call_park(LKL_HOST_SOCKET_LISTEN, &request);
	if (!result) {
		WRITE_ONCE(sock->sk->sk_max_ack_backlog, backlog);
		WRITE_ONCE(sock->sk->sk_state, TCP_LISTEN);
		host_names_stale(host_sk(sock));		/* an unbound listen() picked a port */
	}
	return result;
}

static int host_accept_impl(struct socket *sock, struct socket *newsock,
	struct proto_accept_arg *argument)
{
	struct lkl_host_socket_request request = {
		.handle = host_sk(sock)->handle,
	};
	int result;

	if (sock->type != SOCK_STREAM)			/* inet_dgram_ops.accept = sock_no_accept */
		return -EOPNOTSUPP;
	long timeo = sock_rcvtimeo(sock->sk, argument->flags & O_NONBLOCK);

	for (unsigned int rounds = 0;;) {
		u32 gen = host_ready_generation(sock, LKL_HOST_SOCKET_READABLE);

		result = host_call_park(LKL_HOST_SOCKET_ACCEPT, &request);
		/* ACCEPT hands out the connection the listener's POLL pre-accepted, without an upcall: the cached readiness is stale from here (an EAGAIN arms the direction for epoll). */
		host_ready_used(sock, LKL_HOST_SOCKET_READABLE, gen, result, 0, true);
		if (result != -EAGAIN || (argument->flags & O_NONBLOCK))
			break;
		result = host_wait(sock, LKL_HOST_SOCKET_READABLE, &timeo);
		if (result < 0)
			break;
		if (result & (LKL_HOST_SOCKET_HANGUP | LKL_HOST_SOCKET_ERROR)) {
			result = result & LKL_HOST_SOCKET_HANGUP ?
				-EINVAL : -ECONNABORTED;
			break;
		}
		result = host_retry_pause(&rounds);
		if (result)
			break;
	}
	if (result)
		return result;
	result = host_attach(sock_net(sock->sk), newsock, host_sk(sock)->family,
		host_sk(sock)->protocol, request.result_handle, 0);
	if (result) {
		request.handle = request.result_handle;
		(void)host_call_park(LKL_HOST_SOCKET_CLOSE, &request);
		return result;
	}
	newsock->ops = sock->ops;
	newsock->state = SS_CONNECTED;
	/* sk_clone_lock(): an accepted socket carries its listener's SO_REUSEADDR / SO_REUSEPORT (the host's accepted socket inherited them in host_sync_reuse); the bind-conflict
	 * rules of a LATER listener on the same port depend on it (systemctl restart ssh.socket while a connection is open). */
	newsock->sk->sk_reuse = sock->sk->sk_reuse;
	newsock->sk->sk_reuseport = sock->sk->sk_reuseport;
	for (int flag = 0; flag < 4; flag++) {
		static const enum sock_flags inherited[4] = { SOCK_URGINLINE, SOCK_KEEPOPEN, SOCK_BROADCAST, SOCK_LOCALROUTE };

		if (sock_flag(sock->sk, inherited[flag]))
			sock_set_flag(newsock->sk, inherited[flag]);
	}
	host_sk(newsock)->reuse_synced = host_sk(sock)->reuse_synced;
	host_sk(newsock)->sndbuf_synced = host_sk(sock)->sndbuf_synced;		/* the accepted host socket inherited the listener's buffers */
	host_sk(newsock)->rcvbuf_synced = host_sk(sock)->rcvbuf_synced;
	host_sk(newsock)->recv_pktinfo = READ_ONCE(host_sk(sock)->recv_pktinfo);
	WRITE_ONCE(newsock->sk->sk_state, TCP_ESTABLISHED);
	host_state_update(host_sk(newsock));
	host_names_stale(host_sk(newsock));
	return 0;
}

static int host_getname_impl(struct socket *sock, struct sockaddr *address, int peer)
{
	struct lkl_host_socket_request request = {
		.handle = host_sk(sock)->handle,
		.address = address,
		.address_length = sizeof(struct sockaddr_storage),
	};
	struct socket *local = host_dhcp(sock);
	int result;

	if (local)
		return local->ops->getname(local, address, peer);
	result = host_call_park(peer ? LKL_HOST_SOCKET_GETPEERNAME :
			   LKL_HOST_SOCKET_GETSOCKNAME, &request);
	return result ? result : request.address_length;
}

static __poll_t host_poll_impl(struct file *file, struct socket *sock,
	poll_table *wait)
{
	struct socket *local;
	u32 rcv_gen, snd_gen;
	int result;

	sock_poll_wait(file, sock, wait);
	local = host_dhcp(sock);
	if (local)
		return local->ops->poll(file, local, NULL);
	/* EPOLLPRI (0x002, TCP urgent data) is not a member of enum lkl_host_socket_event: the numbers are epoll's, the core answers it for stream sockets */
	result = host_ready(sock, LKL_HOST_SOCKET_READABLE |
		LKL_HOST_SOCKET_WRITABLE | LKL_HOST_SOCKET_ERROR |
		LKL_HOST_SOCKET_HANGUP | (sock->type == SOCK_STREAM ? EPOLLPRI : 0), &rcv_gen, &snd_gen);
	if (result >= 0 && (result & LKL_HOST_SOCKET_ERROR) &&
	    sock->state == SS_CONNECTING && !READ_ONCE(sock->sk->sk_err)) {
		/*
		 * A non-blocking connect() failed on the host.  SOL_SOCKET options never reach this
		 * driver (getsockopt(SO_ERROR) reads sk_err), so a poller (python's settimeout()
		 * connect, curl, java) saw "connected" with SO_ERROR 0.  Fetch the host's error once
		 * (it is consumed there) and park it in sk_err for SO_ERROR, like tcp_reset() does.
		 */
		struct lkl_host_socket_request request = {
			.handle = host_sk(sock)->handle,
		};
		int error = 0;

		request.option = &error;
		request.option_length = sizeof(error);
		if (!host_call_park(LKL_HOST_SOCKET_GET_ERROR, &request) && error) {
			WRITE_ONCE(sock->sk->sk_err, error);
			sock->state = SS_UNCONNECTED;
		}
	}
	if (result >= 0 && (result & LKL_HOST_SOCKET_ERROR) && sock->state != SS_CONNECTING)
		host_note_reset(host_sk(sock));		/* a host-reported socket error on a connected stream is a reset */
	if (result >= 0 && READ_ONCE(sock->sk->sk_err))
		result |= LKL_HOST_SOCKET_ERROR;
	if (result >= 0 && READ_ONCE(sock->sk->sk_state) == TCP_SYN_SENT) {
		/* A non-blocking connect() finished (or failed): the mirror follows what the poller now sees. */
		if (result & LKL_HOST_SOCKET_ERROR) {
			WRITE_ONCE(sock->sk->sk_state, TCP_CLOSE);
		} else if (result & LKL_HOST_SOCKET_WRITABLE) {
			if (cmpxchg(&sock->sk->sk_state, TCP_SYN_SENT, TCP_ESTABLISHED) == TCP_SYN_SENT)
				host_state_update(host_sk(sock));	/* the FIN may already be in: fold it into the new state */
			if (sock->state == SS_CONNECTING)	/* otherwise a later RST's error is mistaken for a failed connect() above */
				sock->state = SS_CONNECTED;
			host_names_stale(host_sk(sock));
		}
	}
	if (result >= 0) {
		unsigned int shutdown = READ_ONCE(sock->sk->sk_shutdown);

		/* tcp_poll()/datagram_poll(): the mask follows sk_shutdown, which only this side knows after shutdown(2) */
		if (shutdown == SHUTDOWN_MASK)
			result |= EPOLLHUP;
		if (shutdown & RCV_SHUTDOWN)
			result |= EPOLLIN | EPOLLRDNORM | EPOLLRDHUP;
	}
	return result < 0 ? EPOLLERR : (__poll_t)result;
}

static int host_shutdown_impl(struct socket *sock, int how)
{
	struct lkl_host_socket_request request = {
		.handle = host_sk(sock)->handle,
		.how = how,
	};
	struct lkl_host_sock *socket = host_sk(sock);
	struct socket *local = host_dhcp(sock);
	int result;

	bool deferred = false;
	if (local)
		return local->ops->shutdown(local, how);

	if (how != SHUT_RD && sock->type == SOCK_STREAM && READ_ONCE(socket->cork_len)) {
		mutex_lock(&socket->cork_lock);			/* the FIN follows the data that was held back */
		(void)host_cork_flush(sock);
		if (socket->cork_len) {				/* the host buffer is full: the work item sends the rest, then the shutdown */
			socket->cork_shutdown = how + 1;
			mod_delayed_work(system_wq, &socket->cork_work, 1);
			deferred = true;
		}
		mutex_unlock(&socket->cork_lock);
	}
	result = deferred ? 0 : host_call_park(LKL_HOST_SOCKET_SHUTDOWN, &request);
	if (!result && how >= SHUT_RD && how <= SHUT_RDWR) {
		WRITE_ONCE(sock->sk->sk_shutdown, sock->sk->sk_shutdown | (how + 1));
		host_state_update(socket);
		wake_up_interruptible_all(sk_sleep(sock->sk));	/* pollers registered before the shutdown (epoll) must re-evaluate */
	}
	return result;
}

static bool host_is_cork_option(struct socket *sock, int level, int option)
{
	return (level == IPPROTO_TCP && option == TCP_CORK && sock->type == SOCK_STREAM) ||
	       (level == IPPROTO_UDP && option == UDP_CORK && sock->type == SOCK_DGRAM);
}

/* TCP_CORK / UDP_CORK are guest-side (see host_cork_flush): uncorking sends what was held (tcp_setsockopt/udp_lib_setsockopt ignore the push's result). */
static int host_set_cork(struct socket *sock, sockptr_t value, unsigned int length)
{
	struct lkl_host_sock *socket = host_sk(sock);
	int val;

	if (length < sizeof(val))
		return -EINVAL;
	if (copy_from_sockptr(&val, value, sizeof(val)))
		return -EFAULT;
	mutex_lock(&socket->cork_lock);
	WRITE_ONCE(socket->cork_on, !!val);
	if (!val)
		host_cork_flush_async(sock);
	mutex_unlock(&socket->cork_lock);
	return 0;
}

static int host_setsockopt(struct socket *sock, int level, int option,
	sockptr_t value, unsigned int length)
{
	struct lkl_host_socket_request request = {
		.handle = host_sk(sock)->handle,
		.level = level,
		.option_name = option,
		.option_length = length,
	};
	void *buffer;
	int val, result;
	struct socket *local = host_dhcp(sock);

	if (local) {
		if (level == SOL_SOCKET)
			return sock_setsockopt(local, level, option, value, length);
		return local->ops->setsockopt(local, level, option, value, length);
	}

	if (level == SOL_SOCKET) {
		/*
		 * SOCK_CUSTOM_SOCKOPT (host_attach) routes SOL_SOCKET here instead of straight to sock_setsockopt(): apply it to the guest sock as always, then tell the host AT ONCE
		 * (SO_OOBINLINE must reach the host before the urgent byte arrives, a lazily synced option would be too late).
		 */
		result = sock_setsockopt(sock, level, option, value, length);
		if (!result)
			host_sync_reuse(sock);
		return result;
	}
	if (host_is_cork_option(sock, level, option))
		return host_set_cork(sock, value, length);
	if (level == IPPROTO_TCP && option == TCP_USER_TIMEOUT) {
		if (length < sizeof(val))
			return -EINVAL;
		if (copy_from_sockptr(&val, value, sizeof(val)))
			return -EFAULT;
		request.option = &val;
		request.option_length = sizeof(val);
		return host_call_park(LKL_HOST_SOCKET_SETSOCKOPT, &request);
	}
	if ((level == IPPROTO_IP && option == IP_UNICAST_IF) ||
	    (level == IPPROTO_IPV6 && option == IPV6_UNICAST_IF)) {
		struct net_device *dev;
		int index;
		if (length != sizeof(val))
			return -EINVAL;
		if (copy_from_sockptr(&val, value, sizeof(val)))
			return -EFAULT;
		index = ntohl(val);
		if (index) {
			dev = dev_get_by_index(sock_net(sock->sk), index);
			if (!dev)
				return -EADDRNOTAVAIL;
			dev_put(dev);
		}
		host_sk(sock)->unicast_ifindex = index;
		return 0;
	}

	if (length > HOST_OPTION_BYTES)
		return -EINVAL;
	buffer = length ? kmalloc(length, GFP_KERNEL) : NULL;
	if (length && !buffer)
		return -ENOMEM;
	if (length && copy_from_sockptr(buffer, value, length)) {
		kfree(buffer);
		return -EFAULT;
	}
	request.option = buffer;
	result = host_call_park(LKL_HOST_SOCKET_SETSOCKOPT, &request);
	if (!result && length >= sizeof(val)) {
		memcpy(&val, buffer, sizeof(val));
		if (level == IPPROTO_IP && option == IP_TOS && sock->type == SOCK_DGRAM)
			host_sk(sock)->ip_tos = val;
		if ((level == IPPROTO_IP && option == IP_PKTINFO) ||
		    (level == IPPROTO_IPV6 && option == IPV6_RECVPKTINFO))
			host_sk(sock)->recv_pktinfo = !!val;
		if ((level == IPPROTO_IP && option == IP_RECVTTL) ||
		    (level == IPPROTO_IPV6 && option == IPV6_RECVHOPLIMIT))
			host_sk(sock)->recv_hoplimit = !!val;
		/* the generic IPV6_V6ONLY never reaches a sock of ours: mirror it for the bind-conflict rules (systemd's ssh.socket binds 0.0.0.0:22 then [::]:22 with BindIPv6Only=ipv6-only) */
		if (level == IPPROTO_IPV6 && option == IPV6_V6ONLY)
			sock->sk->sk_ipv6only = !!val;
		if (level == IPPROTO_IP && option == IP_RECVTOS)
			host_sk(sock)->recv_tos = !!val;
		if (level == IPPROTO_IPV6 && option == IPV6_RECVTCLASS)
			host_sk(sock)->recv_tclass = !!val;
		if ((level == IPPROTO_IP && option == IP_RECVORIGDSTADDR) ||
		    (level == IPPROTO_IPV6 && option == IPV6_RECVORIGDSTADDR))
			host_sk(sock)->recv_origdst = !!val;
	}
	kfree(buffer);
	return result;
}

/*
 * Linux TCP exposes its receive metadata as a cmsg buffer through these
 * legacy getters; systemd-resolved asks on every accepted DNS stream.
 * Translate the local endpoint and guest interface when requested.
 * Native TCP does not expose the received TTL or traffic class.
 */
static int host_stream_pktoptions(struct socket *sock, int level,
				  char __user *value, int __user *user_length)
{
	struct msghdr msg = {
		.msg_control_is_user = true,
		.msg_control_user = value,
		.msg_flags = in_compat_syscall() ? MSG_CMSG_COMPAT : 0,
	};
	struct sockaddr_storage local;
	struct net *net = sock_net(sock->sk);
	int len, result;

	if (sock->type != SOCK_STREAM)
		return -ENOPROTOOPT;
	if (get_user(len, user_length))
		return -EFAULT;
	if (len < 0)
		return -EINVAL;
	msg.msg_controllen = len;
	if (len && READ_ONCE(host_sk(sock)->recv_pktinfo)) {
		struct net_device *dev;

		result = host_getname_impl(sock, (struct sockaddr *)&local, 0);
		if (result < 0)
			return result;
		if (level == IPPROTO_IP && local.ss_family == AF_INET) {
			const struct sockaddr_in *addr = (const void *)&local;
			struct in_pktinfo info = {
				.ipi_spec_dst = addr->sin_addr,
				.ipi_addr = addr->sin_addr,
			};

			if (ipv4_is_loopback(addr->sin_addr.s_addr))
				info.ipi_ifindex = net->loopback_dev->ifindex;
			else {
				dev = ip_dev_find(net, addr->sin_addr.s_addr);
				if (dev) {
					info.ipi_ifindex = dev->ifindex;
					dev_put(dev);
				}
			}
			result = put_cmsg(&msg, IPPROTO_IP, IP_PKTINFO, sizeof(info), &info);
			if (result)
				return result;
#if IS_ENABLED(CONFIG_IPV6)
		} else if (level == IPPROTO_IPV6 && local.ss_family == AF_INET6) {
			const struct sockaddr_in6 *addr = (const void *)&local;
			struct in6_pktinfo info = { .ipi6_addr = addr->sin6_addr };

			if (ipv6_addr_loopback(&addr->sin6_addr))
				info.ipi6_ifindex = net->loopback_dev->ifindex;
			else {
				dev = ipv6_dev_find(net, &addr->sin6_addr, NULL);
				if (dev) {
					info.ipi6_ifindex = dev->ifindex;
					dev_put(dev);
				}
			}
			result = put_cmsg(&msg, IPPROTO_IPV6, IPV6_PKTINFO, sizeof(info), &info);
			if (result)
				return result;
#endif
		}
	}
	return put_user(len - msg.msg_controllen, user_length);
}

static int host_getsockopt(struct socket *sock, int level, int option,
	char __user *value, int __user *user_length)
{
	struct lkl_host_socket_request request = {
		.handle = host_sk(sock)->handle,
		.level = level,
		.option_name = option,
	};
	int length, result;
	void *buffer;
	struct socket *local = host_dhcp(sock);

	if (local)
		return local->ops->getsockopt(local, level, option, value, user_length);

	/* Linux: an option level the protocol does not have is EOPNOTSUPP for getsockopt (ip_getsockopt / udp_lib_getsockopt: SOL_UDP on a TCP socket, SOL_TCP on a UDP one) */
	if ((level == IPPROTO_UDP && sock->type != SOCK_DGRAM) || (level == IPPROTO_TCP && sock->type != SOCK_STREAM))
		return -EOPNOTSUPP;
	if ((level == IPPROTO_IP && option == IP_PKTOPTIONS) ||
	    (level == IPPROTO_IPV6 && option == IPV6_2292PKTOPTIONS &&
	     host_sk(sock)->family == AF_INET6))
		return host_stream_pktoptions(sock, level, value, user_length);
	if (host_is_cork_option(sock, level, option)) {
		int on = READ_ONCE(host_sk(sock)->cork_on);

		if (get_user(length, user_length))
			return -EFAULT;
		if (length < 0)
			return -EINVAL;
		length = min_t(int, length, sizeof(on));
		if (copy_to_user(value, &on, length) || put_user(length, user_length))
			return -EFAULT;
		return 0;
	}
	if ((level == IPPROTO_IP && option == IP_UNICAST_IF) ||
	    (level == IPPROTO_IPV6 && option == IPV6_UNICAST_IF)) {
		int index = host_sk(sock)->unicast_ifindex;
		if (get_user(length, user_length))
			return -EFAULT;
		if (length < 0)
			return -EINVAL;
		length = min_t(int, length, sizeof(index));
		index = htonl(index);
		if (copy_to_user(value, &index, length) ||
		    put_user(length, user_length))
			return -EFAULT;
		return 0;
	}

	if (level == IPPROTO_TCP && option == TCP_INFO && sock->type == SOCK_STREAM) {
		/*
		 * The host's TCP state machine is FreeBSD's and its tcp_info is not Linux's, so answer from the mirror (host_socket.h): the state numbers are Linux's
		 * (sk_state) and everything the host owns reads as zero.  Wine's GetExtendedTcpTable derives each socket's MIB state from tcpi_state; native Linux fills
		 * the struct, a failing getsockopt made every listener look ESTABLISHED.  Copy-out semantics are tcp_get_info()'s: min(user length, sizeof).
		 */
		struct tcp_info info;

		if (get_user(length, user_length))
			return -EFAULT;
		if (length < 0)
			return -EINVAL;
		memset(&info, 0, sizeof(info));
		host_probe_fin(host_sk(sock));		/* the peer's FIN is state CLOSE_WAIT at once on Linux, read or not */
		host_state_heal(host_sk(sock));
		info.tcpi_state = READ_ONCE(sock->sk->sk_state);
		length = min_t(int, length, sizeof(info));
		if (copy_to_user(value, &info, length) || put_user(length, user_length))
			return -EFAULT;
		return 0;
	}
	if (level == IPPROTO_TCP && option == TCP_USER_TIMEOUT) {
		int value_ms;

		if (get_user(length, user_length))
			return -EFAULT;
		if (length < 0)
			return -EINVAL;
		request.option = &value_ms;
		request.option_length = min_t(int, length, sizeof(value_ms));
		result = host_call_park(LKL_HOST_SOCKET_GETSOCKOPT, &request);
		if (result)
			return result;
		return copy_to_user(value, &value_ms, request.option_length) ||
		       put_user(request.option_length, user_length) ? -EFAULT : 0;
	}

	if (get_user(length, user_length))
		return -EFAULT;
	if (length < 0 || length > HOST_OPTION_BYTES)
		return -EINVAL;
	buffer = length ? kzalloc(length, GFP_KERNEL) : NULL;
	if (length && !buffer)
		return -ENOMEM;
	request.option = buffer;
	request.option_length = length;
	result = host_call_park(LKL_HOST_SOCKET_GETSOCKOPT, &request);
	if (!result && ((request.option_length &&
		copy_to_user(value, buffer, request.option_length)) ||
		put_user(request.option_length, user_length)))
		result = -EFAULT;
	kfree(buffer);
	return result;
}

/*
 * A stream socket that never connected (or whose connect failed, or a listener): tcp_sendmsg_locked -> sk_stream_wait_connect gives sk_err, else EPIPE.  The host would
 * answer ENOTCONN or even 0.
 */
static int host_stream_send_state(struct socket *sock)
{
	int error;

	error = sock_error(sock->sk);			/* 0 or a negative errno */
	if (READ_ONCE(sock->sk->sk_shutdown) & SEND_SHUTDOWN)
		return error ?: -EPIPE;			/* our shutdown(SHUT_WR), also while the FIN still waits for held bytes */
	if (sock->state != SS_UNCONNECTED)
		return error;				/* tcp_sendmsg_locked(): a pending sk_err (a deferred cork flush that failed, a reset) fails the send first */
	return error ?: -EPIPE;
}

/*
 * Send-side ancillary data (sendmsg's msg_control): IPV6_HOPLIMIT / IPV6_TCLASS (RFC 3542) and IP_TTL / IP_TOS name the hop limit / traffic class of THIS datagram.  The host
 * has no per-send control message in our import set, so the value is applied as the socket option for the duration of the send and the previous value restored afterwards
 * (python's test_socket Recvmsg*RFC3542Ancillary*Test; two threads sending on one fd with different cmsgs at the same instant is the known imprecision).
 */
struct host_cmsg_undo {
	int level;
	int option;
	int old;
};

static const struct { int level, type, option; } host_cmsg_map[] = {
	{ IPPROTO_IPV6, IPV6_HOPLIMIT, IPV6_UNICAST_HOPS },
	{ IPPROTO_IPV6, IPV6_TCLASS, IPV6_TCLASS },
	{ IPPROTO_IP, IP_TTL, IP_TTL },
	{ IPPROTO_IP, IP_TOS, IP_TOS },
};

static int host_option_call(struct lkl_host_sock *socket, int operation, int level, int option, int *value)
{
	struct lkl_host_socket_request request = {
		.handle = socket->handle,
		.level = level,
		.option_name = option,
		.option = value,
		.option_length = sizeof(*value),
	};

	return host_call_park(operation, &request);
}

static int host_cmsg_apply(struct socket *sock, struct msghdr *message, struct host_cmsg_undo *undo)
{
	struct lkl_host_sock *socket = host_sk(sock);
	struct cmsghdr *cmsg;
	int count = 0;

	if (!message->msg_control || message->msg_controllen < sizeof(struct cmsghdr) || message->msg_control_is_user || sock->type != SOCK_DGRAM)
		return 0;
	for_each_cmsghdr(cmsg, message) {
		int index, value, old;

		if (!CMSG_OK(message, cmsg))
			break;
		for (index = 0; index < ARRAY_SIZE(host_cmsg_map); index++)
			if (cmsg->cmsg_level == host_cmsg_map[index].level && cmsg->cmsg_type == host_cmsg_map[index].type)
				break;
		if (index == ARRAY_SIZE(host_cmsg_map) || cmsg->cmsg_len < CMSG_LEN(sizeof(int)) || count == 4)
			continue;
		memcpy(&value, CMSG_DATA(cmsg), sizeof(value));
		old = 0;
		if (host_option_call(socket, LKL_HOST_SOCKET_GETSOCKOPT, host_cmsg_map[index].level, host_cmsg_map[index].option, &old))
			continue;					/* the host has no such option on this socket (an IPv6 one on an IPv4 socket) */
		if (host_option_call(socket, LKL_HOST_SOCKET_SETSOCKOPT, host_cmsg_map[index].level, host_cmsg_map[index].option, &value))
			continue;
		undo[count].level = host_cmsg_map[index].level;
		undo[count].option = host_cmsg_map[index].option;
		undo[count].old = old;
		count++;
	}
	return count;
}

static void host_cmsg_restore(struct socket *sock, struct host_cmsg_undo *undo, int count)
{
	while (count--)
		(void)host_option_call(host_sk(sock), LKL_HOST_SOCKET_SETSOCKOPT, undo[count].level, undo[count].option, &undo[count].old);
}

/* Hold `length` more bytes (cork_lock held).  A datagram's destination is that of the first held send (udp_sendmsg continues the pending one). */
static int host_cork_append(struct socket *sock, struct msghdr *message, size_t length)
{
	struct lkl_host_sock *socket = host_sk(sock);

	if (!socket->cork_buf) {
		socket->cork_buf = kvmalloc(HOST_IO_BYTES, GFP_KERNEL);
		if (!socket->cork_buf)
			return -ENOMEM;
	}
	if (!copy_from_iter_full(socket->cork_buf + socket->cork_len, length, &message->msg_iter))
		return -EFAULT;
	if (!socket->cork_len) {
		if (sock->type == SOCK_DGRAM && message->msg_name) {
			socket->cork_alen = min_t(int, message->msg_namelen, sizeof(socket->cork_addr));
			memcpy(&socket->cork_addr, message->msg_name, socket->cork_alen);
		} else {
			socket->cork_alen = 0;
		}
		if (sock->type == SOCK_STREAM)
			schedule_delayed_work(&socket->cork_work, HOST_CORK_DELAY);
	}
	socket->cork_len += length;
	return length;
}
/* The native uio consumes kernel addresses, not user addresses.  Extracting
 * pages pins writable user destinations (and resolves COW) before the CPU is
 * released to the native operation.  kvec/bvec pages need no extra reference:
 * their owner remains on this calling thread until the operation returns.
 */
#define HOST_NATIVE_IOV_MAX 1024u	/* FreeBSD UIO_MAXIOV, after guest iovecs expand into pages */
#define HOST_RECV_PIN_PREFIX (4U * PAGE_SIZE)	/* a stream recv pins this much first, the rest only if the prefix fills */
struct host_pinned_io {
	struct page **pages;
	struct lkl_host_iovec *iov;	/* one entry per pinned page, in iterator order, as pinned */
	struct lkl_host_iovec *work;	/* the list a host call gets (host_iov_rest), which the host advances in place */
	unsigned int npages, niov;
	size_t length;
	bool user;
};

/* Release every pinned page; `dirty` marks them all written. */
static void host_unpin_io(struct host_pinned_io *pin, bool dirty)
{
	if (pin->user && pin->npages)
		unpin_user_pages_dirty_lock(pin->pages, pin->npages, dirty);
	kvfree(pin->pages);
}

/* Release a recv's pages: only those the host wrote into (`written` bytes from the start of the pinned range) are dirtied, the rest are released clean.  Resets
 * the descriptor for the next chunk. */
static void host_unpin_written(struct host_pinned_io *pin, size_t written)
{
	unsigned int touched = 0;

	if (pin->user && pin->npages) {
		while (touched < pin->niov && written) {
			written -= min_t(size_t, written, pin->iov[touched].len);
			touched++;
		}
		if (touched)
			unpin_user_pages_dirty_lock(pin->pages, touched, true);
		if (touched < pin->npages)
			unpin_user_pages(pin->pages + touched, pin->npages - touched);
	}
	kvfree(pin->pages);
	memset(pin, 0, sizeof(*pin));
}

static bool host_pin_supported(const struct iov_iter *iter)
{
	return user_backed_iter(iter) || iov_iter_is_kvec(iter) ||
	       iov_iter_is_bvec(iter);
}

static ssize_t host_pin_io(struct iov_iter *iter, size_t maxlen,
			  unsigned int maxpages, struct host_pinned_io *pin, bool work)
{
	size_t advanced = 0;
	ssize_t got = 0;

	/* A stream may span more native segments than FreeBSD accepts. Return
	 * a pinned prefix; the guest advances its iterator by the bytes sent. */
	maxpages = min(maxpages, HOST_NATIVE_IOV_MAX);
	/* A three-byte iterator may span three distinct one-byte pages; byte
	 * length alone cannot bound its page count. */
	if (!maxpages)
		return -EFAULT;

	pin->pages = kvcalloc(maxpages, sizeof(*pin->pages) +
			     (work ? 2 : 1) * sizeof(*pin->iov), GFP_KERNEL);
	if (!pin->pages)
		return -ENOMEM;
	pin->iov = (struct lkl_host_iovec *)(pin->pages + maxpages);
	pin->work = work ? pin->iov + maxpages : NULL;
	pin->user = user_backed_iter(iter);
	while (advanced < maxlen && pin->npages < maxpages) {
		struct page **tail = pin->pages + pin->npages;
		size_t off, remain;
		unsigned int count, j;

		got = iov_iter_extract_pages(iter, &tail, maxlen - advanced,
					     maxpages - pin->npages, 0, &off);
		if (got <= 0)
			break;
		advanced += got;
		count = DIV_ROUND_UP(off + got, PAGE_SIZE);
		remain = got;
		for (j = 0; j < count; j++) {
			void *base = page_address(tail[j]);
			size_t bytes = min_t(size_t, remain, PAGE_SIZE - off);

			if (unlikely(!base)) {
				pin->npages += count;
				iov_iter_revert(iter, advanced);
				host_unpin_io(pin, false);
				pin->pages = NULL;
				return -EFAULT;
			}
			pin->iov[pin->niov].base = (char *)base + off;
			pin->iov[pin->niov++].len = bytes;
			remain -= bytes;
			off = 0;
		}
		pin->npages += count;
		pin->length += got;
	}
	iov_iter_revert(iter, advanced);
	if (pin->length) {
		if (work)
			memcpy(pin->work, pin->iov, pin->niov * sizeof(*pin->iov));
		return pin->length; /* first later fault: deliver the pinned prefix */
	}
	host_unpin_io(pin, false);
	pin->pages = NULL;
	return got < 0 ? got : -EFAULT;
}

/*
 * Give the host what is left of a pinned chunk after `done` bytes, in a list of its own.  The host's uio copy advances the list it is handed in place
 * (FreeBSD's uiomove moves iov_base / iov_len), so that list is rebuilt from pin->iov before every call and never read back: advancing it here as well
 * wrote a MSG_WAITALL receive at the wrong offsets and then past the end of the list.
 */
static void host_iov_rest(struct lkl_host_socket_request *request, const struct host_pinned_io *pin, size_t done)
{
	unsigned int i = 0, n = 0;

	request->length = pin->length - done;
	while (i < pin->niov && done >= pin->iov[i].len)
		done -= pin->iov[i++].len;
	for (; i < pin->niov; i++, n++) {
		pin->work[n].base = (char *)pin->iov[i].base + done;
		pin->work[n].len = pin->iov[i].len - done;
		done = 0;
	}
	request->iov = pin->work;
	request->iovcnt = n;
}


/*
 * One chunk of a send: at most what one pin (streams) or one bounce buffer takes, sent for as long as the host takes some of it.  It never waits (and holds no
 * cork_lock while the caller does): *stall is -EAGAIN or LKL_HOST_SOCKET_NOBUFS when the host stopped before the chunk was out, 0 otherwise.  Returns the
 * bytes of this call's data taken (the iterator is advanced past them), or why none could be.
 */
static int host_send_chunk(struct socket *sock, struct msghdr *message,
	size_t total, bool blocking, int *stall)
{
	struct lkl_host_sock *socket = host_sk(sock);
	int flags = message->msg_flags;
	bool dgram = sock->type == SOCK_DGRAM, locked = false;
	size_t length = min_t(size_t, total,
		dgram || !host_pin_supported(&message->msg_iter) ?
		HOST_IO_BYTES : HOST_STREAM_BYTES);
	struct lkl_host_socket_request request = {
		.handle = socket->handle,
		.address = dgram ? message->msg_name : NULL,		/* tcp_sendmsg ignores the destination of a connected socket */
		.address_length = dgram ? message->msg_namelen : 0,
		.flags = flags & ~MSG_MORE,
	};
	size_t held = 0, sent = 0, size;
	struct host_cmsg_undo undo[4];
	int cmsgs = 0;
	struct host_pinned_io pin = {};
	void *buffer = NULL;
	bool pinned = false, pin_capable;
	unsigned int page_count = 0;
	int result;

	*stall = 0;
	if (dgram) {
		if (flags & MSG_OOB)					/* udp_sendmsg */
			return -EOPNOTSUPP;
		if (message->msg_name) {
			result = host_check_dgram_address(sock, message->msg_name, message->msg_namelen);
			if (result)
				return result;
		}
		if (total > HOST_IO_BYTES)
			return -EMSGSIZE;
	} else {
		result = host_stream_send_state(sock);
		if (result)
			return result;
	}
	if ((flags & MSG_MORE) || READ_ONCE(socket->cork_on) || READ_ONCE(socket->cork_len)) {
		mutex_lock(&socket->cork_lock);
		locked = true;
		held = socket->cork_len;
	}
	if (held)
		length = min_t(size_t, length, HOST_IO_BYTES);
	if (locked && length && ((flags & MSG_MORE) || socket->cork_on) &&
	    (dgram ? held + length <= HOST_IO_BYTES : held + length < HOST_IO_BYTES)) {
		if (dgram && !held && !message->msg_name && sock->state != SS_CONNECTED)
			result = -EDESTADDRREQ;
		else
			result = host_cork_append(sock, message, length);
		goto out;
	}
	if (dgram && locked && held && length && held + length > HOST_IO_BYTES) {
		result = -EMSGSIZE;
		goto out;
	}
	if (!length && !held && !dgram) {
		result = 0;
		goto out;
	}
	if (!held) {
		result = host_ipv6_route_error(sock, message->msg_name, message->msg_namelen);
		if (result)
			goto out;
	}
	size = held + length;
	pin_capable = !held && length && host_pin_supported(&message->msg_iter);
	if (pin_capable)
		page_count = iov_iter_npages(&message->msg_iter, length);
	/* A datagram must remain atomic: bounce it if its pages exceed the
	 * native uio limit; splitting is valid only for a stream. */
	if (pin_capable && (!dgram || page_count <= HOST_NATIVE_IOV_MAX)) {
		ssize_t extracted = host_pin_io(&message->msg_iter, length, page_count, &pin, true);

		if (extracted < 0) {
			result = extracted;
			goto out;
		}
		if (dgram && extracted != length) {
			host_unpin_io(&pin, false);
			result = -EFAULT;
			goto out;
		}
		length = extracted;
		size = length;
		pinned = true;
	} else {
		buffer = kvmalloc(max_t(size_t, size, 1), GFP_KERNEL);	/* zero-length datagrams still need a valid pointer */
		if (!buffer) {
			result = -ENOMEM;
			goto out;
		}
		if (held) {
			memcpy(buffer, socket->cork_buf, held);
			request.address = socket->cork_alen ? (struct sockaddr *)&socket->cork_addr : (dgram ? message->msg_name : NULL);
			request.address_length = socket->cork_alen ? socket->cork_alen : (dgram ? message->msg_namelen : 0);
		}
		{
			u64 copy_start = lkl_pf_active() && lkl_pf_target() ? lkl_pf_now_ns() : 0;

			if (!copy_from_iter_full((char *)buffer + held, length, &message->msg_iter)) {
				kvfree(buffer);
				result = -EFAULT;
				goto out;
			}
			if (copy_start)
				lkl_pf_rec(0x707, lkl_pf_gtid(), copy_start, lkl_pf_now_ns(),
					   request.handle, length, 0);
		}
		iov_iter_revert(&message->msg_iter, length);
	}
	/* The host send is non-blocking and may take any prefix: go on until the chunk is out or the host has no room (or no memory). */
	cmsgs = host_cmsg_apply(sock, message, undo);
	do {
		request.buffer = pinned ? NULL : (char *)buffer + sent;
		request.length = size - sent;
		if (pinned)
			host_iov_rest(&request, &pin, sent);
		result = host_send_once(sock, &request);
		if (result > 0)
			sent += result;
	} while (!dgram && result > 0 && sent < size);
	host_cmsg_restore(sock, undo, cmsgs);
	if (result == -EAGAIN || result == LKL_HOST_SOCKET_NOBUFS)
		*stall = result;
	if (sent > 0)
		host_connect_done(sock);
	if (held) {
		/* A datagram goes whole or is dropped, unless the caller waits and sends it again. */
		if (dgram ? !(*stall && blocking) : sent >= held) {
			socket->cork_len = 0;
			socket->cork_alen = 0;
		} else if (sent) {
			memmove(socket->cork_buf, socket->cork_buf + sent, held - sent);
			socket->cork_len = held - sent;
		}
		if (!socket->cork_len)
			cancel_delayed_work(&socket->cork_work);
	}
	if (result >= 0 || *stall || (!dgram && sent > held)) {
		if (result < 0 && !*stall)
			host_keep_error(sock, result);
		if (dgram)
			result = *stall ? 0 : length;
		else
			result = sent > held ? sent - held : 0;
		if (result > 0)
			iov_iter_advance(&message->msg_iter, result);
	}
	kvfree(buffer);
	if (pinned)
		host_unpin_io(&pin, false);
out:
	if (locked)
		mutex_unlock(&socket->cork_lock);
	return result;
}

/* A socket whose owner forbids I/O during reclaim (USB/IP's GFP_NOIO) gets every allocation of a data call made that way. */
static unsigned int host_noio_save(struct sock *sk)
{
	return sk->sk_allocation & __GFP_IO ? 0 : memalloc_noio_save();
}

static void host_noio_restore(struct sock *sk, unsigned int flags)
{
	if (!(sk->sk_allocation & __GFP_IO))
		memalloc_noio_restore(flags);
}

static int host_send_message(struct socket *sock, struct msghdr *message,
	size_t total)
{
	size_t done = 0;
	unsigned int rounds = 0;
	int result, stall, final = 0;
	long timeo;

	host_sync_reuse(sock);
	timeo = sock_sndtimeo(sock->sk, message->msg_flags & MSG_DONTWAIT);
	for (;;) {
		result = host_send_chunk(sock, message, total - done, timeo != 0, &stall);
		if (result > 0) {
			done += result;
			rounds = 0;
		}
		if (stall) {
			if (final) {			/* the host reported a hang-up or error and still takes nothing */
				result = final;
				break;
			}
			if (!timeo) {
				result = host_send_again(sock, stall);
				break;
			}
			result = host_send_wait(sock, stall, &timeo, &rounds);
			if (result < 0)
				break;
			if (result) {
				final = result & LKL_HOST_SOCKET_HANGUP ? -EPIPE : -ECONNRESET;
				result = 0;
			}
			continue;
		}
		if (result <= 0 || sock->type == SOCK_DGRAM || done >= total)
			break;
	}
	if (done) {
		if (result < 0)
			host_keep_error(sock, result);
		return done;
	}
	if (result == -EPIPE && !(message->msg_flags & MSG_NOSIGNAL))
		send_sig(SIGPIPE, current, 0);
	return result;
}

static int host_sendmsg_impl(struct socket *sock, struct msghdr *message,
	size_t total)
{
	struct socket *local = host_dhcp(sock);
	unsigned int noio;
	int result;

	if (local)
		return local->ops->sendmsg(local, message, total);

	noio = host_noio_save(sock->sk);
	result = host_send_message(sock, message, total);
	host_noio_restore(sock->sk, noio);
	return result;
}

/* PEEK leaves its bytes in the native sockbuf. Ordinary READABLE remains set
 * after a short peek, so wait for the byte count to grow rather than repolling
 * the same data in a tight loop. Register before checking to avoid lost wakes. */
static int host_wait_peek(struct socket *sock, size_t needed, long *timeo)
{
	struct lkl_host_socket_request request = {
		.handle = host_sk(sock)->handle,
		.command = SIOCINQ,
	};
	int available, result;

	request.option = &available;
	for (;;) {
		unsigned int slot = host_slot(host_sk(sock)->handle);
		u8 shutdown = READ_ONCE(sock->sk->sk_shutdown);
		int error = READ_ONCE(sock->sk->sk_err);
		u32 rcv_gen, snd_gen;

		result = host_ready(sock, LKL_HOST_SOCKET_READABLE, &rcv_gen, &snd_gen);
		if (result < 0 || (result & (LKL_HOST_SOCKET_ERROR |
		    LKL_HOST_SOCKET_HANGUP | EPOLLRDHUP)))
			return result;
		result = host_call_park(LKL_HOST_SOCKET_IOCTL, &request);
		if (result < 0 || (available >= 0 && (size_t)available >= needed))
			return result;
		/* READABLE stays set while the bytes are short, so host_ready waits for nothing: the wake for MORE data needs the direction armed here (an upcall
		 * raises the IRQ only through the arm bit), and an upcall since the sample means more may have arrived already. */
		if (host_arm(slot, LKL_HOST_SOCKET_READABLE) &&
		    host_ready_generation(sock, LKL_HOST_SOCKET_READABLE) != rcv_gen)
			continue;
		if (signal_pending(current))
			return *timeo == MAX_SCHEDULE_TIMEOUT ? -ERESTARTSYS : -EINTR;
		if (!*timeo)
			return -EAGAIN;
		host_sleep(sock, rcv_gen, snd_gen, shutdown, error, timeo);
	}
}

static int host_recv_message(struct socket *sock, struct msghdr *message,
	size_t total, int flags)
{
	struct sockaddr_storage local = {0};
	struct lkl_host_socket_request request = {
		.handle = host_sk(sock)->handle,
		.address = message->msg_name,
		.address_length = message->msg_name ?
			sizeof(struct sockaddr_storage) : 0,
		.flags = flags,
		.local_address = (host_sk(sock)->recv_pktinfo ||
				  host_sk(sock)->recv_origdst) ? &local : NULL,
		.local_address_length = sizeof(local),
		.hoplimit = -1,
		.tos = -1,
		.traffic_class = -1,
	};
	bool waitall = sock->type == SOCK_STREAM && (flags & MSG_WAITALL) &&
		!(flags & MSG_OOB);
	bool peek = flags & MSG_PEEK;
	/* MSG_WAITALL gets the whole request (in several chunks); any other receive may stop at what one pin or one bounce buffer takes. */
	size_t length = waitall && !peek && !(flags & (MSG_TRUNC | MSG_ERRQUEUE)) ? total : min_t(size_t, total,
		sock->type == SOCK_DGRAM || (flags & (MSG_TRUNC | MSG_ERRQUEUE)) ||
		!host_pin_supported(&message->msg_iter) ?
		HOST_IO_BYTES : HOST_STREAM_BYTES);
	struct host_pinned_io pin = {};
	void *buffer = NULL;
	bool pinned = false, pin_capable, lazy, full = false;
	size_t first = 0, chunk_start = 0;	/* bytes a prefix pin takes; bytes of the request moved by finished chunks */
	size_t bounce = 0;			/* the bounce buffer's size */
	unsigned int page_count = 0;
	long timeo;
	int result;
	size_t received = 0;

	host_sync_reuse(sock);
	if (!length && sock->type != SOCK_DGRAM)
		return 0;
	pin_capable = length && !(flags & (MSG_TRUNC | MSG_ERRQUEUE)) &&
		host_pin_supported(&message->msg_iter);
	/* A stream recv pins a small prefix of the buffer and the rest only when the prefix fills (the median recv moves a few KiB into a 64 KiB buffer); a datagram is
	 * atomic and pins all of it; MSG_PEEK re-reads the same bytes. */
	lazy = pin_capable && sock->type != SOCK_DGRAM && !peek;
	if (pin_capable) {
		first = lazy ? min_t(size_t, length, HOST_RECV_PIN_PREFIX) : length;
		page_count = iov_iter_npages(&message->msg_iter, first);
	}
	/* A datagram whose pages exceed the native uio limit is bounced. */
	pin_capable = pin_capable && (sock->type != SOCK_DGRAM || page_count <= HOST_NATIVE_IOV_MAX);
	if (!pin_capable) {
		/* The bounce buffer is filled before it is copied out: make sure the copy cannot fault and lose bytes the host already consumed. */
		bounce = min_t(size_t, length, HOST_IO_BYTES);
		if (bounce && fault_in_iov_iter_writeable(&message->msg_iter, bounce))
			return -EFAULT;
		buffer = kvmalloc(bounce, GFP_KERNEL);
		if (!buffer)
			return -ENOMEM;
	}
	request.buffer = buffer;
	request.length = bounce;
	timeo = sock_rcvtimeo(sock->sk, flags & MSG_DONTWAIT);
	for (unsigned int rounds = 0;;) {
		u32 gen = host_ready_generation(sock, LKL_HOST_SOCKET_READABLE);

		if (!(flags & (MSG_OOB | MSG_ERRQUEUE)) && host_known_empty(sock)) {
			result = -EAGAIN;		/* no host call, no pin */
		} else {
			if (pinned && !peek && received - chunk_start == pin.length && received < length) {
				/* The pinned chunk is full and the request goes on: pin the rest of the buffer (the prefix filled, so it likely will). */
				host_unpin_written(&pin, pin.length);
				iov_iter_advance(&message->msg_iter, received - chunk_start);
				chunk_start = received;
				pinned = false;
				full = true;
			}
			if (pin_capable && !pinned) {
				/* The pin (FOLL_WRITE) faults the pages in and holds them before the host consumes anything: no separate fault-in. */
				size_t want = peek ? length : length - received;
				ssize_t extracted;

				if (lazy && !full)
					want = min_t(size_t, want, first);
				extracted = host_pin_io(&message->msg_iter, want,
							iov_iter_npages(&message->msg_iter, want), &pin, true);
				if (extracted < 0) {
					result = extracted;	/* host_pin_io left nothing pinned; the bytes already received are the result */
					break;
				}
				if (sock->type == SOCK_DGRAM && extracted != length) {
					host_unpin_io(&pin, false);
					return -EFAULT;
				}
				if (!lazy)
					length = chunk_start + extracted;
				pinned = true;
			}
			if (!pin_capable && !peek && received - chunk_start == bounce && received < length) {
				/* a MSG_WAITALL request larger than the bounce buffer: hand the full buffer out and fill it again */
				if (copy_to_iter(buffer, bounce, &message->msg_iter) != bounce) {
					result = -EFAULT;
					break;
				}
				chunk_start = received;
			}
			request.buffer = pinned ? NULL : (char *)buffer + (peek ? 0 : received - chunk_start);
			if (pinned)
				host_iov_rest(&request, &pin, peek ? 0 : received - chunk_start);
			else
				request.length = peek ? bounce : min_t(size_t, bounce - (received - chunk_start), length - received);
			request.post_mask = 0;
			result = host_call_park(LKL_HOST_SOCKET_RECVMSG, &request);
			if (!(flags & MSG_ERRQUEUE))
				host_ready_used(sock, LKL_HOST_SOCKET_READABLE, gen, result, request.post_mask, true);
		}
		if (result > 0) {
			received = peek ? result : received + result;
			rounds = 0;
			if (lazy && !waitall && pinned && received - chunk_start == pin.length && received < length)
				continue;		/* the chunk was filled: whatever else is queued goes into the next one, never waiting for it */
			if (!waitall || received >= length || (peek && (flags & MSG_DONTWAIT)))
				break;
		} else if (result != -EAGAIN || (flags & (MSG_DONTWAIT | MSG_ERRQUEUE)) ||
			   (received && !waitall)) {
			/* MSG_ERRQUEUE never blocks: the core answers EAGAIN for it, and waiting for ordinary readable data would spin forever.  A stream
			 * recv that already has bytes never waits for more (the follow-up call after a filled chunk). */
			break;
		}
		if (result > 0 && !peek)
			continue;		/* more is wanted and this one moved some: try again at once */
		/* No pages stay pinned while the peer is silent. */
		if (pinned) {
			host_unpin_written(&pin, peek ? received : received - chunk_start);
			if (!peek) {
				iov_iter_advance(&message->msg_iter, received - chunk_start);
				chunk_start = received;
			}
			pinned = false;
		}
		full = false;
		if (result > 0) {
			result = host_wait_peek(sock, length, &timeo);
			if (result < 0 || (result & (LKL_HOST_SOCKET_ERROR |
			    LKL_HOST_SOCKET_HANGUP | EPOLLRDHUP)))
				break;
			continue;
		}
		result = host_wait(sock, LKL_HOST_SOCKET_READABLE, &timeo);
		if (result < 0)
			break;
		/* Retry the data operation to deliver the actual pending error,
		 * even if the native connection also hung up. */
		result = host_retry_pause(&rounds);
		if (result)
			break;
	}
	if (received) {
		if (!peek)
			host_keep_error(sock, result);
		result = received;
	}
	if (result == 0 || result == -EAGAIN) {
		/* Linux tcp_recvmsg()/udp_recvmsg(): with nothing to copy, a pending sk_err (host_poll parks a reset's error there) beats EOF and EAGAIN */
		int error = sock_error(sock->sk);

		if (error)
			result = error;
	}
	if (sock->type == SOCK_STREAM && (result == -ECONNRESET || result == -EPIPE || result == -ECONNABORTED || result == -ETIMEDOUT))
		host_note_reset(host_sk(sock));
	if (result >= 0 && length)
		host_connect_done(sock);			/* data or EOF: the connection completed (see host_connect_done) */
	if (result == 0 && length && sock->type == SOCK_STREAM) {
		set_bit(LKL_HS_PEER_EOF, &host_sk(sock)->flags);
		host_state_update(host_sk(sock));
	}
	if (result > 0) {
		size_t available = min_t(size_t, result, length);

		if (pin_capable) {
			iov_iter_advance(&message->msg_iter, available - chunk_start);
		} else {
			u64 copy_start = lkl_pf_active() && lkl_pf_target() ? lkl_pf_now_ns() : 0;
			size_t copied = chunk_start + copy_to_iter(buffer, available - chunk_start, &message->msg_iter);

			if (copy_start)
				lkl_pf_rec(0x707, lkl_pf_gtid(), copy_start, lkl_pf_now_ns(),
					   request.handle, copied, 0);
			if (copied != available)
				result = copied ? copied : -EFAULT;
		}
	}
	if (result >= 0) {
		message->msg_namelen = request.address_length;
		message->msg_flags = request.result_flags;
		if (host_sk(sock)->recv_pktinfo && local.ss_family == AF_INET) {
			struct sockaddr_in *address = (struct sockaddr_in *)&local;
			struct in_pktinfo info = {
				.ipi_spec_dst = address->sin_addr,
				.ipi_addr = address->sin_addr,
			};
			struct net_device *dev = ip_dev_find(sock_net(sock->sk),
				address->sin_addr.s_addr);
			if (dev) {
				info.ipi_ifindex = dev->ifindex;
				dev_put(dev);
			}
			if (ipv4_is_loopback(address->sin_addr.s_addr))
				info.ipi_ifindex = sock_net(sock->sk)->loopback_dev->ifindex;
			put_cmsg(message, IPPROTO_IP, IP_PKTINFO,
				sizeof(info), &info);
		} else if (host_sk(sock)->recv_pktinfo &&
			   local.ss_family == AF_INET6) {
			struct sockaddr_in6 *address = (struct sockaddr_in6 *)&local;
			struct in6_pktinfo info = {
				.ipi6_addr = address->sin6_addr,
				.ipi6_ifindex = address->sin6_scope_id,
			};
			struct net_device *dev = ipv6_dev_find(sock_net(sock->sk),
				&address->sin6_addr, NULL);
			if (dev) {
				info.ipi6_ifindex = dev->ifindex;
				dev_put(dev);
			}
			put_cmsg(message, IPPROTO_IPV6, IPV6_PKTINFO,
				sizeof(info), &info);
		}
		/* IP_RECVORIGDSTADDR / IPV6_RECVORIGDSTADDR: the destination address and port of the datagram (the same address the
		 * host's destination control message gave IP_PKTINFO, with the port the guest bound), as a sockaddr. */
		if (host_sk(sock)->recv_origdst && local.ss_family == AF_INET)
			put_cmsg(message, IPPROTO_IP, IP_ORIGDSTADDR,
				sizeof(struct sockaddr_in), &local);
		else if (host_sk(sock)->recv_origdst && local.ss_family == AF_INET6)
			put_cmsg(message, IPPROTO_IPV6, IPV6_ORIGDSTADDR,
				sizeof(struct sockaddr_in6), &local);
		/* SO_TIMESTAMP / SO_TIMESTAMPNS (the generic socket layer already accepted the option and set the socket flags): the
		 * host socket has no skb, so the receive time is stamped here. systemd-timesyncd rejects every NTP reply without it
		 * ("Packet timestamp missing"), i.e. it could never sync from ntp.ubuntu.com. */
		if (sock_flag(sock->sk, SOCK_RCVTSTAMP)) {
			if (sock_flag(sock->sk, SOCK_RCVTSTAMPNS)) {
				struct timespec64 ts;

				ktime_get_real_ts64(&ts);
				put_cmsg(message, SOL_SOCKET, sock_flag(sock->sk, SOCK_TSTAMP_NEW) ?
					SO_TIMESTAMPNS_NEW : SO_TIMESTAMPNS_OLD, sizeof(ts), &ts);
			} else {
				struct __kernel_old_timeval tv;
				struct timespec64 ts;

				ktime_get_real_ts64(&ts);
				tv.tv_sec = ts.tv_sec;
				tv.tv_usec = ts.tv_nsec / NSEC_PER_USEC;
				put_cmsg(message, SOL_SOCKET, sock_flag(sock->sk, SOCK_TSTAMP_NEW) ?
					SO_TIMESTAMP_NEW : SO_TIMESTAMP_OLD, sizeof(tv), &tv);
			}
		}
		if (host_sk(sock)->recv_hoplimit && request.hoplimit >= 0)
			put_cmsg(message, host_sk(sock)->family == AF_INET ?
				IPPROTO_IP : IPPROTO_IPV6,
				host_sk(sock)->family == AF_INET ? IP_TTL :
				IPV6_HOPLIMIT, sizeof(request.hoplimit),
				&request.hoplimit);
		/* IP_RECVTOS / IPV6_RECVTCLASS: the host delivered the TOS / traffic class of the datagram (FreeBSD IP_RECVTOS /
		 * IPV6_TCLASS control messages), translated to the Linux cmsgs: IP_TOS (one byte) and IPV6_TCLASS (an int). */
		if (host_sk(sock)->recv_tos && request.tos >= 0) {
			u8 tos = request.tos;

			put_cmsg(message, IPPROTO_IP, IP_TOS, sizeof(tos), &tos);
		}
		if (host_sk(sock)->recv_tclass && request.traffic_class >= 0)
			put_cmsg(message, IPPROTO_IPV6, IPV6_TCLASS,
				sizeof(request.traffic_class),
				&request.traffic_class);
	}
	kvfree(buffer);
	if (pinned)
		host_unpin_written(&pin, result > 0 ? min_t(size_t, result, length) - chunk_start : 0);
	return result;
}

static int host_recvmsg_impl(struct socket *sock, struct msghdr *message,
	size_t total, int flags)
{
	struct socket *dhcp = host_dhcp(sock);
	unsigned int noio;
	int result;

	if (dhcp)
		return dhcp->ops->recvmsg(dhcp, message, total, flags);

	noio = host_noio_save(sock->sk);
	result = host_recv_message(sock, message, total, flags);
	host_noio_restore(sock->sk, noio);
	return result;
}

static int host_ioctl(struct socket *sock, unsigned int command,
	unsigned long argument)
{
	struct lkl_host_socket_request request = {
		.handle = host_sk(sock)->handle,
		.command = command,
	};
	int value, result;
	struct socket *local = host_dhcp(sock);

	if (local)
		return local->ops->ioctl(local, command, argument);

	if (command != SIOCINQ)
		return -ENOIOCTLCMD;
	request.option = &value;
	result = host_call_park(LKL_HOST_SOCKET_IOCTL, &request);
	if (result)
		return result;
	return put_user(value, (int __user *)argument);
}


/* ---- the event ring's guest-level hooks: wrappers around the proto_ops entries (HOST_SOCKET_TRACE only; otherwise the table names the _impl functions) ---------------------- */
#ifdef HOST_SOCKET_TRACE
#define HT_OP(name) name##_traced
#define HT_SK(sock) ((sock)->sk)
static inline unsigned char host_ht_state(struct socket *sock)
{
	return sock->sk ? READ_ONCE(sock->sk->sk_state) : 0;
}

static void host_ht_name(struct socket *sock, unsigned int op, unsigned char before, int rc, unsigned int arg, const struct sockaddr *address, int length)
{
	const struct sockaddr_in *name = (const struct sockaddr_in *)address;
	unsigned int port = 0, addr = 0;

	if (address && length >= (int)sizeof(*name) && name->sin_family == AF_INET) {
		port = ntohs(name->sin_port);
		addr = name->sin_addr.s_addr;
	}
	HT(op, before, host_ht_state(sock), host_sk(sock)->handle, host_trace_ino(sock->sk), rc, arg, port, addr);
}

static int host_release_traced(struct socket *sock)
{
	unsigned char before = host_ht_state(sock);
	unsigned long handle = sock->sk ? host_sk(sock)->handle : 0, ino = sock->sk ? host_trace_ino(sock->sk) : 0;
	int rc = host_release_impl(sock);

	HT(LKL_HT_RELEASE, before, 0, handle, ino, rc, 0, 0, 0);
	return rc;
}
static int host_bind_traced(struct socket *sock, struct sockaddr *address, int length)
{
	unsigned char before = host_ht_state(sock);
	int rc = host_bind_impl(sock, address, length);

	host_ht_name(sock, LKL_HT_BIND, before, rc, 0, address, length);
	return rc;
}
static int host_connect_traced(struct socket *sock, struct sockaddr *address, int length, int flags)
{
	unsigned char before = host_ht_state(sock);
	int rc = host_connect_impl(sock, address, length, flags);

	host_ht_name(sock, LKL_HT_CONNECT, before, rc, flags, address, length);
	return rc;
}
static int host_listen_traced(struct socket *sock, int backlog)
{
	unsigned char before = host_ht_state(sock);
	int rc = host_listen_impl(sock, backlog);

	host_ht_name(sock, LKL_HT_LISTEN, before, rc, backlog, NULL, 0);
	return rc;
}
static int host_accept_traced(struct socket *sock, struct socket *newsock, struct proto_accept_arg *argument)
{
	unsigned char before = host_ht_state(sock);
	int rc = host_accept_impl(sock, newsock, argument);

	if (rc != -EAGAIN)
		HT(LKL_HT_ACCEPT, before, rc ? 0 : host_ht_state(newsock), host_sk(sock)->handle, host_trace_ino(sock->sk), rc, rc ? 0 : host_sk(newsock)->handle, 0, 0);
	return rc;
}
static int host_getname_traced(struct socket *sock, struct sockaddr *address, int peer)
{
	unsigned char before = host_ht_state(sock);
	int rc = host_getname_impl(sock, address, peer);

	host_ht_name(sock, LKL_HT_GETNAME, before, rc, peer, rc >= 0 ? address : NULL, rc);
	return rc;
}
static int host_shutdown_traced(struct socket *sock, int how)
{
	unsigned char before = host_ht_state(sock);
	int rc = host_shutdown_impl(sock, how);

	host_ht_name(sock, LKL_HT_SHUTDOWN, before, rc, how, NULL, 0);
	return rc;
}
static int host_sendmsg_traced(struct socket *sock, struct msghdr *message, size_t total)
{
	unsigned char before = host_ht_state(sock);
	int rc = host_sendmsg_impl(sock, message, total);

	if (rc < 0 && rc != -EAGAIN)
		host_ht_name(sock, LKL_HT_SEND_ERR, before, rc, total, NULL, 0);
	return rc;
}
static int host_recvmsg_traced(struct socket *sock, struct msghdr *message, size_t total, int flags)
{
	unsigned char before = host_ht_state(sock);
	int rc = host_recvmsg_impl(sock, message, total, flags);

	if (rc <= 0 && rc != -EAGAIN)			/* EOF (0) and errors: the data-carrying receives are in the host-call events */
		host_ht_name(sock, LKL_HT_RECV_END, before, rc, flags, NULL, 0);
	return rc;
}
static __poll_t host_poll_traced(struct file *file, struct socket *sock, poll_table *wait)
{
	unsigned char before = host_ht_state(sock);
	__poll_t rc = host_poll_impl(file, sock, wait);

	if (sock->sk && host_sk(sock)->ht_poll_last != (unsigned int)rc + 1) {		/* log a change of the poll answer only */
		host_sk(sock)->ht_poll_last = (unsigned int)rc + 1;
		host_ht_name(sock, LKL_HT_POLL, before, 0, (__force unsigned int)rc, NULL, 0);
	}
	return rc;
}
#else
#define HT_OP(name) name##_impl
#endif

static const struct proto_ops host_socket_ops = {
	.family = PF_INET,
	.owner = THIS_MODULE,
	.release = HT_OP(host_release),
	.bind = HT_OP(host_bind),
	.connect = HT_OP(host_connect),
	.socketpair = sock_no_socketpair,
	.accept = HT_OP(host_accept),
	.getname = HT_OP(host_getname),
	.poll = HT_OP(host_poll),
	.ioctl = host_ioctl,
	.listen = HT_OP(host_listen),
	.shutdown = HT_OP(host_shutdown),
	.setsockopt = host_setsockopt,
	.getsockopt = host_getsockopt,
	.sendmsg = HT_OP(host_sendmsg),
	.recvmsg = HT_OP(host_recvmsg),
	.mmap = sock_no_mmap,
};

#ifdef CONFIG_LKL_USBIP
/*
 * A connected IPv4 stream socket the core made itself and handed over by handle (usbip_host.c): a guest socket like an accepted one, with a struct file
 * (sockfd_put() / fput() release it).  Owns the handle: on failure it is closed.
 */
struct socket *lkl_host_socket_adopt(unsigned long handle)
{
	struct lkl_host_socket_request request = { .handle = handle };
	struct socket *sock = sock_alloc();
	struct file *file;
	int result = -ENOMEM;

	if (sock) {
		sock->type = SOCK_STREAM;
		result = host_attach(&init_net, sock, PF_INET, IPPROTO_TCP, handle, 0);
		if (result)
			sock_release(sock);
	}
	if (result) {
		(void)host_call_park(LKL_HOST_SOCKET_CLOSE, &request);
		return ERR_PTR(result);
	}
	sock->ops = &host_socket_ops;
	__module_get(sock->ops->owner);		/* sock_release() puts it */
	sock->state = SS_CONNECTED;
	WRITE_ONCE(sock->sk->sk_state, TCP_ESTABLISHED);
	host_state_update(host_sk(sock));
	host_names_stale(host_sk(sock));
	file = sock_alloc_file(sock, 0, NULL);	/* releases the socket (and with it the handle) when it fails */
	return IS_ERR(file) ? ERR_CAST(file) : sock;
}
#endif

int lkl_host_socket_create(struct net *net, int family, int type, int protocol,
	struct socket *sock, int kern)
{
	struct lkl_host_socket_request request = {
		.family = family,
		.type = type,
		.protocol = protocol,
	};
	int result = host_call_park(LKL_HOST_SOCKET_CREATE, &request);

	if (result)
		return result;
	sock->ops = &host_socket_ops;
	result = host_attach(net, sock, family, protocol, request.result_handle,
		kern);
	if (result) {
		request.handle = request.result_handle;
		(void)host_call_park(LKL_HOST_SOCKET_CLOSE, &request);
		sock->ops = NULL;
	}
	return result;
}
