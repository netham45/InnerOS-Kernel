/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef VIRTGPU_GEMKIND_H
#define VIRTGPU_GEMKIND_H

/*
 * What the guest's pinned virtio-gpu memory is.  Every shmem-backed virtio-gpu GEM object has its pages allocated up front, pinned for the object's life (drm_gem_get_pages marks the
 * mapping unevictable: it is the guest's "Unevictable" in /proc/meminfo, and the host's gpud backing_live) because the host reads and writes them in place.  This header only counts: the
 * objects by kind, and for the kinds whose pages the host touches only through explicit transfers (3D and non-dumb 2D resources) how much of it was never the target of a
 * TRANSFER_TO_HOST / TRANSFER_FROM_HOST ("cold": a GPU-only render target or texture whose guest copy nothing has read or written through the device).  Relaxed atomics, slow paths only.
 * Host-tested by tests/virtgpu_gemkind_host.c (plain C with stand-in atomics); the kernel includes it from virtgpu_drv.h after linux/atomic.h and linux/bitops.h.
 */

enum virtio_gpu_gem_kind {
	VGK_BLOB,	/* guest blob (Venus shmem: command streams, reply pools, rings, host-visible staging): the host reads the pages directly, never "cold" */
	VGK_VIRGL,	/* 3D (virgl) resource: guest backing used by transfers only */
	VGK_RES2D,	/* non-dumb 2D resource: same */
	VGK_DUMB,	/* dumb buffer (scanout, software rendering): written by the CPU and shown from guest memory, never "cold" */
	VGK_N
};

#define VGK_BIG_BYTES	(1ULL << 20)	/* "big": at least 1 MiB, the render targets and large textures */
#define VGK_F_XFER	0		/* bit in virtio_gpu_object.gk_flags: transferred at least once, or a kind that never counts as cold */
#define VGK_F_LAZY	1		/* bit in virtio_gpu_object.gk_flags: no guest pages and no ATTACH_BACKING yet (lazy attach, below) */

struct virtio_gpu_gem_kinds {
	atomic_t live[VGK_N];
	atomic64_t bytes[VGK_N], big_bytes[VGK_N];
	atomic_t cold_live[VGK_N];
	atomic64_t cold_bytes[VGK_N], cold_big_bytes[VGK_N];
	atomic_t unbacked_live[VGK_N];		/* live objects with no guest pages yet (lazy attach): in live/bytes above, NOT in the guest's Unevictable */
	atomic64_t unbacked_bytes[VGK_N];
};

static inline enum virtio_gpu_gem_kind virtio_gpu_gem_kind_of(bool blob, bool dumb, bool virgl)
{
	if (blob)
		return VGK_BLOB;
	if (dumb)
		return VGK_DUMB;
	return virgl ? VGK_VIRGL : VGK_RES2D;
}

static inline bool virtio_gpu_gem_kind_can_be_cold(enum virtio_gpu_gem_kind kind)
{
	return kind == VGK_VIRGL || kind == VGK_RES2D;
}

static inline void virtio_gpu_gem_kind_add(struct virtio_gpu_gem_kinds *k, enum virtio_gpu_gem_kind kind, u64 size, unsigned long *flags)
{
	bool big = size >= VGK_BIG_BYTES;

	atomic_inc(&k->live[kind]);
	atomic64_add(size, &k->bytes[kind]);
	if (big)
		atomic64_add(size, &k->big_bytes[kind]);
	if (!virtio_gpu_gem_kind_can_be_cold(kind)) {
		set_bit(VGK_F_XFER, flags);
		return;
	}
	atomic_inc(&k->cold_live[kind]);
	atomic64_add(size, &k->cold_bytes[kind]);
	if (big)
		atomic64_add(size, &k->cold_big_bytes[kind]);
}

/* The object's pages were the source or target of a transfer: it stops being cold (the first one only). */
static inline void virtio_gpu_gem_kind_xfer(struct virtio_gpu_gem_kinds *k, enum virtio_gpu_gem_kind kind, u64 size, unsigned long *flags)
{
	if (test_and_set_bit(VGK_F_XFER, flags))
		return;
	atomic_dec(&k->cold_live[kind]);
	atomic64_sub(size, &k->cold_bytes[kind]);
	if (size >= VGK_BIG_BYTES)
		atomic64_sub(size, &k->cold_big_bytes[kind]);
}

static inline void virtio_gpu_gem_kind_remove(struct virtio_gpu_gem_kinds *k, enum virtio_gpu_gem_kind kind, u64 size, unsigned long *flags)
{
	atomic_dec(&k->live[kind]);
	atomic64_sub(size, &k->bytes[kind]);
	if (test_bit(VGK_F_LAZY, flags)) {		/* freed while it never had pages */
		atomic_dec(&k->unbacked_live[kind]);
		atomic64_sub(size, &k->unbacked_bytes[kind]);
	}
	if (size >= VGK_BIG_BYTES)
		atomic64_sub(size, &k->big_bytes[kind]);
	if (!test_bit(VGK_F_XFER, flags)) {
		atomic_dec(&k->cold_live[kind]);
		atomic64_sub(size, &k->cold_bytes[kind]);
		if (size >= VGK_BIG_BYTES)
			atomic64_sub(size, &k->cold_big_bytes[kind]);
	}
}

/*
 * Lazy backing (virtgpu_object.c): a 3D resource is created with no guest pages and no ATTACH_BACKING; the first thing that needs the pages (a transfer, mmap, vmap, the dma-buf pin, a scanout bind)
 * allocates and attaches them.  VGK_F_LAZY is set from creation until then.  The object is counted in live/bytes either way (the object exists) and in unbacked_* while it holds no pages, so the
 * guest's Unevictable (and the host's backing_live) is bytes - unbacked_bytes.
 */
/*
 * Which 3D resources may be lazy.  The renderer reads and writes a resource's guest pages by itself for some commands in the command stream, with nothing in the ioctl path to say so: virglrenderer's
 * COPY_TRANSFER3D needs the guest staging buffer's iov ("check_copy_transfer3d_handles": no iov -> VIRGL_ERROR_CTX_ILLEGAL_RESOURCE, and four refusals in a row quarantine the whole context) and
 * GET_MEMORY_INFO writes into a buffer's iov.  A staging or query buffer is never transferred or mapped by an ioctl before the stream that uses it, so it would have no backing at that moment (the first
 * lazy build quarantined the desktop's GL context at 270 s).  So only what the guest never touches and the host fills is lazy: a texture (target != PIPE_BUFFER) that is a render target or a depth/stencil
 * surface, and not a scanout, shared, staging or cursor resource.  Everything else keeps its pages and ATTACH_BACKING at creation, as before.  Values are VIRGL_BIND_* (= PIPE_BIND_*).
 */
#define VGK_BIND_DEPTH_STENCIL	(1u << 0)
#define VGK_BIND_RENDER_TARGET	(1u << 1)
#define VGK_BIND_SCANOUT	(1u << 18)
#define VGK_BIND_STAGING	(1u << 19)
#define VGK_BIND_SHARED		(1u << 20)
#define VGK_BIND_CURSOR		(1u << 22)
static inline bool virtio_gpu_gem_kind_may_be_lazy(bool virgl, bool blob, bool dumb, u32 target, u32 bind)
{
	if (!virgl || blob || dumb || target == 0)		/* target 0 is PIPE_BUFFER */
		return false;
	if (bind & (VGK_BIND_SCANOUT | VGK_BIND_STAGING | VGK_BIND_SHARED | VGK_BIND_CURSOR))
		return false;
	return (bind & (VGK_BIND_DEPTH_STENCIL | VGK_BIND_RENDER_TARGET)) != 0;
}

static inline void virtio_gpu_gem_kind_lazy(struct virtio_gpu_gem_kinds *k, enum virtio_gpu_gem_kind kind, u64 size, unsigned long *flags)
{
	if (test_and_set_bit(VGK_F_LAZY, flags))
		return;
	atomic_inc(&k->unbacked_live[kind]);
	atomic64_add(size, &k->unbacked_bytes[kind]);
}

static inline bool virtio_gpu_gem_kind_is_lazy(const unsigned long *flags)
{
	return test_bit(VGK_F_LAZY, flags);
}

/* The pages are allocated and attached (the first caller only). */
static inline void virtio_gpu_gem_kind_backed(struct virtio_gpu_gem_kinds *k, enum virtio_gpu_gem_kind kind, u64 size, unsigned long *flags)
{
	if (!test_and_clear_bit(VGK_F_LAZY, flags))
		return;
	atomic_dec(&k->unbacked_live[kind]);
	atomic64_sub(size, &k->unbacked_bytes[kind]);
}


#define VGK_KIB(v)	((long long)(v) >> 10)

/* "ps5: vgpu kinds": per kind n/KiB/big-KiB of the live objects, then the cold ones (3D and 2D resources never transferred) in the same form, then the ones that hold no guest pages yet (lazy attach).
 * About 210 bytes, 401 at the very most (every counter at its widest). */
static inline int virtio_gpu_gem_kinds_line(struct virtio_gpu_gem_kinds *k, char *buf, size_t len)
{
#define VGK_F(kind) atomic_read(&k->live[kind]), VGK_KIB(atomic64_read(&k->bytes[kind])), VGK_KIB(atomic64_read(&k->big_bytes[kind]))
#define VGK_C(kind) atomic_read(&k->cold_live[kind]), VGK_KIB(atomic64_read(&k->cold_bytes[kind])), VGK_KIB(atomic64_read(&k->cold_big_bytes[kind]))
#define VGK_U(kind) atomic_read(&k->unbacked_live[kind]), VGK_KIB(atomic64_read(&k->unbacked_bytes[kind]))
	return snprintf(buf, len, "ps5: vgpu kinds n/KiB/bigKiB blob=%d/%lld/%lld virgl=%d/%lld/%lld res2d=%d/%lld/%lld dumb=%d/%lld/%lld cold virgl=%d/%lld/%lld res2d=%d/%lld/%lld unbacked virgl=%d/%lld",
			VGK_F(VGK_BLOB), VGK_F(VGK_VIRGL), VGK_F(VGK_RES2D), VGK_F(VGK_DUMB), VGK_C(VGK_VIRGL), VGK_C(VGK_RES2D), VGK_U(VGK_VIRGL));
#undef VGK_F
#undef VGK_C
#undef VGK_U
}

#endif
