/*
 * lkl_bridge.h - the FreeBSD-side half of the socket bridge (see kernel/arch/lkl/include/uapi/asm/host_bridge.h for the contract and
 * core/include/lkl_bridge_abi.h for the control ABI).
 *
 * One kthread, "lkl-bridge" (kproc lkl), owns every native descriptor the bridge uses: the descriptors live in ITS process table, so only it
 * runs kern_* calls on them; Linux relay threads and the controller enqueue requests and sleep on a host semaphore (the lkl-net pattern).
 * Native I/O is always nonblocking.  Readiness is soupcall_set on both socket buffers; the upcall (sockbuf lock held, never sleeps) only
 * raises the lkl-irq source, whose handler triggers the Linux data irq.  Nothing here parses what the sockets carry.
 *
 * Lifecycle: lkl_bridge_register() (BOOT, before lkl_start_kernel) hands the op table to Linux; the first ADD starts the kthread; teardown
 * calls lkl_bridge_fini(), which closes every native socket and directory descriptor from the kthread and refuses (EBUSY) while a call is in flight or a
 * native object remains.
 */
#ifndef LKL_BRIDGE_H
#define LKL_BRIDGE_H

#include "lkl_core_abi.h"
#include "lkl_bridge_abi.h"
#include "uapi/asm/host_bridge.h"

/* BOOT: give Linux the op table.  0 or a FreeBSD errno. */
int lkl_bridge_register(void);
/* Teardown: stop the kthread, close every native object.  0, or LKL_EBUSY (state intact, retry). */
int lkl_bridge_fini(void);
/* LKL_CTL_BRIDGE; `a` is the kernel copy.  Returns 0 or a FreeBSD errno; `a->stats` is always filled. */
int lkl_bridge_ctl(void *td, struct lkl_ctl_bridge_args *a);
void lkl_bridge_stats_get(struct lkl_bridge_stats *out);
#if LKL_MM_DIAG
#define LKL_BRIDGE_DIAG_CONNS 64u
struct lkl_bridge_recv_diag {
    lkl_u64 calls, messages, fds, shm, inert, relay, rejected;
};
struct lkl_bridge_conn_diag {
    lkl_u32 live, gen, ep;
    struct lkl_bridge_recv_diag recv;
};
void lkl_bridge_recv_diag_snapshot(struct lkl_bridge_recv_diag *out);
void lkl_bridge_conn_diag_snapshot(unsigned index, struct lkl_bridge_conn_diag *out);
#endif
/* The bridge's op table entry (what Linux calls). */
int lkl_bridge_call(int operation, struct lkl_bridge_request *request);

/* FreeBSD errnos the ctl op returns (the core ABI names only a few). */
#define LKL_ENOENT 2
#define LKL_EIO    5
#define LKL_EBADF  9
#define LKL_EEXIST 17
#define LKL_ENOSPC 28

/* Linux errnos (guest ABI) beyond core/net/net_xlate.h's table; include net_xlate.h first. */
#ifndef LX_ENOENT
#define LX_ENOENT 2
#define LX_ENOSYS 38
#endif
#ifndef LX_ENODEV
#define LX_ENODEV 19
#endif

#endif
