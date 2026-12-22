/*
 * lkl_net.h - in-kernel host sockets for LKL (plan K5, section 2.0 sockets row).
 *
 * Semantics are those of host/freebsd/socket_passthrough.c, realized on the
 * FreeBSD kernel's syscall-level socket interface:
 *
 *   guest socket  = one nonblocking FreeBSD socket descriptor (kern_socket,
 *                   SOCK_NONBLOCK); every receive carries MSG_DONTWAIT and
 *                   strips native MSG_WAITALL (which can block the shared
 *                   worker despite DONTWAIT). Guest stream receive handles
 *                   WAITALL by retrying with its own waitqueue.
 *   bind          = wildcard/external use the same native TCP/UDP port and
 *                   propagate bind errors. Loopback aliases share native
 *                   loopback and may use an ephemeral native port. Port 0
 *                   always reports the native ephemeral assignment.
 *   readiness     = soupcalls advance the direction's generation and mask in the
 *                   guest's ready map under the native socket's lock; the guest's
 *                   cache (kernel/arch/lkl/kernel/host_socket.c) answers polls
 *                   from them, listeners included.  The IRQ is raised only for a
 *                   direction whose one-shot arm bit the guest set (it saw the
 *                   direction not ready, or finished a data call on it)
 *                   (generation++, full barrier, claim the bit; the
 *                   guest sets the bit, full barrier, re-reads the generation:
 *                   tests/net_irq_arm_model.py).  SENDMSG/RECVMSG return the
 *                   direction's state after the call (request.post_mask); the
 *                   guest applies it only while the generation is the one it
 *                   sampled before the call (tests/net_post_mask_model.py).
 *                   POLL of a non-listener is computed from the socket's own
 *                   fields and runs on the calling thread like SENDMSG/RECVMSG.
 *   errno         = FreeBSD errno -> Linux errno; sockaddr/option/flag tables
 *
 * Execution. Descriptors live in one kproc's fd table. The bridge has at
 * least one native worker per guest CPU, sharing a FIFO of eligible calls.
 * Each socket has one running call at a time (a CAS on the slot's strand word,
 * no lock; calls queued for a slot are counted per slot so direct callers do
 * not overtake them); a worker skips calls for busy sockets instead of blocking
 * independent latency-sensitive sockets behind them. Callers wait on cached
 * per-thread completion semaphores. Idle workers sleep without a timer:
 * every producer (a queued call, a released strand, STOP, DEAD, a software
 * TCP_USER_TIMEOUT or ICMP deadline on worker 0) moves the wake word first.
 * Addressed datagrams find the guest socket bound to a destination through a
 * port hash instead of a walk over every bound socket.
 *
 * Plug-in: after lkl_net_init() set lkl_core_host_ops.host_socket =
 * lkl_net_host_socket. REGISTER_IRQ publishes the guest's ready bitmap to
 * the native upcalls; it stays valid until all upcalls are detached at HALT.
 *
 * Receive ancillary data: request->local_address (IP_PKTINFO) is answered for AF_INET from the socket's guest binding (loopback
 * or eth0 address for wildcard sockets, see fill_local_address); IPv6 pktinfo and IP_RECVTTL/hoplimit results stay unset.
 * Known gaps: raw/other families (guest AF_INET/AF_INET6 STREAM/DGRAM only, like the user-space host).
 */
#ifndef LKL_NET_H
#define LKL_NET_H

#include "lkl_core_abi.h"
#include "uapi/asm/host_ops.h"

/* BOOT: awake/sleepable context, creates a worker per guest CPU (the number
 * already installed by lkl_host_irq_configure) and the irq source. Needs
 * lkl_host_init() done. 0 or a FreeBSD errno. */
int lkl_net_init(const lkl_u8 guest_ipv4[4]);

/* Bare K1: stop native admission and cancel calls that have not started,
 * then join executing calls before Linux's own HALT frees guest memory.
 * Retry EBUSY while preserving guest RAM, exactly as lkl_net_fini(). */
int lkl_net_halt_prepare(void);

/* HALT/RESET: join every worker (the last closes all sockets in their shared
 * descriptor table), then release the irq source. 0 or LKL_EBUSY. */
int lkl_net_fini(void);

/* lkl_host_operations.host_socket */
int lkl_net_host_socket(void *opaque, int operation, struct lkl_host_socket_request *request);

/*
 * A connected, nonblocking native TCP socket the core made itself (dev_usbip.c) becomes a hosted socket with a handle, exactly as an accepted
 * connection: the guest adopts it and closes it (LKL_HOST_SOCKET_CLOSE); HALT's teardown closes what is left.  `fd` is counted as LKL_FA_SOCK by
 * the caller; on success the net layer owns it, on failure (a FreeBSD errno) the caller still does.
 */
int lkl_net_adopt(int fd, unsigned long *handle);
/* Close an adopted socket whose handle nobody else has received.  Runs on the calling thread; a no-op once the layer stopped (its teardown closes). */
void lkl_net_drop(unsigned long handle);

struct lkl_net_stats {
    lkl_u64 created, accepted, closed;
    lkl_u64 sent_bytes, received_bytes;
    lkl_u64 calls, errors;
    lkl_u64 irq_raises;                 /* upcalls that raised the irq source */
    lkl_u32 sockets_live;
    lkl_u32 upcalls_armed;              /* soupcall_set minus soupcall_clear (LIFECYCLE nupcall) */
    lkl_u32 sockets_peak;
    lkl_u64 slots_full, native_fd_full; /* registry exhaustion vs native socket/accept EMFILE or ENFILE */
    lkl_u64 irq_skipped;                /* upcalls that did not raise the irq source: the guest had not armed the direction */
};
void lkl_net_stats(struct lkl_net_stats *out);

/* One ring line of bridge counters (irq raise -> lkl-irq -> trigger chain, per-slot flag census) for stall diagnosis; no Linux call. */
void lkl_net_dump(void);
/* Periodic PS5 occupancy and admission failure counters, without a slot walk. */
void lkl_net_socket_line(void);

/*
 * ICMP echo proxy (LKL_TARGET_NET_ICMP, default off; core/net/net_icmp.inc).  The guest's NIC (core/dev/dev_net.c) hands the ICMP echo requests its virtual router does not answer itself to
 * lkl_net_icmp_echo(); the lkl-net thread sends them through ONE host raw ICMP socket (kern_socket(AF_INET, SOCK_RAW|SOCK_NONBLOCK, IPPROTO_ICMP), created on the first request) and gives the matching
 * echo replies to the sink the NIC registered, which puts them into the guest's RX queue.  Fails soft: a refused socket is a counter + the errno, a retry at most every 30 s, and the guest sees the
 * timeout it saw before the proxy existed.  Memory is bounded (32 requests waiting, 64 outstanding, 10 s lifetime), nothing is allocated per packet, nothing is printed from these paths.
 */
#define LKL_NET_ICMP_MAX 1480              /* the largest ICMP message (1500-byte MTU minus the IP header; fragments are not proxied) */

/* The NIC's side: called on the lkl-net thread with a host's echo reply (`icmp`, `len` bytes, from `src`, remaining `ttl`); returns 1 when the reply was queued for the guest, 0 when it was dropped. */
typedef int (*lkl_net_icmp_sink_fn)(void *ctx, const lkl_u8 src[4], lkl_u8 ttl, const lkl_u8 *icmp, lkl_u32 len);

/* Register (fn != NULL) or withdraw (fn == NULL, waits until no call into the old sink is running) the reply sink.  One sink; the NAT NIC registers itself when the device is created. */
void lkl_net_icmp_sink(lkl_net_icmp_sink_fn fn, void *ctx);

/* Queue one echo request (the ICMP message, type 8) for `dst`; never blocks, any thread.  0 = queued, negative = dropped (counted by reason). */
int lkl_net_icmp_echo(const lkl_u8 dst[4], const lkl_u8 *icmp, lkl_u32 len);

/* The NIC refused to forward an echo request (reasons below): counted only. */
enum { LKL_NET_ICMP_REFUSE_DST = 0, LKL_NET_ICMP_REFUSE_FRAG = 1, LKL_NET_ICMP_REFUSE_TTL = 2, LKL_NET_ICMP_REFUSE_SIZE = 3 };
void lkl_net_icmp_refused(int reason);

struct lkl_net_icmp_stats {
    lkl_u64 req;                       /* echo requests accepted into the pending ring */
    lkl_u64 sent;                      /* ... sent to the host */
    lkl_u64 rep;                       /* host echo replies handed to the guest */
    lkl_u64 rep_drop;                  /* ... matched but refused by the sink (RX FIFO full, no sink) */
    lkl_u64 expired;                   /* outstanding echoes that got no reply within the lifetime */
    lkl_u64 unmatched;                 /* echo replies from the host that matched no outstanding echo (late, duplicate, someone else's) */
    lkl_u64 drop_ring, drop_table, drop_nosock, drop_send, drop_down;   /* dropped: pending ring full, outstanding table full, no raw socket, host send failed, net layer down */
    lkl_u64 drop_dst, drop_frag, drop_ttl, drop_size;                   /* refused by the NIC's classifier */
    lkl_u64 wake;                      /* the raw socket's readiness upcall reached the lkl-net thread (irq source -> kick) */
    lkl_u64 sock_open;                 /* raw sockets opened */
    lkl_u64 sock_fail;                 /* kern_socket failures */
    lkl_u32 sock_errno;                /* the last kern_socket FreeBSD errno (0 = never failed) */
    lkl_u32 send_errno;                /* the last host send FreeBSD errno */
    lkl_u32 sock_state;                /* 0 not tried, 1 open, 2 failed (retry pending) */
};
void lkl_net_icmp_stats(struct lkl_net_icmp_stats *out);

/* The periodic `ps5: stats: net-icmp`, `net-icmp-sock` and `net-icmp-drop` ring lines (core/target/ps5 lkl_target_stats_line); nothing while no counter moved. */
void lkl_net_icmp_line(void);

#endif
