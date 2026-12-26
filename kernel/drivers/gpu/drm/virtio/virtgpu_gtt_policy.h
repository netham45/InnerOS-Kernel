/* SPDX-License-Identifier: GPL-2.0 */
#ifndef VIRTGPU_GTT_POLICY_H
#define VIRTGPU_GTT_POLICY_H

/*
 * The decisions of the guest-page GPU allocator (virtgpu_gtt.c) that need no kernel: the limits and who may take what, which device answers free pages and
 * which keep them, and how a buffer's blocks become mem entries.  Host-tested by tests/virtgpu_gtt_host.c (plain C with stand-ins); the kernel includes it from
 * virtgpu_gtt.c after linux/types.h, linux/errno.h, linux/pfn.h and linux/virtio_gpu.h.
 */

/*
 * All memory is Linux's; programs and GPU buffers share it.  A buffer is granted from what is free or was not used lately at that moment (virtgpu_gtt_idle.h).  No
 * amount is set aside for anyone.
 */
#define VGTT_HEAP_UNIT		(64ULL << 20)	/* what games are told is a multiple of this */
#define VGTT_HEAP_MIN		(256ULL << 20)	/* and at least this: a program that starts beside a full game still gets the GPU, not the CPU renderer */
#define VGTT_MAX_PIECES		24576
#define VGTT_DESKTOP_PIECES	2048		/* of those, kept for virgl contexts and pool chunks */
#define VGTT_ENTRY_MAX		(1ULL << 30)	/* the longest run one mem entry carries */

enum vgtt_class {
	VGTT_GAME,	/* Venus device memory */
	VGTT_DESKTOP,	/* virgl contexts, a Vulkan program's window images, Venus rings / reply memory */
	VGTT_POOL,	/* the device's pool chunks: its driver-internal memory */
	VGTT_SCREENS,	/* screen buffers in their own areas, and the compositor's wherever they are: never refused */
	VGTT_CLASSES
};

/* @total: Linux's memory.  @promised: granted buffers whose pages are not taken yet, which is not visible in what Linux has.  @pieces: of all buffers. */
struct vgtt_ledger {
	u64 total, promised;
	u32 pieces;
};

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

/* The games' ready blocks, those left over from emptied places among them: an eighth too, at most @full, and none has to be kept. */
static inline unsigned int vgtt_game_stock_blocks(u64 available, unsigned int full)
{
	u64 n = available >> (21 + 3);

	return n < full ? (unsigned int)n : full;
}

/*
 * How many pool chunks the device may keep empty for its next allocations: a sixteenth of what is available, 16 to 192 MiB.  @told: what it was told last, which
 * stays unless there is a quarter less, twice as much, or enough for all.
 */
#define VGTT_POOL_SPARE_MIN	8u
#define VGTT_POOL_SPARE_MAX	96u
static inline u32 vgtt_pool_spare(u64 available, u32 told)
{
	u64 n = available >> (21 + 4);
	u32 may = n < VGTT_POOL_SPARE_MIN ? VGTT_POOL_SPARE_MIN : n > VGTT_POOL_SPARE_MAX ? VGTT_POOL_SPARE_MAX : (u32)n;

	return may * 4 <= told * 3 || may >= told * 2 || may == VGTT_POOL_SPARE_MAX ? may : told;
}

/* How much of the @available bytes is not promised to others. */
static inline u64 vgtt_ledger_room(const struct vgtt_ledger *l, u64 available)
{
	return available > l->promised ? available - l->promised : 0;
}

static inline bool vgtt_ledger_fits(const struct vgtt_ledger *l, enum vgtt_class cls, u64 bytes, u64 available)
{
	return cls == VGTT_SCREENS || bytes <= vgtt_ledger_room(l, available);
}

/*
 * The Vulkan heap a program that could hold @room bytes now is told.  Its driver takes a thirteenth more for itself, in pool chunks out of
 * the same room (Shadow of the Tomb Raider: 479 MiB beside 6225).
 */
static inline u64 vgtt_heap(u64 room)
{
	room -= room / 14;
	return room < VGTT_HEAP_MIN ? VGTT_HEAP_MIN : room / VGTT_HEAP_UNIT * VGTT_HEAP_UNIT;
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
