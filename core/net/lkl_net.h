/*
 * lkl_net.h - in-kernel host sockets for LKL (plan K5, section 2.0 sockets row).
 *
 * Semantics are those of host/freebsd/socket_passthrough.c, realized on the
 * FreeBSD kernel's syscall-level socket interface:
 *
 *   guest socket  = one nonblocking FreeBSD socket descriptor (kern_socket,
 *                   SOCK_NONBLOCK); every call carries MSG_DONTWAIT
 *   bind          = forward-table rewrite (BOOT lkl_boot_fwd), guest loopback
 *                   stays native loopback, privileged guest ports map to
 *                   ephemeral native ports
 *   readiness     = soupcall_set on the socket's buffers; the upcall (sockbuf
 *                   lock held, non-sleepable) ONLY calls lkl_host_irq_raise();
 *                   the lkl-irq kthread then runs lkl_trigger_irq(irq), which
 *                   takes the lease.  POLL asks sopoll() on demand.
 *   errno         = FreeBSD errno -> Linux errno; sockaddr/option/flag tables
 *
 * Execution.  Descriptors live in ONE process's table, so every kern_* call is
 * executed by one kthread ("lkl-net", kproc lkl) that serves requests from any
 * LKL thread (the user-space host serializes on one lock the same way).  The
 * caller sleeps on a host semaphore until its request is done; DEAD wakes it.
 *
 * Plug-in: after lkl_net_init() set lkl_core_host_ops.host_socket =
 * lkl_net_host_socket (opaque unused).  The LKL side (kernel/arch/lkl/kernel/
 * host_socket.c) is unchanged.
 *
 * Receive ancillary data: request->local_address (IP_PKTINFO) is answered for AF_INET from the socket's guest binding (loopback
 * or eth0 address for wildcard sockets, see fill_local_address); IPv6 pktinfo and IP_RECVTTL/hoplimit results stay unset.
 * Known gaps: raw/other families (guest AF_INET/AF_INET6 STREAM/DGRAM only, like the user-space host).
 */
#ifndef LKL_NET_H
#define LKL_NET_H

#include "lkl_core_abi.h"
#include "uapi/asm/host_ops.h"

/* BOOT: copy of the forward table (may be NULL/0).  Sleepable; creates the
 * lkl-net kthread and the irq source.  Needs lkl_host_init() done.
 * 0 or a FreeBSD errno. */
int lkl_net_init(const struct lkl_boot_fwd *fwd, lkl_u32 nfwd, const lkl_u8 guest_ipv4[4]);

/* HALT/RESET: stop the kthread (it closes every socket from its own table),
 * release the irq source.  0 or LKL_EBUSY if requests are in flight. */
int lkl_net_fini(void);

/* lkl_host_operations.host_socket */
int lkl_net_host_socket(void *opaque, int operation, struct lkl_host_socket_request *request);

struct lkl_net_stats {
    lkl_u64 created, accepted, closed;
    lkl_u64 sent_bytes, received_bytes;
    lkl_u64 calls, errors;
    lkl_u64 irq_raises;                 /* upcalls that raised the irq source */
    lkl_u32 sockets_live;
    lkl_u32 upcalls_armed;              /* soupcall_set minus soupcall_clear (LIFECYCLE nupcall) */
};
void lkl_net_stats(struct lkl_net_stats *out);

/* One ring line of bridge counters (irq raise -> lkl-irq -> trigger chain, per-slot flag census) for stall diagnosis; no Linux call. */
void lkl_net_dump(void);

#endif
