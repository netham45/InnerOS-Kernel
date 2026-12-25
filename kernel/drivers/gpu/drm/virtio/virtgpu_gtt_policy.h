/* SPDX-License-Identifier: GPL-2.0 */
#ifndef VIRTGPU_GTT_POLICY_H
#define VIRTGPU_GTT_POLICY_H

/*
 * The decisions of the guest-page GPU allocator (virtgpu_gtt.c) that need no kernel: the limits and who may take what, which device answers free pages and
 * which keep them, and how a buffer's blocks become mem entries.  Host-tested by tests/virtgpu_gtt_host.c (plain C with stand-ins); the kernel includes it from
 * virtgpu_gtt.c after linux/types.h, linux/errno.h, linux/pfn.h and linux/virtio_gpu.h.
 */

/*
 * What virgl contexts and the device's pool chunks are guaranteed (user decision): desktop GL measured peak 1569 MiB, 96 of it the compositor's screen buffers,
 * which have areas of their own now (virtgpu_contig.c): kept at 1472 with its ready blocks, plus the game's driver internals (pool chunks: gpud's game driver objects, 479 MiB measured, and the 416 MiB its host heap gave up), kept at 992.
 */
#define VGTT_DESKTOP_GL		(1472ULL << 20)
#define VGTT_RESERVE		(VGTT_DESKTOP_GL + (992ULL << 20))
#define VGTT_MAX_PIECES		24576
#define VGTT_DESKTOP_PIECES	2048		/* of those, kept for virgl contexts and pool chunks */
#define VGTT_ENTRY_MAX		(1ULL << 30)	/* the longest run one mem entry carries */

enum vgtt_class {
	VGTT_GAME,	/* Venus device memory: inside the game heap */
	VGTT_DESKTOP,	/* virgl contexts and Venus rings / reply memory: inside the reserve, beyond it whatever of the GPU total is free */
	VGTT_POOL,	/* the device's pool chunks: the same */
	VGTT_SCREENS,	/* screen buffers in their own areas, which are not part of the GPU total, and the compositor's wherever they are */
	VGTT_CLASSES
};

/*
 * The GPU total is the movable zone the core sized (programs keep min(2560 MiB, T/2)) less the screen buffers' areas.  The reserve is VGTT_RESERVE, or half the GPU total on a guest too
 * small for it (the game keeps the other half); OpenGL is told the desktop's share of it.  The game heap is the GPU total less the reserve, fixed at probe.  Venus
 * memory stays inside the game heap and never takes the unused part of the reserve (max(0, reserve - virgl - pool)); virgl contexts and pool chunks may use
 * whatever of the total is free.
 */
struct vgtt_ledger {
	u64 gpu_total, reserve, game_heap, gl_vram;
	u64 used[VGTT_CLASSES];
	u32 pieces;
};

static inline void vgtt_ledger_init(struct vgtt_ledger *l, u64 gpu_total)
{
	u64 reserve = gpu_total / 2 < VGTT_RESERVE ? gpu_total / 2 : VGTT_RESERVE;

	*l = (struct vgtt_ledger){ .gpu_total = gpu_total, .reserve = reserve, .game_heap = gpu_total - reserve,
				   .gl_vram = ((reserve >> 20) * (VGTT_DESKTOP_GL >> 20) / (VGTT_RESERVE >> 20)) << 20 };
}

/*
 * The desktop's ready blocks with @available bytes of memory free or reclaimable (MemAvailable): an eighth of it, 64 to 256 MiB.  A KWin overview takes 150 to
 * 200 MiB of textures in 0.2 s; a guest short of memory keeps it for programs, and buffers then make their own room (virtio_gpu_vacate).
 */
#define VGTT_STOCK_MIN	32u
#define VGTT_STOCK_MAX	128u
static inline unsigned int vgtt_stock_blocks(u64 available)
{
	u64 n = available >> (21 + 3);

	return n < VGTT_STOCK_MIN ? VGTT_STOCK_MIN : n > VGTT_STOCK_MAX ? VGTT_STOCK_MAX : (unsigned int)n;
}

/* Would @bytes more of class @cls fit if @less[class] bytes were given back first (NULL: as things are)? */
static inline bool vgtt_ledger_fits_less(const struct vgtt_ledger *l, enum vgtt_class cls, u64 bytes, const u64 *less)
{
	u64 game = l->used[VGTT_GAME] - (less ? less[VGTT_GAME] : 0);
	u64 rest = l->used[VGTT_DESKTOP] + l->used[VGTT_POOL] - (less ? less[VGTT_DESKTOP] + less[VGTT_POOL] : 0);

	if (cls == VGTT_SCREENS)
		return true;
	if (cls == VGTT_GAME)
		game += bytes;
	else
		rest += bytes;
	if (game + rest > l->gpu_total)
		return false;
	/* game <= game_heap = total - reserve, with game + rest <= total, is game + max(rest, reserve) <= total: the unused reserve stays withheld */
	return cls != VGTT_GAME || game <= l->game_heap;
}

static inline bool vgtt_ledger_fits(const struct vgtt_ledger *l, enum vgtt_class cls, u64 bytes)
{
	return vgtt_ledger_fits_less(l, cls, bytes, NULL);
}

static inline bool vgtt_ledger_charge(struct vgtt_ledger *l, enum vgtt_class cls, u64 bytes)
{
	if (!vgtt_ledger_fits(l, cls, bytes))
		return false;
	l->used[cls] += bytes;
	return true;
}

static inline void vgtt_ledger_uncharge(struct vgtt_ledger *l, enum vgtt_class cls, u64 bytes, u32 pieces)
{
	l->used[cls] -= bytes;
	l->pieces -= pieces;
}

/* @n more pieces for class @cls, unless that passes its share of the cap. */
static inline bool vgtt_ledger_pieces(struct vgtt_ledger *l, enum vgtt_class cls, u32 n)
{
	u32 limit = cls == VGTT_GAME ? VGTT_MAX_PIECES - VGTT_DESKTOP_PIECES : VGTT_MAX_PIECES;

	if (l->pieces + n > limit)
		return false;
	l->pieces += n;
	return true;
}

/*
 * The device's answer to a command that gives it pages, as an errno: ERR_UNSPEC (and anything unknown) = it may have mapped them (-EIO); OUT_OF_MEMORY
 * (-ENOMEM) and the INVALID_* refusals (-EINVAL) = it holds nothing.
 */
static inline int vgtt_answer_errno(u32 type)
{
	switch (type) {
	case VIRTIO_GPU_RESP_OK_NODATA:
		return 0;
	case VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY:
		return -ENOMEM;
	case VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID:
	case VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID:
	case VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID:
	case VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER:
		return -EINVAL;
	default:
		return -EIO;
	}
}

/* A failed command that gave the device pages: true = the device may still reach them (no answer, or ERR_UNSPEC): never reuse them before their proof. */
static inline bool vgtt_failure_keeps_pages(int err)
{
	return err == -EIO || err == -ETIMEDOUT;
}

/*
 * A shared 2 MiB block is a buddy system of 16 KiB units: a buffer's tail is taken as its binary digits, largest first, each a run of 2^order units aligned to
 * its own size (so every run of 64 KiB or more is 64 KiB aligned, and back to back in the GPU's view each run's offset is a multiple of its size).  A freed run
 * merges with its free buddy, and a block whose runs are all free is one order-7 run again: it goes back to Linux.  Any free run of a big enough order serves
 * any tail, so free units do not sit in holes too small for the next buffer the way they do in a first-fit block.
 */
#define VGTT_BUDDY_UNITS	128				/* 16 KiB units of a 2 MiB block */
#define VGTT_BUDDY_ORDERS	8				/* runs of 16 KiB (order 0) .. 2 MiB (order 7) */

struct vgtt_buddy {
	u64 free[VGTT_BUDDY_ORDERS][VGTT_BUDDY_UNITS / 64];	/* bit s of order o: the run of 2^o units at unit s is free */
};

static inline void vgtt_buddy_init(struct vgtt_buddy *b)
{
	*b = (struct vgtt_buddy){ .free[VGTT_BUDDY_ORDERS - 1][0] = 1 };
}

static inline bool vgtt_buddy_has(const struct vgtt_buddy *b, unsigned int o)
{
	return b->free[o][0] | b->free[o][1];
}

static inline bool vgtt_buddy_test(const struct vgtt_buddy *b, unsigned int o, unsigned int s)
{
	return b->free[o][s >> 6] >> (s & 63) & 1;
}

static inline void vgtt_buddy_flip(struct vgtt_buddy *b, unsigned int o, unsigned int s)
{
	b->free[o][s >> 6] ^= 1ULL << (s & 63);
}

/* The smallest order of at least @o with a free run in @b, or VGTT_BUDDY_ORDERS. */
static inline unsigned int vgtt_buddy_fit(const struct vgtt_buddy *b, unsigned int o)
{
	while (o < VGTT_BUDDY_ORDERS && !vgtt_buddy_has(b, o))
		o++;
	return o;
}

/* Take a run of 2^@o units from the smallest free run that holds it (vgtt_buddy_fit(b, o) < VGTT_BUDDY_ORDERS): its first unit. */
static inline unsigned int vgtt_buddy_take(struct vgtt_buddy *b, unsigned int o)
{
	unsigned int f = vgtt_buddy_fit(b, o), s;

	s = b->free[f][0] ? __builtin_ctzll(b->free[f][0]) : 64 + __builtin_ctzll(b->free[f][1]);
	vgtt_buddy_flip(b, f, s);
	while (f > o) {
		f--;
		vgtt_buddy_flip(b, f, s + (1u << f));	/* the upper half stays free */
	}
	return s;
}

/* Give back the run of 2^@o units at unit @s: true when the whole block is free again. */
static inline bool vgtt_buddy_give(struct vgtt_buddy *b, unsigned int s, unsigned int o)
{
	while (o < VGTT_BUDDY_ORDERS - 1 && vgtt_buddy_test(b, o, s ^ (1u << o))) {
		vgtt_buddy_flip(b, o, s ^ (1u << o));
		s &= ~(1u << o);
		o++;
	}
	vgtt_buddy_flip(b, o, s);
	return o == VGTT_BUDDY_ORDERS - 1;
}

enum vgtt_kind {
	VGTT_WHOLE,	/* a 2 MiB compound block of its own */
	VGTT_SUB,	/* units of a shared block */
	VGTT_CONTIG,	/* an alloc_contig_range range (order-0 pages) */
};

struct vgtt_sblk;

struct vgtt_blk {
	unsigned long pfn;
	unsigned long npages;
	enum vgtt_kind kind;
	struct vgtt_sblk *sblk;
};

/* The mem entries of a buffer's blocks in buffer order, physically adjacent blocks merged up to VGTT_ENTRY_MAX; NULL @ents only counts them. */
static inline u32 vgtt_walk(const struct vgtt_blk *blks, unsigned long nblks, struct virtio_gpu_mem_entry *ents)
{
	unsigned long start = 0, len = 0, i;
	u32 n = 0;

	for (i = 0; i <= nblks; i++) {
		const struct vgtt_blk *b = i < nblks ? &blks[i] : NULL;

		if (b && len && b->pfn == start + len && ((u64)(len + b->npages) << PAGE_SHIFT) <= VGTT_ENTRY_MAX) {
			len += b->npages;
			continue;
		}
		if (len) {
			if (ents) {
				ents[n].addr = cpu_to_le64(PFN_PHYS(start));
				ents[n].length = cpu_to_le32(len << PAGE_SHIFT);
				ents[n].padding = 0;
			}
			n++;
		}
		if (b) {
			start = b->pfn;
			len = b->npages;
		}
	}
	return n;
}

#endif
