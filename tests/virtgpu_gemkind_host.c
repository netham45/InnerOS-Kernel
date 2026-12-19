/* Host-only test of the guest's virtio-gpu GEM kind accounting (kernel/drivers/gpu/drm/virtio/virtgpu_gemkind.h), with stand-ins for the kernel atomics and bit operations.
 * cc -std=c11 -Wall -Wextra -Werror tests/virtgpu_gemkind_host.c -o virtgpu-gemkind && ./virtgpu-gemkind */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t u64;
typedef uint32_t u32;
typedef struct { int v; } atomic_t;
typedef struct { long long v; } atomic64_t;
static inline void atomic_inc(atomic_t *a) { a->v++; }
static inline void atomic_dec(atomic_t *a) { a->v--; }
static inline int atomic_read(const atomic_t *a) { return a->v; }
static inline void atomic64_add(long long n, atomic64_t *a) { a->v += n; }
static inline void atomic64_sub(long long n, atomic64_t *a) { a->v -= n; }
static inline long long atomic64_read(const atomic64_t *a) { return a->v; }
static inline void set_bit(int nr, unsigned long *w) { *w |= 1ul << nr; }
static inline bool test_bit(int nr, const unsigned long *w) { return (*w >> nr) & 1ul; }
static inline bool test_and_set_bit(int nr, unsigned long *w) { bool old = test_bit(nr, w); set_bit(nr, w); return old; }
static inline bool test_and_clear_bit(int nr, unsigned long *w) { bool old = test_bit(nr, w); *w &= ~(1ul << nr); return old; }

#include "../kernel/drivers/gpu/drm/virtio/virtgpu_gemkind.h"

struct obj { enum virtio_gpu_gem_kind kind; u64 size; unsigned long flags; };

static struct virtio_gpu_gem_kinds K;

static void create(struct obj *o, bool blob, bool dumb, bool virgl, u64 size)
{
	o->kind = virtio_gpu_gem_kind_of(blob, dumb, virgl);
	o->size = size;
	o->flags = 0;
	virtio_gpu_gem_kind_add(&K, o->kind, size, &o->flags);
}
static void xfer(struct obj *o) { virtio_gpu_gem_kind_xfer(&K, o->kind, o->size, &o->flags); }
static void destroy(struct obj *o) { virtio_gpu_gem_kind_remove(&K, o->kind, o->size, &o->flags); }
/* a 3D resource created the lazy way (virtgpu_object.c): counted like any virgl object, plus unbacked until its pages exist */
static void create_lazy(struct obj *o, u64 size)
{
	create(o, false, false, true, size);
	virtio_gpu_gem_kind_lazy(&K, o->kind, size, &o->flags);
}
static void backed(struct obj *o) { virtio_gpu_gem_kind_backed(&K, o->kind, o->size, &o->flags); }

#define LIVE(kind, n, kib) do { assert(atomic_read(&K.live[kind]) == (n)); assert(atomic64_read(&K.bytes[kind]) == (long long)(kib) * 1024); } while (0)
#define BIG(kind, kib) assert(atomic64_read(&K.big_bytes[kind]) == (long long)(kib) * 1024)
#define COLD(kind, n, kib, bigkib) do { assert(atomic_read(&K.cold_live[kind]) == (n)); assert(atomic64_read(&K.cold_bytes[kind]) == (long long)(kib) * 1024); \
	assert(atomic64_read(&K.cold_big_bytes[kind]) == (long long)(bigkib) * 1024); } while (0)
#define UNBACKED(kind, n, kib) do { assert(atomic_read(&K.unbacked_live[kind]) == (n)); assert(atomic64_read(&K.unbacked_bytes[kind]) == (long long)(kib) * 1024); } while (0)

int main(void)
{
	struct obj blob, rt, tex, small, q2d, dumb, big_blob;
	char line[320];
	struct obj l1, l2, l3;

	/* classification: blob wins, then dumb, then virgl vs plain 2D */
	assert(virtio_gpu_gem_kind_of(true, true, true) == VGK_BLOB);
	assert(virtio_gpu_gem_kind_of(false, true, true) == VGK_DUMB);
	assert(virtio_gpu_gem_kind_of(false, false, true) == VGK_VIRGL);
	assert(virtio_gpu_gem_kind_of(false, false, false) == VGK_RES2D);
	assert(!virtio_gpu_gem_kind_can_be_cold(VGK_BLOB) && !virtio_gpu_gem_kind_can_be_cold(VGK_DUMB));
	assert(virtio_gpu_gem_kind_can_be_cold(VGK_VIRGL) && virtio_gpu_gem_kind_can_be_cold(VGK_RES2D));

	create(&blob, true, false, false, 8ull << 20);		/* a Venus command-stream pool */
	create(&big_blob, true, false, false, 4096);
	create(&rt, false, false, true, 32ull << 20);		/* a 4K render target, never transferred */
	create(&tex, false, false, true, 2ull << 20);		/* a texture, uploaded once */
	create(&small, false, false, true, 64ull << 10);	/* a small buffer */
	create(&q2d, false, false, false, 1ull << 20);		/* exactly 1 MiB is big */
	create(&dumb, false, true, false, 32ull << 20);

	LIVE(VGK_BLOB, 2, 8192 + 4); BIG(VGK_BLOB, 8192);
	LIVE(VGK_VIRGL, 3, 32768 + 2048 + 64); BIG(VGK_VIRGL, 32768 + 2048);
	LIVE(VGK_RES2D, 1, 1024); BIG(VGK_RES2D, 1024);
	LIVE(VGK_DUMB, 1, 32768); BIG(VGK_DUMB, 32768);
	/* blob and dumb are never cold; the three virgl and the 2D one start cold */
	COLD(VGK_BLOB, 0, 0, 0);
	COLD(VGK_DUMB, 0, 0, 0);
	COLD(VGK_VIRGL, 3, 32768 + 2048 + 64, 32768 + 2048);
	COLD(VGK_RES2D, 1, 1024, 1024);

	xfer(&tex);
	COLD(VGK_VIRGL, 2, 32768 + 64, 32768);
	xfer(&tex);					/* a second transfer changes nothing */
	COLD(VGK_VIRGL, 2, 32768 + 64, 32768);
	xfer(&small);
	COLD(VGK_VIRGL, 1, 32768, 32768);
	xfer(&blob);					/* a blob is already "transferred": no cold to remove */
	xfer(&dumb);
	COLD(VGK_BLOB, 0, 0, 0);
	COLD(VGK_DUMB, 0, 0, 0);
	LIVE(VGK_VIRGL, 3, 32768 + 2048 + 64);		/* a transfer never changes the live totals */

	/* the line (KiB, big KiB) */
	assert(virtio_gpu_gem_kinds_line(&K, line, sizeof(line)) < (int)sizeof(line));
	assert(!strcmp(line, "ps5: vgpu kinds n/KiB/bigKiB blob=2/8196/8192 virgl=3/34880/34816 res2d=1/1024/1024 dumb=1/32768/32768 cold virgl=1/32768/32768 res2d=1/1024/1024 unbacked virgl=0/0"));

	/* freeing: a transferred object takes nothing from the cold totals, a cold one takes its share */
	destroy(&tex);
	COLD(VGK_VIRGL, 1, 32768, 32768);
	LIVE(VGK_VIRGL, 2, 32768 + 64);
	destroy(&rt);
	COLD(VGK_VIRGL, 0, 0, 0);
	LIVE(VGK_VIRGL, 1, 64); BIG(VGK_VIRGL, 0);
	destroy(&small);
	destroy(&q2d);
	COLD(VGK_RES2D, 0, 0, 0);
	destroy(&blob);
	destroy(&big_blob);
	destroy(&dumb);
	for (int k = 0; k < VGK_N; k++) {
		LIVE(k, 0, 0);
		BIG(k, 0);
		COLD(k, 0, 0, 0);
	}

	/* a cold object destroyed without ever being transferred, then the totals are zero again */
	create(&rt, false, false, true, 16ull << 20);
	destroy(&rt);
	for (int k = 0; k < VGK_N; k++) {
		LIVE(k, 0, 0);
		COLD(k, 0, 0, 0);
	}

	/* lazy attach: the object is live and cold from the start and unbacked until something backs it; backing is idempotent; freeing a lazy object takes its unbacked share with it */
	create_lazy(&l1, 32ull << 20);			/* a render target nothing ever touches from the guest */
	create_lazy(&l2, 2ull << 20);			/* a texture that is transferred later */
	create(&l3, false, false, true, 64ull << 10);	/* an eager one (a created-with-pages object) next to them */
	assert(virtio_gpu_gem_kind_is_lazy(&l1.flags) && virtio_gpu_gem_kind_is_lazy(&l2.flags) && !virtio_gpu_gem_kind_is_lazy(&l3.flags));
	LIVE(VGK_VIRGL, 3, 32768 + 2048 + 64);
	COLD(VGK_VIRGL, 3, 32768 + 2048 + 64, 32768 + 2048);
	UNBACKED(VGK_VIRGL, 2, 32768 + 2048);
	virtio_gpu_gem_kind_lazy(&K, l1.kind, l1.size, &l1.flags);		/* marking an already lazy object again changes nothing */
	UNBACKED(VGK_VIRGL, 2, 32768 + 2048);
	UNBACKED(VGK_BLOB, 0, 0); UNBACKED(VGK_RES2D, 0, 0); UNBACKED(VGK_DUMB, 0, 0);
	assert(virtio_gpu_gem_kinds_line(&K, line, sizeof(line)) < (int)sizeof(line));
	assert(!strcmp(line, "ps5: vgpu kinds n/KiB/bigKiB blob=0/0/0 virgl=3/34880/34816 res2d=0/0/0 dumb=0/0/0 cold virgl=3/34880/34816 res2d=0/0/0 unbacked virgl=2/34816"));
	backed(&l2);					/* its transfer ioctl backs it first ... */
	UNBACKED(VGK_VIRGL, 1, 32768);
	backed(&l2);					/* ... and a second caller finds it backed: no change */
	UNBACKED(VGK_VIRGL, 1, 32768);
	assert(!virtio_gpu_gem_kind_is_lazy(&l2.flags));
	xfer(&l2);					/* ... then the transfer: it is no longer cold, still live and backed */
	COLD(VGK_VIRGL, 2, 32768 + 64, 32768);
	LIVE(VGK_VIRGL, 3, 32768 + 2048 + 64);
	UNBACKED(VGK_VIRGL, 1, 32768);
	destroy(&l1);					/* freed while it never had pages */
	UNBACKED(VGK_VIRGL, 0, 0);
	COLD(VGK_VIRGL, 1, 64, 0);
	LIVE(VGK_VIRGL, 2, 2048 + 64);
	destroy(&l2);					/* a backed, transferred one: nothing unbacked to take */
	destroy(&l3);
	for (int k = 0; k < VGK_N; k++) {
		LIVE(k, 0, 0);
		BIG(k, 0);
		COLD(k, 0, 0, 0);
		UNBACKED(k, 0, 0);
	}
	/* a backed-then-freed one and a freed-before-backed one both end at zero (a bad flag would leave the counter negative) */
	create_lazy(&l1, 4ull << 20);
	backed(&l1);
	destroy(&l1);
	create_lazy(&l2, 4ull << 20);
	destroy(&l2);
	for (int k = 0; k < VGK_N; k++)
		UNBACKED(k, 0, 0);
	/* eligibility: only a GPU-filled texture is lazy.  A buffer (staging for COPY_TRANSFER3D, GET_MEMORY_INFO's target) needs its iov in the renderer at the moment of the command stream: the first lazy build
	 * refused those with ILLEGAL_RESOURCE and the renderer quarantined the desktop's GL context.  Values are VIRGL_BIND_*. */
	{
		const u32 RT = 1u << 1, DS = 1u << 0, SV = 1u << 3, SCAN = 1u << 18, STG = 1u << 19, SHR = 1u << 20, CUR = 1u << 22, VB = 1u << 4;

		assert(virtio_gpu_gem_kind_may_be_lazy(true, false, false, 2, RT));			/* a render target texture */
		assert(virtio_gpu_gem_kind_may_be_lazy(true, false, false, 2, RT | SV));
		assert(virtio_gpu_gem_kind_may_be_lazy(true, false, false, 2, DS));			/* a depth surface */
		assert(!virtio_gpu_gem_kind_may_be_lazy(true, false, false, 0, RT));			/* PIPE_BUFFER never */
		assert(!virtio_gpu_gem_kind_may_be_lazy(true, false, false, 0, 0));			/* a staging / query buffer */
		assert(!virtio_gpu_gem_kind_may_be_lazy(true, false, false, 0, VB));
		assert(!virtio_gpu_gem_kind_may_be_lazy(true, false, false, 2, 0));			/* a texture nothing renders into */
		assert(!virtio_gpu_gem_kind_may_be_lazy(true, false, false, 2, SV));
		assert(!virtio_gpu_gem_kind_may_be_lazy(true, false, false, 2, RT | SCAN));		/* scanout, shared, staging, cursor keep their pages */
		assert(!virtio_gpu_gem_kind_may_be_lazy(true, false, false, 2, RT | SHR));
		assert(!virtio_gpu_gem_kind_may_be_lazy(true, false, false, 2, RT | STG));
		assert(!virtio_gpu_gem_kind_may_be_lazy(true, false, false, 2, RT | CUR));
		assert(!virtio_gpu_gem_kind_may_be_lazy(false, false, false, 2, RT));			/* 2D */
		assert(!virtio_gpu_gem_kind_may_be_lazy(true, true, false, 2, RT));			/* blob */
		assert(!virtio_gpu_gem_kind_may_be_lazy(true, false, true, 2, RT));			/* dumb */
	}
	printf("virtgpu-gemkind: ok\n");
	return 0;
}
