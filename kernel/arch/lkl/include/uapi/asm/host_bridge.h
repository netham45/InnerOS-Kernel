/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * host_bridge.h - the contract between the Linux-side bridge (arch/lkl/kernel/bridge.c) and the FreeBSD-side bridge service (core/bridge).
 *
 * A bridge ENDPOINT is a path-named AF_UNIX stream listener that the Linux side owns, plus the name of a socket in a FreeBSD directory the
 * core holds a descriptor for.  Each connection a Linux client makes to the listener is paired with one native AF_UNIX connection to that
 * FreeBSD-side name; the Linux side relays bytes (and, from the shared-memory phase on, descriptors) between the two sockets without
 * parsing them.  Linux owns every descriptor a guest process can see; the native sockets live only in the core's process.
 *
 * Calls are synchronous and cheap: the core never sleeps on a native socket on behalf of the caller (every native I/O is nonblocking).
 * Results are Linux errnos, negated.  Readiness is announced by the data irq: the Linux handler wakes every relay thread, which retries its
 * nonblocking call, so no per-connection state crosses the interface except the conn handle.
 */
#ifndef _ASM_UAPI_LKL_HOST_BRIDGE_H
#define _ASM_UAPI_LKL_HOST_BRIDGE_H

#define LKL_BRIDGE_PATH_MAX	108	/* guest path / FreeBSD-side name, including the NUL (sun_path is 104 on FreeBSD, 108 on Linux) */
#define LKL_BRIDGE_MAX_EP	8
#define LKL_BRIDGE_MAX_RIGHTS	16	/* descriptors per message, each direction */

enum lkl_bridge_irq_kind {
	LKL_BRIDGE_IRQ_DATA = 0,	/* a native socket became readable/writable/closed */
	LKL_BRIDGE_IRQ_CONFIG = 1,	/* the endpoint table changed */
	LKL_BRIDGE_IRQ_CALL = 2,	/* a call answered LKL_BRIDGE_PENDING has finished: not socket readiness */
};

enum lkl_bridge_operation {
	LKL_BRIDGE_OP_REGISTER_IRQ = 1,	/* flags = lkl_bridge_irq_kind, irq = the Linux irq number */
	LKL_BRIDGE_OP_EP_VERSION,	/* returns the endpoint table generation (>= 1) */
	LKL_BRIDGE_OP_EP_GET,		/* index in handle; fills id (result_handle), kind, mode, gid, max_conn, path; -ENOENT: no such slot */
	LKL_BRIDGE_OP_OPEN,		/* handle = endpoint id; result_handle = conn handle; -ENOENT/-ECONNREFUSED: FreeBSD-side server absent */
	LKL_BRIDGE_OP_SEND,		/* buffer,length -> bytes taken (>0), -EAGAIN (full), -EPIPE (peer gone) */
	LKL_BRIDGE_OP_RECV,		/* buffer,length -> bytes (>0), 0 = orderly EOF, -EAGAIN, -ECONNRESET */
	LKL_BRIDGE_OP_SHUTDOWN,		/* how: 1 = SHUT_WR */
	LKL_BRIDGE_OP_CLOSE,		/* releases the native socket and the handle */
	LKL_BRIDGE_OP_WIN_RELEASE,	/* handle = window slot: unmap the shared-memory object (Linux removed every mapping first) */
	LKL_BRIDGE_OP_WIN_REVOKE,	/* handle = window slot: stop resolving it for the projection; it stays mapped until released */
	LKL_BRIDGE_OP_OBJ_CREATE,	/* a new empty FreeBSD shared-memory object for a memfd: result_handle = object handle; -ENOSYS: not available, -ENOSPC */
	LKL_BRIDGE_OP_OBJ_RESIZE,	/* handle = object, length = bytes: grow the object (never shrinks); -ENOMEM/-EFBIG/-EIO */
	LKL_BRIDGE_OP_OBJ_MAP,		/* handle = object, offset/length = a page-aligned range of at most one chunk: map it; result_handle = slot, address = kernel address */
	LKL_BRIDGE_OP_OBJ_RELEASE,	/* handle = object: no new chunk or export; its file goes with the last chunk slot (released with WIN_RELEASE) */
	LKL_BRIDGE_OP_RELAY_OPEN,	/* handle = conn handle, flags = LKL_BRIDGE_RELAY_DIR_*: a native socketpair for a Linux pipe end; result_handle = relay handle; -EMFILE: relay limit, -ENOSYS: no relay imports */
	LKL_BRIDGE_OP_RELAY_READ,	/* handle = relay, buffer,length (<= 16 KiB) -> bytes (>0), 0 = EOF (the server closed its end), -EAGAIN (nothing yet: wait for the data irq), -ECONNRESET (parent connection gone), -EBADF */
	LKL_BRIDGE_OP_RELAY_WRITE,	/* handle = relay, buffer,length (<= 16 KiB) -> bytes taken (>0), -EAGAIN (full: retry in a few ms, there is no readiness irq), -EPIPE (reader gone), -ECONNRESET, -EBADF */
	LKL_BRIDGE_OP_RELAY_CLOSE,	/* handle = relay: close the native descriptor and the handle (idempotent for a relay whose connection is gone) */
	LKL_BRIDGE_OP_POOL_STAT,	/* flags = LKL_BRIDGE_POOL_STAT_*, length = the amount to add to that counter (the guest batches); no handle: -EINVAL for an unknown kind, -ENODEV when the core is down */
	LKL_BRIDGE_OP_WIN_KADDR,	/* offset = the Linux-visible address of one page of a LIVE window slot (page aligned; for the virtio-gpu host-visible region: region base + offset), flags = the access Linux wants (bit0 read, bit1 write; execute is refused): address = the page's KERNEL address, valid while Linux keeps the slot's mapping (the caller holds the mmap_lock of a VMA over it); -ENODEV unknown/retired/revoked slot or core down, -EACCES write to a read-only object, -EINVAL bad access */
	LKL_BRIDGE_OP_CALL_POLL,	/* pending = the record of a call that answered LKL_BRIDGE_PENDING: its result and out fields, or LKL_BRIDGE_PENDING again */
};

/*
 * The socket operations, OBJ_CREATE and OBJ_RESIZE run on the core's bridge thread, which may sleep for host memory.  A caller that set `async` gets
 * LKL_BRIDGE_PENDING when the thread has not answered at once; it must then wait WITHOUT holding a CPU (the data irq is raised when it answers) and
 * CALL_POLL until another value comes back.  The request's buffer must stay allocated until then; rights and the other fields are copied.
 * No operation sleeps for host memory on the calling thread: OBJ_MAP answers -EAGAIN instead.
 */
#define LKL_BRIDGE_PENDING	(-529)	/* -EIOCBQUEUED */

/* Descriptors travel with data: SEND carries rights (the first byte of the chunk), RECV returns them (the first byte of the returned chunk). */
enum lkl_bridge_right_kind {
	LKL_BRIDGE_RIGHT_SHM = 1,	/* FreeBSD shared-memory object, as a window slot */
	LKL_BRIDGE_RIGHT_OBJ = 2,	/* SEND only: a memfd's FreeBSD shared-memory object (handle = object handle) */
	LKL_BRIDGE_RIGHT_INERT = 3,	/* RECV only: the server's descriptor had nothing to share (/dev/null, e.g. wl_keyboard.keymap NO_KEYMAP); Linux receives its own /dev/null */
	LKL_BRIDGE_RIGHT_RELAY = 4,	/* a pipe end relayed as bytes: SEND: handle = the relay RELAY_OPEN made for a Linux pipe end; RECV: handle = the relay of a FreeBSD pipe write end the server sent */
	LKL_BRIDGE_RIGHT_GPU = 5,	/* SEND only (S2, linux-dmabuf): a dma-buf of a host-3D virtio-gpu blob; handle = its virtio resource id.  The core sends the FreeBSD shared-memory object behind the blob (lkl_gpu_blob_export) */
};

/* struct lkl_bridge_right.flags and RELAY_OPEN's request flags for LKL_BRIDGE_RIGHT_RELAY: which way the bytes flow. */
enum lkl_bridge_relay_dir {
	LKL_BRIDGE_RELAY_DIR_TO_GUEST = 1,	/* server -> guest: the guest relay thread RELAY_READs and writes the Linux pipe (the guest sent a pipe WRITE end) */
	LKL_BRIDGE_RELAY_DIR_TO_SERVER = 2,	/* guest -> server: the guest relay thread reads the Linux pipe and RELAY_WRITEs (a guest pipe READ end, or the server's pipe write end) */
};

/* LKL_BRIDGE_OP_POOL_STAT counters: the guest-side regular-file pools (a wl_shm pool the client backs with a regular file is shadowed by a hostshm memfd). */
enum lkl_bridge_pool_stat {
	LKL_BRIDGE_POOL_STAT_OPENED = 1,	/* pools made (a shadow memfd over a regular file the guest sent) */
	LKL_BRIDGE_POOL_STAT_RELEASED = 2,	/* pools dropped: the guest closed every descriptor and mapping of the file, or the connection ended */
	LKL_BRIDGE_POOL_STAT_REFUSED = 3,	/* a descriptor the pool right could not carry (limit, not regular, not readable, shadow failure; the connection is reset), or a pool whose file outgrew a limit (no reset: it stops being refreshed; a failed refresh resets): also counted in rights_rejected */
	LKL_BRIDGE_POOL_STAT_BYTES = 4,		/* bytes copied from source files into shadows */
	LKL_BRIDGE_POOL_STAT_SYNCS = 5,		/* syncs that copied (initial syncs included) */
	LKL_BRIDGE_POOL_STAT_SKIPPED = 6,	/* syncs skipped: no writable shared mapping and size/mtime/ctime unchanged */
};

struct lkl_bridge_right {
	unsigned int kind;		/* LKL_BRIDGE_RIGHT_* */
	unsigned int flags;		/* RECV: bit0 = read-only object; RELAY: LKL_BRIDGE_RELAY_DIR_* */
	unsigned long handle;		/* window slot id; RELAY: relay handle */
	unsigned long address;		/* RECV: kernel address of the slot's first page (the PFN base << 12) */
	unsigned long length;		/* RECV: object size rounded to pages */
};

/* The virtio-gpu host-visible region (core/dev/lkl_dev.h LKL_GPU_REGION_BASE): Linux's driver maps blobs at region_base + offset with io_remap_pfn_range; those PFNs have no
 * struct page and the core resolves them through its window table (the same projection path as a hostshm file).  The region is at most 2^40 bytes. */
#ifndef LKL_GPU_REGION_BASE
#define LKL_GPU_REGION_BASE 0x0000700000000000ULL
#endif
#define LKL_GPU_REGION_SPAN	0x0000010000000000ULL

#define LKL_BRIDGE_EP_F_NO_MEMFD	1	/* EP_GET flags: this endpoint does not share memfds with FreeBSD (equals LKL_BRIDGE_F_NO_MEMFD) */
#define LKL_BRIDGE_KIND_STREAM	1	/* AF_UNIX SOCK_STREAM, bytes plus descriptors */

struct lkl_bridge_request {
	unsigned long handle;
	unsigned long result_handle;
	int irq;
	unsigned int flags;
	unsigned int kind;
	unsigned int mode;		/* EP_GET: permission bits of the guest socket file */
	unsigned int gid;		/* EP_GET: group of the guest socket file */
	unsigned int uid;		/* EP_GET: owner of the guest socket file */
	unsigned int max_conn;		/* EP_GET: simultaneous connections the Linux side may hold open */
	unsigned int how;
	char path[LKL_BRIDGE_PATH_MAX];	/* EP_GET: guest path */
	void *buffer;
	unsigned long length;
	struct lkl_bridge_right *rights;	/* SEND: rights to deliver with the first byte; RECV: room for LKL_BRIDGE_MAX_RIGHTS entries */
	unsigned int nrights;			/* SEND: count; RECV: out, count returned */
	unsigned long offset;			/* OBJ_MAP: byte offset into the object */
	unsigned long address;			/* OBJ_MAP: out, the kernel address of the mapped chunk */
	unsigned int async;			/* the caller takes LKL_BRIDGE_PENDING and polls */
	unsigned long pending;			/* LKL_BRIDGE_PENDING: out, the core's record for CALL_POLL */
};

struct lkl_bridge_ops {
	int (*call)(int operation, struct lkl_bridge_request *request);
};

/* Linux exports; the core registers its table before lkl_start_kernel and clears it (NULL) at teardown. */
int lkl_bridge_register_ops(const struct lkl_bridge_ops *ops);

#endif
