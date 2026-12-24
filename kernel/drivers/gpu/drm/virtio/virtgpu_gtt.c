// SPDX-License-Identifier: GPL-2.0
/*
 * GPU memory is guest Linux pages, the way an APU's GTT is system RAM.  The guest allocates the pages of every GPU buffer in the thread that asks, hands
 * their addresses to the device and waits for its answer; the host only maps what it is given.  The device commands are LKL-private (0x0fxx) and
 * synchronous (docs: the memory contract, section A).
 *
 * - Venus guest-page blobs: RESOURCE_CREATE_BLOB (HOST3D) with entries.  Only clients that read use_guest_vram from the Venus capset get a Venus context.
 *   The CPU view is the same pages, mapped write-back through the shmem helpers.
 * - virgl textures and buffers of 64 KiB or more: LKL_SIZE_3D (cached per shape), then LKL_CREATE_3D_STORAGE with the pages.  Screen-sized scanout or
 *   shared window buffers get one physically contiguous piece, 2 MiB aligned and sized, when one can be had.
 * - Pool chunks of 64 MiB the device asks for in config space (its driver-internal arena), and the CPU backing of shared window textures on first use.
 *
 * Pages come from Linux only as whole 2 MiB blocks of the movable zone; a buffer takes whole blocks, and its tail (and every buffer under 2 MiB) is cut from
 * shared blocks inside the driver, as power-of-two runs of 16 KiB units, each aligned to its size (virtgpu_gtt_policy.h: a buddy system per block).  So every
 * buffer is at most (size / 2 MiB) + 7 pieces, GPU pages never pin the zone the kernel itself needs, and a block goes back to Linux when its last run is freed.
 * Buffers are 16 KiB multiples (virgl storage: of its SIZE_3D alignment).
 *
 * Freeing: the device answers UNREF of guest-page storage at once; the pages stay the device's until their id comes back in LKL_PROOFS (the GPU can no longer
 * reach them).  An uncertain create (ERR_UNSPEC, no answer) is kept the same way.  Until then the id stays reserved and the bytes stay charged.
 *
 * Limits (virtgpu_gtt_policy.h): the GPU total is the movable zone the core sized (programs keep the rest).  A reserve covers virgl contexts (with the
 * desktop's ready blocks and screen pieces) and the device's pool chunks; the game heap is the rest, fixed at probe.  Over the limit is ENOMEM, after a
 * bounded wait only when memory freed moments ago would make it fit.  A GPU allocation never invokes the OOM killer, and the OOM killer waits briefly for a
 * killed process's GPU pages before it picks another victim.  The allocating process's memory cgroup is charged a buffer's bytes until they are free.
 */
#include <linux/dma-mapping.h>
#include <linux/gfp.h>
#include <linux/hashtable.h>
#include <linux/highmem.h>
#include <linux/jhash.h>
#include <linux/log2.h>
#include <linux/memcontrol.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/oom.h>
#include <linux/pfn.h>
#include <linux/pid.h>
#include <linux/rbtree.h>
#include <linux/sched/signal.h>
#include <linux/sizes.h>
#include <linux/virtio_config.h>
#include <linux/xarray.h>
#include <asm/virtgpu_export.h>

#include "virtgpu_drv.h"
#include "virtgpu_gtt_policy.h"

#define VGTT_BLOCK		SZ_2M
#define VGTT_BLOCK_ORDER	(21 - PAGE_SHIFT)
#define VGTT_BLOCK_PAGES	(1UL << VGTT_BLOCK_ORDER)
#define VGTT_UNIT		SZ_16K				/* the PS5 mapping unit: the smallest piece */
#define VGTT_UNIT_PAGES		(VGTT_UNIT >> PAGE_SHIFT)
static_assert(VGTT_BUDDY_UNITS == VGTT_BLOCK / VGTT_UNIT);
#define VGTT_READY_BLOCKS	32				/* each stock: 64 MiB of cleared 2 MiB blocks */
#define VGTT_REFILL_BATCH	8				/* blocks per refill run */
#define VGTT_SCREEN_PIECES	4				/* screen-sized contiguous pieces kept from driver start */
#define VGTT_GAME_STOCK_ROOM	(128ULL << 20)			/* the games' stock is not refilled while the game heap has less room */
#define VGTT_OOM_HOLD		(5 * HZ)			/* the OOM killer waits this long for a killed process's GPU pages */
#define VGTT_CONTIG_TRIES	4				/* positions a contiguous search migrates at most */
#define VGTT_BLOCK_PATIENCE	(2 * HZ)			/* a buffer reclaims for its blocks while it got one within this long ... */
#define VGTT_BLOCK_DEADLINE	(15 * HZ)			/* ... and for this long in all; then it takes only what is free */
#define VGTT_PENDING_YOUNG	(3 * HZ)			/* a freed buffer is "about to come back" this long */
#define VGTT_PENDING_WAIT	(2 * HZ)			/* longest an allocation waits for it */
#define VGTT_OOM_WAIT		HZ				/* longest the OOM killer waits for it */
#define VGTT_RETRY_MIN		(HZ / 10)			/* failed refill / pool give: retry after this, doubling ... */
#define VGTT_RETRY_MAX		(2 * HZ)			/* ... up to this, and at once when GPU memory is freed */
#define VGTT_SCREEN_RETRY_MAX	(30 * HZ)			/* a screen piece search that migrated in vain: not again before this */
#define VGTT_POOL_CHUNK		(64ULL << 20)			/* LKL_GPU_POOL_CHUNK */
#define VGTT_POOL_ID		0x80000000u			/* LKL_PROOFS id of pool chunk i: VGTT_POOL_ID | i */
#define VGTT_PROOF_IDS		64
#define VGTT_SIZES_MAX		4096				/* LKL_SIZE_3D answers kept */
/* offsetofend(struct virgl_renderer_capset_venus, use_guest_vram) (Mesa venus_hw.h): a client that asks for this much reads the field */
#define VGTT_VENUS_CAPSET_GUEST_VRAM_END	160

#define VIRGL_BIND_SCANOUT	(1u << 18)
#define VIRGL_BIND_SHARED	(1u << 20)
#define PIPE_BUFFER		0
#define PIPE_TEXTURE_2D		2

struct vgtt_owner {
	struct hlist_node node;
	struct pid *pid;	/* the allocating process (thread group) */
	unsigned long pages;
	unsigned int refs;
	unsigned long oom_since;	/* jiffies when the OOM killer first waited for it (0: never) */
};

/* A 2 MiB block cut into runs for tails and small buffers: on vgtt.runs[o] (by address) while it has a free run of order o. */
struct vgtt_sblk {
	unsigned long pfn;
	struct vgtt_buddy bud;
	unsigned int listed;		/* bit o: on vgtt.runs[o] */
	struct vgtt_sblk_node {
		struct rb_node rb;
		unsigned long pfn;
	} node[VGTT_BUDDY_ORDERS - 1];
};

struct virtio_gpu_gtt {
	u64 bytes;
	enum vgtt_class cls;
	bool cpu_view;		/* the pages are also the object's shmem pages (Venus blob) */
	bool pended;		/* waiting for its id in LKL_PROOFS */
	struct vgtt_owner *owner;
	struct obj_cgroup *objcg;	/* the memory cgroup charged its bytes until they are free (NULL: none) */
	u32 npieces;		/* mem entries: physically adjacent blocks merged */
	u32 id;			/* LKL_PROOFS id while pended */
	u64 filled;		/* bytes in blks so far */
	unsigned long since;	/* jiffies when pended */
	struct list_head pend;
	unsigned long nblks;
	struct vgtt_blk blks[];
};

struct vgtt_shape {
	u32 format, width, height, target, bind, depth, array_size, last_level, nr_samples, flags;
};

struct vgtt_size {
	struct hlist_node node;
	struct list_head lru;
	struct vgtt_shape shape;
	u64 bytes;
	u32 alignment;
};

struct vgtt_screen {
	struct list_head node;
	unsigned long pfn, npages;
};

/* How long a buffer may reclaim for its blocks: while it got one within VGTT_BLOCK_PATIENCE, at most VGTT_BLOCK_DEADLINE in all. */
struct vgtt_clock {
	unsigned long start, last;
};

static void vgtt_clock_start(struct vgtt_clock *c)
{
	c->start = c->last = jiffies;
}

static bool vgtt_clock_patient(const struct vgtt_clock *c)
{
	return time_before(jiffies, c->last + VGTT_BLOCK_PATIENCE) && time_before(jiffies, c->start + VGTT_BLOCK_DEADLINE);
}

struct vgtt_resp_size {
	struct virtio_gpu_ctrl_hdr hdr;
	__le64 bytes;
	__le32 alignment;
	__le32 padding;
};

struct vgtt_resp_proofs {
	struct virtio_gpu_ctrl_hdr hdr;
	__le32 count;
	__le32 padding;
	__le32 ids[VGTT_PROOF_IDS];
};

struct vgtt_cmd_set_limits {
	struct virtio_gpu_ctrl_hdr hdr;
	__le64 game_heap_bytes;
	__le64 gl_vram_bytes;
};

struct vgtt_cmd_create_3d_storage {
	struct virtio_gpu_resource_create_3d c;
	__le32 nr_entries;
	__le32 padding;
};

struct vgtt_cmd_pool {
	struct virtio_gpu_ctrl_hdr hdr;
	__le32 chunk_index;
	__le32 nr_entries;	/* POOL_TAKE: padding */
};

struct vgtt_cmd_res {
	struct virtio_gpu_ctrl_hdr hdr;
	__le32 resource_id;
	__le32 padding;
};

static struct {
	struct virtio_gpu_device *vgdev;
	bool running;			/* the workers may run: set when probe is complete, cleared at teardown */

	spinlock_t lock;		/* the ledger, the pending list */
	struct vgtt_ledger led;
	struct list_head pending;	/* storage waiting for LKL_PROOFS, oldest first */
	u64 freed_pages;		/* pages ever given back: the waiters' clock */
	wait_queue_head_t free_wq;

	spinlock_t sub_lock;
	struct rb_root_cached runs[VGTT_BUDDY_ORDERS - 1];	/* shared blocks with a free run of order o, lowest address first */

	spinlock_t ready_lock;		/* the stocks and the screen pieces */
	struct list_head ready[2];	/* cleared 2 MiB blocks by page->lru: [0] desktop, [1] game */
	unsigned int nready[2];
	struct list_head screens;
	unsigned int nscreens;
	unsigned long screen_pages;	/* the size the screen pieces were cut for */
	unsigned long screen_retry_at, screen_delay;	/* a failed search for a screen piece is not repeated before then */
	struct delayed_work refill_work;
	unsigned long refill_delay;

	struct zone *movable;
	unsigned long mz_start, mz_slots;
	unsigned long *mz_gpu;		/* 2 MiB slots of the movable zone holding GPU pages: a contiguous search skips them */

	struct mutex pool_lock;
	struct virtio_gpu_gtt **chunks;	/* chunks[i]: index i held (or pended) */
	struct virtio_gpu_gtt *pool_partial;	/* the blocks found so far for the next chunk */
	u32 max_chunks, nchunks;
	struct delayed_work pool_work;
	unsigned long pool_delay;
	bool pool_failed;

	struct work_struct backing_work;
	struct work_struct proofs_work;
	struct workqueue_struct *proofs_wq;	/* WQ_MEM_RECLAIM: the work that returns GPU memory runs even when no new worker can be made */
	struct notifier_block oom_nb;
} vgtt;

static DEFINE_XARRAY(vgtt_lazy);			/* hw_res_handle -> lazy (shared window) texture */
static DEFINE_XARRAY(vgtt_unproved);			/* LKL_PROOFS id -> pended storage */
static DEFINE_SPINLOCK(vgtt_owner_lock);
static DEFINE_HASHTABLE(vgtt_owners, 7);
static DEFINE_SPINLOCK(vgtt_size_lock);
static DEFINE_HASHTABLE(vgtt_sizes, 8);
static LIST_HEAD(vgtt_size_lru);
static unsigned int vgtt_nsizes;

/* ---- owners: a process's GPU pages count in its OOM badness ---- */

static struct vgtt_owner *vgtt_owner_get(void)
{
	struct pid *pid = task_tgid(current);
	struct vgtt_owner *o, *fresh = kzalloc(sizeof(*fresh), GFP_KERNEL);

	spin_lock(&vgtt_owner_lock);
	hash_for_each_possible(vgtt_owners, o, node, (unsigned long)pid)
		if (o->pid == pid)
			goto found;
	if (!fresh) {
		spin_unlock(&vgtt_owner_lock);
		return NULL;
	}
	o = fresh;
	fresh = NULL;
	o->pid = get_pid(pid);
	hash_add(vgtt_owners, &o->node, (unsigned long)pid);
found:
	o->refs++;
	spin_unlock(&vgtt_owner_lock);
	kfree(fresh);
	return o;
}

static void vgtt_owner_add(struct vgtt_owner *o, unsigned long pages)
{
	spin_lock(&vgtt_owner_lock);
	o->pages += pages;
	spin_unlock(&vgtt_owner_lock);
}

static void vgtt_owner_put(struct vgtt_owner *o, unsigned long pages)
{
	spin_lock(&vgtt_owner_lock);
	o->pages -= pages;
	if (--o->refs) {
		spin_unlock(&vgtt_owner_lock);
		return;
	}
	hash_del(&o->node);
	spin_unlock(&vgtt_owner_lock);
	put_pid(o->pid);
	kfree(o);
}

/* mm/oom_kill.c oom_badness: the GPU pages the task's process allocated (they are in no mm counter) */
unsigned long lkl_virtgpu_task_gpu_pages(struct task_struct *p)
{
	struct pid *pid = task_tgid(p);
	unsigned long pages = 0;
	struct vgtt_owner *o;

	spin_lock(&vgtt_owner_lock);
	hash_for_each_possible(vgtt_owners, o, node, (unsigned long)pid)
		if (o->pid == pid) {
			pages = o->pages;
			break;
		}
	spin_unlock(&vgtt_owner_lock);
	return pages;
}

/*
 * mm/oom_kill.c: a killed process whose ordinary memory is reaped may still hold GPU pages, which come back only when its last thread has closed its files.
 * The OOM killer picks no second victim while that is under way, for at most VGTT_OOM_HOLD per process.
 */
bool lkl_virtgpu_oom_victim_holds(struct task_struct *p)
{
	struct pid *pid = task_tgid(p);
	struct vgtt_owner *o;
	bool hold = false;

	spin_lock(&vgtt_owner_lock);
	hash_for_each_possible(vgtt_owners, o, node, (unsigned long)pid)
		if (o->pid == pid) {
			if (o->pages) {
				if (!o->oom_since)
					o->oom_since = jiffies | 1;
				hold = time_before(jiffies, o->oom_since + VGTT_OOM_HOLD);
			}
			break;
		}
	spin_unlock(&vgtt_owner_lock);
	return hold;
}

/* ---- limits ---- */

/* Freed storage younger than VGTT_PENDING_YOUNG is about to come back: its bytes by class (the pending list is oldest first).  vgtt.lock held. */
static bool vgtt_young_pending(u64 *young)
{
	struct virtio_gpu_gtt *g;
	bool any = false;

	if (young)
		memset(young, 0, sizeof(u64) * VGTT_CLASSES);
	list_for_each_entry_reverse(g, &vgtt.pending, pend) {
		if (!time_before(jiffies, g->since + VGTT_PENDING_YOUNG))
			break;
		any = true;
		if (!young)
			break;
		young[g->cls] += g->bytes;
	}
	return any;
}

/* Charge @bytes to @cls: at once, or, when memory freed moments ago would make it fit, after a bounded wait for it.  ENOMEM over the limit. */
static int vgtt_charge(enum vgtt_class cls, u64 bytes)
{
	unsigned long deadline = jiffies + VGTT_PENDING_WAIT;
	u64 young[VGTT_CLASSES];

	for (;;) {
		bool helps;
		u64 seq;
		long left;

		spin_lock(&vgtt.lock);
		if (vgtt_ledger_charge(&vgtt.led, cls, bytes)) {
			spin_unlock(&vgtt.lock);
			return 0;
		}
		helps = vgtt_young_pending(young) && vgtt_ledger_fits_less(&vgtt.led, cls, bytes, young);
		seq = vgtt.freed_pages;
		spin_unlock(&vgtt.lock);
		left = (long)(deadline - jiffies);
		if (!helps || left <= 0)
			return -ENOMEM;
		if (wait_event_killable_timeout(vgtt.free_wq, READ_ONCE(vgtt.freed_pages) != seq, left) < 0)
			return -EINTR;
	}
}

static void vgtt_uncharge(enum vgtt_class cls, u64 bytes, u32 pieces)
{
	spin_lock(&vgtt.lock);
	vgtt_ledger_uncharge(&vgtt.led, cls, bytes, pieces);
	spin_unlock(&vgtt.lock);
}

/* ---- blocks from Linux ---- */

static void vgtt_mark(unsigned long pfn, unsigned long npages, bool gpu)
{
	unsigned long s, e;

	if (!vgtt.mz_gpu || pfn < vgtt.mz_start || pfn >= vgtt.mz_start + (vgtt.mz_slots << VGTT_BLOCK_ORDER))
		return;
	s = (pfn - vgtt.mz_start) >> VGTT_BLOCK_ORDER;
	e = min((pfn + npages - 1 - vgtt.mz_start) >> VGTT_BLOCK_ORDER, vgtt.mz_slots - 1);
	for (; s <= e; s++) {
		if (gpu)
			set_bit(s, vgtt.mz_gpu);
		else
			clear_bit(s, vgtt.mz_gpu);
	}
}

static void vgtt_kick(struct delayed_work *work)
{
	if (READ_ONCE(vgtt.running))
		mod_delayed_work(system_unbound_wq, work, 0);
}

static struct page *vgtt_ready_take(int stock)
{
	struct page *page;

	spin_lock(&vgtt.ready_lock);
	page = list_first_entry_or_null(&vgtt.ready[stock], struct page, lru);
	if (page) {
		list_del(&page->lru);
		vgtt.nready[stock]--;
	}
	spin_unlock(&vgtt.ready_lock);
	vgtt_kick(&vgtt.refill_work);
	return page;
}

/*
 * A 2 MiB block for class @cls: its stock first, then Linux.  While @clock allows the allocation reclaims and compacts (this thread waits, as on a PC); after
 * that, only what is free.  Compound: the CPU mapping's fault path may take and drop references on any of its pages.
 */
static struct page *vgtt_block_get(enum vgtt_class cls, bool zero, struct vgtt_clock *clock)
{
	gfp_t gfp = GFP_HIGHUSER_MOVABLE | __GFP_COMP | __GFP_NOWARN | (zero ? __GFP_ZERO : 0);
	struct page *page = NULL;

	if (cls != VGTT_POOL)
		page = vgtt_ready_take(cls == VGTT_DESKTOP ? 0 : 1);
	if (page)
		return page;
	gfp |= vgtt_clock_patient(clock) ? __GFP_RETRY_MAYFAIL : __GFP_NORETRY | __GFP_NOMEMALLOC;
	page = alloc_pages(gfp, VGTT_BLOCK_ORDER);
	if (page) {
		vgtt_mark(page_to_pfn(page), VGTT_BLOCK_PAGES, true);
		clock->last = jiffies;
	}
	return page;
}

static void vgtt_block_put(struct page *page)
{
	vgtt_mark(page_to_pfn(page), VGTT_BLOCK_PAGES, false);
	__free_pages(page, VGTT_BLOCK_ORDER);
}

static void vgtt_clear(unsigned long pfn, unsigned long npages)
{
	unsigned long i;

	for (i = 0; i < npages; i++) {
		clear_highpage(pfn_to_page(pfn + i));
		if (!((i + 1) & 511))
			cond_resched();
	}
}

static bool vgtt_sblk_less(struct rb_node *a, const struct rb_node *b)
{
	return rb_entry(a, struct vgtt_sblk_node, rb)->pfn < rb_entry(b, struct vgtt_sblk_node, rb)->pfn;
}

/* Put @s on the trees of the orders it has free runs of, and off the others. */
static void vgtt_sblk_sync(struct vgtt_sblk *s)
{
	unsigned int o;

	for (o = 0; o < VGTT_BUDDY_ORDERS - 1; o++) {
		bool has = vgtt_buddy_has(&s->bud, o), on = s->listed & (1u << o);

		if (has && !on)
			rb_add_cached(&s->node[o].rb, &vgtt.runs[o], vgtt_sblk_less);
		else if (!has && on)
			rb_erase_cached(&s->node[o].rb, &vgtt.runs[o]);
		s->listed ^= (has != !!on) << o;
	}
}

/*
 * A run of 2^@order units in a shared block, cleared: *first = its first unit.  The lowest-addressed block with a free run of the smallest order that holds it
 * (the fullest blocks fill up, the emptiest drain back to Linux), else a new block.
 */
static struct vgtt_sblk *vgtt_sub_alloc(unsigned int order, enum vgtt_class cls, struct vgtt_clock *clock, unsigned int *first)
{
	struct vgtt_sblk *s = NULL;
	struct rb_node *rb;
	struct page *page;
	unsigned int o;

	spin_lock(&vgtt.sub_lock);
	for (o = order; o < VGTT_BUDDY_ORDERS - 1; o++) {
		rb = rb_first_cached(&vgtt.runs[o]);
		if (rb) {
			s = container_of(rb, struct vgtt_sblk, node[o].rb);
			break;
		}
	}
	if (s) {
		*first = vgtt_buddy_take(&s->bud, order);
		vgtt_sblk_sync(s);
	}
	spin_unlock(&vgtt.sub_lock);

	if (!s) {
		s = kzalloc(sizeof(*s), GFP_KERNEL);
		if (!s)
			return NULL;
		page = vgtt_block_get(cls, false, clock);
		if (!page) {
			kfree(s);
			return NULL;
		}
		s->pfn = page_to_pfn(page);
		for (o = 0; o < VGTT_BUDDY_ORDERS - 1; o++)
			s->node[o].pfn = s->pfn;
		vgtt_buddy_init(&s->bud);
		spin_lock(&vgtt.sub_lock);
		*first = vgtt_buddy_take(&s->bud, order);
		vgtt_sblk_sync(s);
		spin_unlock(&vgtt.sub_lock);
	}
	vgtt_clear(s->pfn + *first * VGTT_UNIT_PAGES, (1UL << order) * VGTT_UNIT_PAGES);
	return s;
}

static void vgtt_sub_free(struct vgtt_sblk *s, unsigned int first, unsigned int order)
{
	bool empty;

	spin_lock(&vgtt.sub_lock);
	empty = vgtt_buddy_give(&s->bud, first, order);
	vgtt_sblk_sync(s);
	spin_unlock(&vgtt.sub_lock);
	if (empty) {
		vgtt_block_put(pfn_to_page(s->pfn));
		kfree(s);
	}
}

/*
 * One contiguous range of @n pages (a multiple of 2 MiB) in the movable zone, 2 MiB aligned.  Positions holding GPU pages are skipped without touching them;
 * at most VGTT_CONTIG_TRIES others are tried (each migrates what lives there).  The pages are not cleared.
 */
static unsigned long vgtt_contig_search(unsigned long n)
{
	unsigned long pfn, end, last, slot, nslots = n >> VGTT_BLOCK_ORDER;
	int tries = 0;

	if (!vgtt.mz_gpu)
		return 0;
	end = vgtt.mz_start + (vgtt.mz_slots << VGTT_BLOCK_ORDER);
	for (slot = 0; slot + nslots <= vgtt.mz_slots && tries < VGTT_CONTIG_TRIES;) {
		last = find_next_bit(vgtt.mz_gpu, slot + nslots, slot);
		if (last < slot + nslots) {
			slot = last + 1;
			continue;
		}
		pfn = vgtt.mz_start + (slot << VGTT_BLOCK_ORDER);
		if (pfn < vgtt.movable->zone_start_pfn || pfn + n > end || pfn + n > zone_end_pfn(vgtt.movable)) {
			slot++;
			continue;
		}
		tries++;
		if (!alloc_contig_range(pfn, pfn + n, MIGRATE_MOVABLE, GFP_HIGHUSER_MOVABLE | __GFP_NOWARN)) {
			vgtt_mark(pfn, n, true);
			return pfn;
		}
		slot += nslots;
		cond_resched();
	}
	return 0;
}

static void vgtt_contig_put(unsigned long pfn, unsigned long npages)
{
	struct vgtt_screen *sc = NULL;

	spin_lock(&vgtt.ready_lock);
	if (vgtt.nscreens < VGTT_SCREEN_PIECES && npages == vgtt.screen_pages)
		sc = kmalloc(sizeof(*sc), GFP_ATOMIC);
	if (sc) {
		sc->pfn = pfn;
		sc->npages = npages;
		list_add(&sc->node, &vgtt.screens);
		vgtt.nscreens++;
	}
	spin_unlock(&vgtt.ready_lock);
	if (sc)
		return;
	vgtt_mark(pfn, npages, false);
	free_contig_range(pfn, npages);
}

/* ---- storage ---- */

static void vgtt_free_blocks(struct virtio_gpu_gtt *g)
{
	unsigned long i;

	for (i = 0; i < g->nblks; i++) {
		struct vgtt_blk *b = &g->blks[i];

		if (b->kind == VGTT_WHOLE)
			vgtt_block_put(pfn_to_page(b->pfn));
		else if (b->kind == VGTT_SUB)
			vgtt_sub_free(b->sblk, (b->pfn - b->sblk->pfn) / VGTT_UNIT_PAGES, ilog2(b->npages / VGTT_UNIT_PAGES));
		else
			vgtt_contig_put(b->pfn, b->npages);
	}
	g->nblks = 0;
	g->filled = 0;
}

static void vgtt_blk_add(struct virtio_gpu_gtt *g, unsigned long pfn, unsigned long npages, enum vgtt_kind kind, struct vgtt_sblk *s)
{
	struct vgtt_blk *b = &g->blks[g->nblks++];

	b->pfn = pfn;
	b->npages = npages;
	b->kind = kind;
	b->sblk = s;
	g->filled += npages << PAGE_SHIFT;
}

/* One contiguous piece for a screen buffer: a kept screen piece of exactly this size, else a search. */
static bool vgtt_alloc_contig(struct virtio_gpu_gtt *g)
{
	unsigned long n = g->bytes >> PAGE_SHIFT, pfn = 0;
	struct vgtt_screen *sc, *found = NULL;

	spin_lock(&vgtt.ready_lock);
	list_for_each_entry(sc, &vgtt.screens, node)
		if (sc->npages == n) {
			found = sc;
			list_del(&sc->node);
			vgtt.nscreens--;
			break;
		}
	spin_unlock(&vgtt.ready_lock);
	if (found) {
		pfn = found->pfn;
		kfree(found);
		vgtt_kick(&vgtt.refill_work);
	} else {
		pfn = vgtt_contig_search(n);
		if (!pfn)
			return false;
	}
	vgtt_clear(pfn, n);
	vgtt_blk_add(g, pfn, n, VGTT_CONTIG, NULL);
	return true;
}

/*
 * Whole 2 MiB blocks, then the tail from shared blocks as its binary digits, largest first, from where @g stands: a failure keeps what was found.  A size that
 * is a multiple of a power of two up to 2 MiB comes in runs aligned to it.
 */
static int vgtt_alloc_scattered(struct virtio_gpu_gtt *g)
{
	struct vgtt_clock clock;

	vgtt_clock_start(&clock);
	while (g->bytes - g->filled >= VGTT_BLOCK) {
		struct page *page;

		if (fatal_signal_pending(current))
			return -EINTR;
		page = vgtt_block_get(g->cls, true, &clock);
		if (!page)
			return -ENOMEM;
		vgtt_blk_add(g, page_to_pfn(page), VGTT_BLOCK_PAGES, VGTT_WHOLE, NULL);
		cond_resched();
	}
	while (g->bytes > g->filled) {
		unsigned int order = ilog2((g->bytes - g->filled) / VGTT_UNIT), first;
		struct vgtt_sblk *s = vgtt_sub_alloc(order, g->cls, &clock, &first);

		if (!s)
			return -ENOMEM;
		vgtt_blk_add(g, s->pfn + first * VGTT_UNIT_PAGES, (1UL << order) * VGTT_UNIT_PAGES, VGTT_SUB, s);
	}
	return 0;
}

static struct virtio_gpu_mem_entry *vgtt_entries(const struct virtio_gpu_gtt *g)
{
	struct virtio_gpu_mem_entry *ents = kvmalloc_array(g->npieces, sizeof(*ents), GFP_KERNEL);

	if (ents)
		vgtt_walk(g->blks, g->nblks, ents);
	return ents;
}

static struct page **vgtt_pages(const struct virtio_gpu_gtt *g)
{
	struct page **pages = kvmalloc_array(g->bytes >> PAGE_SHIFT, sizeof(*pages), GFP_KERNEL);
	unsigned long i, j, k = 0;

	if (!pages)
		return NULL;
	for (i = 0; i < g->nblks; i++)
		for (j = 0; j < g->blks[i].npages; j++)
			pages[k++] = pfn_to_page(g->blks[i].pfn + j);
	return pages;
}

static void vgtt_memcg_uncharge(struct obj_cgroup *objcg, u64 bytes)
{
	while (bytes) {
		u64 n = min_t(u64, bytes, SZ_1G);	/* the charge API counts in unsigned int */

		obj_cgroup_uncharge(objcg, n);
		bytes -= n;
	}
}

/*
 * The calling process's memory cgroup pays for a GPU buffer like any memory it holds (memory.current, its limits, systemd-oomd), as kernel memory.  At its
 * limit the cgroup reclaims its own memory, then the buffer fails: a GPU allocation never invokes the (cgroup) OOM killer.
 */
static int vgtt_memcg_charge(struct obj_cgroup *objcg, u64 bytes)
{
	u64 done, n;

	for (done = 0; done < bytes; done += n) {
		n = min_t(u64, bytes - done, SZ_1G);
		if (obj_cgroup_charge(objcg, GFP_KERNEL | __GFP_RETRY_MAYFAIL | __GFP_NOWARN, n)) {
			vgtt_memcg_uncharge(objcg, done);
			return -ENOMEM;
		}
	}
	return 0;
}

/* An empty buffer of @bytes for class @cls, charged to the class and, except pool chunks, to the calling process and its memory cgroup. */
static int vgtt_begin(u64 bytes, enum vgtt_class cls, struct virtio_gpu_gtt **out)
{
	struct obj_cgroup *objcg = NULL;
	struct vgtt_owner *owner = NULL;
	struct virtio_gpu_gtt *g;
	int ret;

	ret = vgtt_charge(cls, bytes);
	if (ret)
		return ret;
	if (cls != VGTT_POOL) {
		owner = vgtt_owner_get();
		if (!owner)
			goto err_uncharge;
		objcg = get_obj_cgroup_from_current();
		if (objcg && vgtt_memcg_charge(objcg, bytes)) {
			obj_cgroup_put(objcg);
			objcg = NULL;
			goto err_owner;
		}
	}
	g = kvzalloc(struct_size(g, blks, div64_u64(bytes, VGTT_BLOCK) + VGTT_BUDDY_ORDERS - 1), GFP_KERNEL);
	if (!g)
		goto err_memcg;
	g->bytes = bytes;
	g->cls = cls;
	g->owner = owner;
	g->objcg = objcg;
	INIT_LIST_HEAD(&g->pend);
	*out = g;
	return 0;

err_memcg:
	if (objcg) {
		vgtt_memcg_uncharge(objcg, bytes);
		obj_cgroup_put(objcg);
	}
err_owner:
	if (owner)
		vgtt_owner_put(owner, 0);
err_uncharge:
	vgtt_uncharge(cls, bytes, 0);
	return -ENOMEM;
}

static void vgtt_memcg_put(struct virtio_gpu_gtt *g)
{
	if (g->objcg) {
		vgtt_memcg_uncharge(g->objcg, g->bytes);
		obj_cgroup_put(g->objcg);
	}
}

/* Undo vgtt_begin and whatever was found since (never given to the device). */
static void vgtt_abort(struct virtio_gpu_gtt *g)
{
	vgtt_free_blocks(g);
	if (g->owner)
		vgtt_owner_put(g->owner, 0);
	vgtt_memcg_put(g);
	vgtt_uncharge(g->cls, g->bytes, 0);
	kvfree(g);
}

/* A filled buffer takes its pieces and counts for its process. */
static int vgtt_finish(struct virtio_gpu_gtt *g)
{
	bool fits;

	g->npieces = vgtt_walk(g->blks, g->nblks, NULL);
	spin_lock(&vgtt.lock);
	fits = vgtt_ledger_pieces(&vgtt.led, g->cls, g->npieces);
	spin_unlock(&vgtt.lock);
	if (!fits) {
		g->npieces = 0;
		return -ENOMEM;
	}
	if (g->owner)
		vgtt_owner_add(g->owner, g->bytes >> PAGE_SHIFT);
	return 0;
}

/*
 * @bytes (a multiple of 16 KiB) of cleared guest pages for class @cls.  @contig: one physically contiguous piece if one can be had (@bytes is then a multiple of
 * 2 MiB), the usual pieces otherwise.
 */
static int vgtt_alloc(u64 bytes, enum vgtt_class cls, bool contig, struct virtio_gpu_gtt **out)
{
	struct virtio_gpu_gtt *g;
	int ret;

	ret = vgtt_begin(bytes, cls, &g);
	if (ret)
		return ret;
	if (!contig || !vgtt_alloc_contig(g))
		ret = vgtt_alloc_scattered(g);
	if (!ret)
		ret = vgtt_finish(g);
	if (ret) {
		vgtt_abort(g);
		return ret;
	}
	*out = g;
	return 0;
}

/* The host no longer maps @g (or never did): its pages are free Linux memory again. */
void virtio_gpu_gtt_free(struct virtio_gpu_gtt *g)
{
	vgtt_free_blocks(g);
	vgtt_uncharge(g->cls, g->bytes, g->npieces);
	if (g->owner)
		vgtt_owner_put(g->owner, g->bytes >> PAGE_SHIFT);
	vgtt_memcg_put(g);
	spin_lock(&vgtt.lock);
	vgtt.freed_pages += g->bytes >> PAGE_SHIFT;
	spin_unlock(&vgtt.lock);
	kvfree(g);
	wake_up_all(&vgtt.free_wq);
	vgtt_kick(&vgtt.refill_work);
	if (READ_ONCE(vgtt.pool_failed))
		vgtt_kick(&vgtt.pool_work);
}

/*
 * The host may still reach @g: its pages are never reused until @id comes back in LKL_PROOFS.  The id stays reserved and the bytes and pieces stay charged;
 * the process no longer counts them.
 */
static void vgtt_pend(struct virtio_gpu_gtt *g, u32 id)
{
	g->id = id;
	g->since = jiffies;
	g->pended = true;
	if (g->owner) {
		vgtt_owner_put(g->owner, g->bytes >> PAGE_SHIFT);
		g->owner = NULL;
	}
	spin_lock(&vgtt.lock);
	list_add_tail(&g->pend, &vgtt.pending);
	spin_unlock(&vgtt.lock);
	/* without a record the proof cannot find it: then it stays the host's for the session */
	xa_store(&vgtt_unproved, id, g, GFP_KERNEL);
}

/* LKL_PROOFS named @id: the GPU can no longer reach its pages. */
static void vgtt_proved(u32 id)
{
	struct virtio_gpu_gtt *g = xa_erase(&vgtt_unproved, id);

	if (!g)
		return;
	spin_lock(&vgtt.lock);
	list_del(&g->pend);
	spin_unlock(&vgtt.lock);
	if (id & VGTT_POOL_ID) {
		mutex_lock(&vgtt.pool_lock);
		vgtt.chunks[id & ~VGTT_POOL_ID] = NULL;
		mutex_unlock(&vgtt.pool_lock);
	} else {
		virtio_gpu_resource_id_put(vgtt.vgdev, id);
	}
	virtio_gpu_gtt_free(g);
}

/* The answer to a command that gave the host @g, as an errno: -EIO (ERR_UNSPEC: the host may have mapped them) and -ETIMEDOUT (no answer) pend it under @id
 * (true), every other failure frees it (false). */
static bool vgtt_settle_failed(struct virtio_gpu_gtt *g, int ret, u32 id)
{
	if (vgtt_failure_keeps_pages(ret)) {
		vgtt_pend(g, id);
		return true;
	}
	virtio_gpu_gtt_free(g);
	return false;
}

/*
 * The answer to a create that gave the device @ptr (a struct virtio_gpu_gtt) under @id, after its waiter left (virtio_gpu_sync_late): if the device may hold
 * the resource, the pages wait for their proof and the resource is unref'd so that the proof comes; a refusal means it holds nothing.
 */
static void vgtt_create_late(struct virtio_gpu_device *vgdev, const struct virtio_gpu_ctrl_hdr *resp, void *ptr, u32 id)
{
	struct virtio_gpu_gtt *g = ptr;
	int ret = vgtt_answer_errno(le32_to_cpu(resp->type));

	if (ret == 0 || vgtt_failure_keeps_pages(ret)) {
		vgtt_pend(g, id);
		virtio_gpu_cmd_unref_id(vgdev, id, false);
		return;
	}
	virtio_gpu_gtt_free(g);
	virtio_gpu_resource_id_put(vgdev, id);
}

/* UNREF of @bo was answered (or could not be sent): its storage waits for its proof.  Called from virtio_gpu_cleanup_object; bo's id stays reserved. */
void virtio_gpu_gtt_release(struct virtio_gpu_object *bo)
{
	struct virtio_gpu_gtt *g = bo->gtt;

	bo->gtt = NULL;
	if (g->cpu_view) {
		struct drm_gem_shmem_object *shmem = &bo->base;

		/* the shmem helper never frees these pages: take them back before drm_gem_shmem_free */
		dma_resv_lock(shmem->base.resv, NULL);
		if (shmem->sgt) {
			dma_unmap_sgtable(shmem->base.dev->dev, shmem->sgt, DMA_BIDIRECTIONAL, 0);
			sg_free_table(shmem->sgt);
			kfree(shmem->sgt);
			shmem->sgt = NULL;
		}
		kvfree(shmem->pages);
		shmem->pages = NULL;
		shmem->pages_use_count = 0;
		dma_resv_unlock(shmem->base.resv);
	}
	bo->id_reserved = true;
	vgtt_pend(g, bo->hw_res_handle);
}

static void vgtt_proofs_work(struct work_struct *work)
{
	struct virtio_gpu_ctrl_hdr cmd = { .type = cpu_to_le32(VIRTIO_GPU_CMD_LKL_PROOFS) };
	struct vgtt_resp_proofs *resp = kmalloc(sizeof(*resp), GFP_KERNEL);
	u32 i, n;

	if (!resp)
		return;
	do {
		if (virtio_gpu_cmd_sync(vgtt.vgdev, &cmd, sizeof(cmd), NULL, 0, resp, sizeof(*resp), NULL) ||
		    resp->hdr.type != cpu_to_le32(VIRTIO_GPU_RESP_LKL_PROOFS))
			break;
		n = min_t(u32, le32_to_cpu(resp->count), VGTT_PROOF_IDS);
		for (i = 0; i < n; i++)
			vgtt_proved(le32_to_cpu(resp->ids[i]));
	} while (n);
	kfree(resp);
}

/* Before the OOM killer picks a victim: freed GPU memory about to come back is waited for, briefly, and counts as freed. */
static int vgtt_oom_notify(struct notifier_block *nb, unsigned long unused, void *parm)
{
	unsigned long *freed = parm;
	bool young;
	u64 seq;

	spin_lock(&vgtt.lock);
	young = vgtt_young_pending(NULL);
	seq = vgtt.freed_pages;
	spin_unlock(&vgtt.lock);
	if (!young)
		return NOTIFY_OK;
	wait_event_timeout(vgtt.free_wq, READ_ONCE(vgtt.freed_pages) != seq, VGTT_OOM_WAIT);
	*freed += READ_ONCE(vgtt.freed_pages) - seq;
	return NOTIFY_OK;
}

/* ---- the stocks: cleared 2 MiB blocks for the desktop and for games, and screen-sized pieces ---- */

static unsigned long vgtt_screen_npages(void)
{
	struct virtio_gpu_device *vgdev = vgtt.vgdev;
	u64 bytes;

	if (!vgdev->num_scanouts)
		return 0;
	spin_lock(&vgdev->display_info_lock);
	bytes = (u64)le32_to_cpu(vgdev->outputs[0].info.r.width) * le32_to_cpu(vgdev->outputs[0].info.r.height) * 4;
	spin_unlock(&vgdev->display_info_lock);
	return round_up(bytes, VGTT_BLOCK) >> PAGE_SHIFT;
}

/*
 * A few blocks per run, a short pause between runs.  The desktop's stock reclaims to refill (KWin gets a window buffer while a game makes the guest swap); the
 * games' stock takes only what is free.  Screen pieces are cut while the movable zone is still empty, and kept.  A failure retries after a growing delay, and at
 * once when GPU memory is freed.
 */
static void vgtt_refill_work(struct work_struct *work)
{
	static const gfp_t stock_gfp[2] = {
		GFP_HIGHUSER_MOVABLE | __GFP_COMP | __GFP_ZERO | __GFP_NOWARN | __GFP_RETRY_MAYFAIL,
		GFP_HIGHUSER_MOVABLE | __GFP_COMP | __GFP_ZERO | __GFP_NOWARN | __GFP_NORETRY | __GFP_NOMEMALLOC,
	};
	unsigned int done = 0, stock;
	unsigned long screen;
	bool failed = false, more, want[2] = { true, true };

	/* near its limit a game takes the stock's last blocks, and none are put aside for it again */
	spin_lock(&vgtt.lock);
	want[1] = vgtt.led.game_heap >= vgtt.led.used[VGTT_GAME] + VGTT_GAME_STOCK_ROOM;
	spin_unlock(&vgtt.lock);
	for (stock = 0; stock < 2 && !failed; stock++)
		while (want[stock] && READ_ONCE(vgtt.running) && READ_ONCE(vgtt.nready[stock]) < VGTT_READY_BLOCKS && done < VGTT_REFILL_BATCH) {
			struct page *page = alloc_pages(stock_gfp[stock], VGTT_BLOCK_ORDER);

			if (!page) {
				failed = true;
				break;
			}
			vgtt_mark(page_to_pfn(page), VGTT_BLOCK_PAGES, true);
			spin_lock(&vgtt.ready_lock);
			list_add_tail(&page->lru, &vgtt.ready[stock]);
			vgtt.nready[stock]++;
			spin_unlock(&vgtt.ready_lock);
			done++;
		}

	screen = vgtt_screen_npages();
	if (!failed && screen && READ_ONCE(vgtt.running)) {
		spin_lock(&vgtt.ready_lock);
		if (screen != vgtt.screen_pages && !vgtt.nscreens)
			vgtt.screen_pages = screen;
		more = vgtt.screen_pages == screen && vgtt.nscreens < VGTT_SCREEN_PIECES;
		spin_unlock(&vgtt.ready_lock);
		if (more && time_after_eq(jiffies, vgtt.screen_retry_at)) {
			unsigned long pfn = vgtt_contig_search(screen);

			if (pfn) {
				vgtt_contig_put(pfn, screen);
				vgtt.screen_delay = 0;
			} else {
				vgtt.screen_delay = clamp(vgtt.screen_delay * 2, (unsigned long)VGTT_RETRY_MIN, (unsigned long)VGTT_SCREEN_RETRY_MAX);
				vgtt.screen_retry_at = jiffies + vgtt.screen_delay;
				failed = true;
			}
		}
	}

	if (!READ_ONCE(vgtt.running))
		return;
	spin_lock(&vgtt.ready_lock);
	more = vgtt.nready[0] < VGTT_READY_BLOCKS || (want[1] && vgtt.nready[1] < VGTT_READY_BLOCKS) ||
	       (screen && vgtt.screen_pages == screen && vgtt.nscreens < VGTT_SCREEN_PIECES);
	spin_unlock(&vgtt.ready_lock);
	if (failed) {
		vgtt.refill_delay = clamp(vgtt.refill_delay * 2, (unsigned long)VGTT_RETRY_MIN, (unsigned long)VGTT_RETRY_MAX);
		queue_delayed_work(system_unbound_wq, &vgtt.refill_work, vgtt.refill_delay);
	} else {
		vgtt.refill_delay = 0;
		if (more)
			queue_delayed_work(system_unbound_wq, &vgtt.refill_work, max(HZ / 100, 1));
	}
}

/* ---- Venus guest-page blobs ---- */

void virtio_gpu_gtt_caps_asked(struct virtio_gpu_fpriv *vfpriv, u32 cap_set_id, u32 size)
{
	if (cap_set_id == VIRTIO_GPU_CAPSET_VENUS && size >= VGTT_VENUS_CAPSET_GUEST_VRAM_END)
		WRITE_ONCE(vfpriv->guest_vram, true);
}

/* A Venus context: only for a client that reads use_guest_vram (its memory is guest pages), and only when there is a game heap to promise. */
bool virtio_gpu_gtt_venus_allowed(struct virtio_gpu_fpriv *vfpriv)
{
	return READ_ONCE(vfpriv->guest_vram) && vgtt.led.game_heap;
}

bool virtio_gpu_gtt_blob_wanted(struct virtio_gpu_device *vgdev, struct virtio_gpu_fpriv *vfpriv,
				const struct virtio_gpu_object_params *params)
{
	return vfpriv && (vfpriv->context_init & VIRTIO_GPU_CONTEXT_INIT_CAPSET_ID_MASK) == VIRTIO_GPU_CAPSET_VENUS &&
	       params->blob_mem == VIRTGPU_BLOB_MEM_HOST3D;
}

int virtio_gpu_gtt_blob_create(struct virtio_gpu_device *vgdev, struct virtio_gpu_fpriv *vfpriv,
			       struct virtio_gpu_object_params *params, struct virtio_gpu_object **bo_ptr)
{
	/* Device memory is the game's; the context's rings and reply memory (blob_id 0) are its means of talking, kept with the desktop's */
	enum vgtt_class cls = params->blob_id ? VGTT_GAME : VGTT_DESKTOP;
	struct virtio_gpu_sync_late late;
	struct drm_gem_shmem_object *shmem;
	struct virtio_gpu_mem_entry *ents;
	struct virtio_gpu_object *bo;
	struct virtio_gpu_gtt *g;
	struct page **pages;
	u64 size;
	int ret;

	*bo_ptr = NULL;
	if (!params->size)
		return -EINVAL;
	if (params->size > vgtt.led.gpu_total)
		return -ENOMEM;
	size = round_up(params->size, VGTT_UNIT);
	ret = vgtt_alloc(size, cls, false, &g);
	if (ret)
		return ret;
	g->cpu_view = true;

	shmem = drm_gem_shmem_create(vgdev->ddev, size);
	if (IS_ERR(shmem)) {
		virtio_gpu_gtt_free(g);
		return PTR_ERR(shmem);
	}
	bo = gem_to_virtio_gpu_obj(&shmem->base);
	ret = virtio_gpu_resource_id_get(vgdev, &bo->hw_res_handle);
	if (ret)
		goto err_free_gem;

	pages = vgtt_pages(g);
	ents = vgtt_entries(g);
	if (!pages || !ents) {
		kvfree(pages);
		kvfree(ents);
		ret = -ENOMEM;
		goto err_put_id;
	}
	params->size = size;
	late = (struct virtio_gpu_sync_late){ .fn = vgtt_create_late, .ptr = g, .id = bo->hw_res_handle };
	ret = virtio_gpu_cmd_resource_create_blob_sync(vgdev, bo, params, ents, g->npieces, &late);
	if (ret) {
		kvfree(pages);
		/* the waiter left: @g and the id are vgtt_create_late's */
		if (!virtio_gpu_sync_left(ret) && !vgtt_settle_failed(g, ret, bo->hw_res_handle))
			virtio_gpu_resource_id_put(vgdev, bo->hw_res_handle);
		drm_gem_shmem_free(shmem);
		return ret == -EIO ? -ENODEV : ret;
	}
	/* the CPU view: the shmem helpers map, vmap and export these pages; the base reference keeps them until virtio_gpu_gtt_release */
	shmem->pages = pages;
	shmem->pages_use_count = 1;
	bo->gtt = g;

	atomic_inc(&virtio_gpu_diag.gem_live);
	atomic64_add(size, &virtio_gpu_diag.gem_bytes);
	atomic64_inc(&virtio_gpu_diag.gem_created);
	bo->gk_kind = virtio_gpu_gem_kind_of(true, false, false);
	virtio_gpu_gem_kind_add(&virtio_gpu_diag.kinds, bo->gk_kind, size, &bo->gk_flags);
	*bo_ptr = bo;
	return 0;

err_put_id:
	virtio_gpu_resource_id_put(vgdev, bo->hw_res_handle);
err_free_gem:
	drm_gem_shmem_free(shmem);
	virtio_gpu_gtt_free(g);
	return ret;
}

/* ---- virgl storage ---- */

/* Could the shape need 64 KiB or more?  An upper bound (16 bytes a texel, a mip chain at most doubles it) keeps the size query away from small resources. */
static bool vgtt_maybe_big(const struct virtio_gpu_object_params *p)
{
	u64 texels;

	if (p->target == PIPE_BUFFER)
		return p->width >= SZ_64K;
	texels = (u64)p->width * max(p->height, 1u) * max(p->depth, 1u) * max(p->array_size, 1u) * max(p->nr_samples, 1u);
	return texels * 16 * (p->last_level ? 2 : 1) >= SZ_64K;
}

static bool vgtt_size_lookup(const struct vgtt_shape *shape, u32 hash, u64 *bytes, u32 *alignment)
{
	struct vgtt_size *s;
	bool found = false;

	spin_lock(&vgtt_size_lock);
	hash_for_each_possible(vgtt_sizes, s, node, hash)
		if (!memcmp(&s->shape, shape, sizeof(*shape))) {
			*bytes = s->bytes;
			*alignment = s->alignment;
			list_move_tail(&s->lru, &vgtt_size_lru);
			found = true;
			break;
		}
	spin_unlock(&vgtt_size_lock);
	return found;
}

static void vgtt_size_insert(const struct vgtt_shape *shape, u32 hash, u64 bytes, u32 alignment)
{
	struct vgtt_size *s = kmalloc(sizeof(*s), GFP_KERNEL), *old;

	if (!s)
		return;
	s->shape = *shape;
	s->bytes = bytes;
	s->alignment = alignment;
	spin_lock(&vgtt_size_lock);
	hash_for_each_possible(vgtt_sizes, old, node, hash)
		if (!memcmp(&old->shape, shape, sizeof(*shape))) {
			spin_unlock(&vgtt_size_lock);
			kfree(s);
			return;
		}
	if (vgtt_nsizes >= VGTT_SIZES_MAX) {
		old = list_first_entry(&vgtt_size_lru, struct vgtt_size, lru);
		hash_del(&old->node);
		list_del(&old->lru);
		kfree(old);
		vgtt_nsizes--;
	}
	hash_add(vgtt_sizes, &s->node, hash);
	list_add_tail(&s->lru, &vgtt_size_lru);
	vgtt_nsizes++;
	spin_unlock(&vgtt_size_lock);
}

static void vgtt_fill_create_3d(struct virtio_gpu_resource_create_3d *c, u32 type, u32 res_id,
				const struct virtio_gpu_object_params *p)
{
	c->hdr.type = cpu_to_le32(type);
	c->hdr.ctx_id = cpu_to_le32(p->ctx_id);
	c->resource_id = cpu_to_le32(res_id);
	c->target = cpu_to_le32(p->target);
	c->format = cpu_to_le32(p->format);
	c->bind = cpu_to_le32(p->bind);
	c->width = cpu_to_le32(p->width);
	c->height = cpu_to_le32(p->height);
	c->depth = cpu_to_le32(p->depth);
	c->array_size = cpu_to_le32(p->array_size);
	c->last_level = cpu_to_le32(p->last_level);
	c->nr_samples = cpu_to_le32(p->nr_samples);
	c->flags = cpu_to_le32(p->flags);
}

/* LKL_SIZE_3D, answered once per shape: how much guest storage the host wants for it (0: none) and its alignment. */
static int vgtt_size_3d(struct virtio_gpu_device *vgdev, const struct virtio_gpu_object_params *p, u64 *bytes, u32 *alignment)
{
	struct vgtt_shape shape = {
		.format = p->format, .width = p->width, .height = p->height, .target = p->target, .bind = p->bind, .depth = p->depth,
		.array_size = p->array_size, .last_level = p->last_level, .nr_samples = p->nr_samples, .flags = p->flags,
	};
	u32 hash = jhash(&shape, sizeof(shape), 0);
	struct virtio_gpu_resource_create_3d cmd = { 0 };
	struct vgtt_resp_size resp;
	int ret;

	if (vgtt_size_lookup(&shape, hash, bytes, alignment))
		return 0;
	vgtt_fill_create_3d(&cmd, VIRTIO_GPU_CMD_LKL_SIZE_3D, 0, p);
	ret = virtio_gpu_cmd_sync(vgdev, &cmd, sizeof(cmd), NULL, 0, &resp, sizeof(resp), NULL);
	if (ret)
		return ret;
	if (resp.hdr.type != cpu_to_le32(VIRTIO_GPU_RESP_LKL_SIZE))
		return -EINVAL;
	*bytes = le64_to_cpu(resp.bytes);
	*alignment = le32_to_cpu(resp.alignment);
	vgtt_size_insert(&shape, hash, *bytes, *alignment);
	return 0;
}

/* A scanout or shared window buffer of at least the screen's size: the display may show it in place, so it is one piece if possible. */
static bool vgtt_screen_sized(struct virtio_gpu_device *vgdev, const struct virtio_gpu_object_params *p)
{
	u32 w, h;

	if (p->target != PIPE_TEXTURE_2D || !(p->bind & (VIRGL_BIND_SCANOUT | VIRGL_BIND_SHARED)) || !vgdev->num_scanouts)
		return false;
	spin_lock(&vgdev->display_info_lock);
	w = le32_to_cpu(vgdev->outputs[0].info.r.width);
	h = le32_to_cpu(vgdev->outputs[0].info.r.height);
	spin_unlock(&vgdev->display_info_lock);
	return w && h && (u64)p->width * p->height >= (u64)w * h;
}

/* The guest storage of a virgl resource, or *gtt_ptr = NULL when it gets none (under 64 KiB, or the host wants none). */
int virtio_gpu_gtt_storage_3d(struct virtio_gpu_device *vgdev, struct virtio_gpu_object_params *params,
			      struct virtio_gpu_gtt **gtt_ptr)
{
	u64 bytes, piece = SZ_64K;
	u32 alignment;
	bool contig;
	int ret;

	*gtt_ptr = NULL;
	if (!vgtt_maybe_big(params))
		return 0;
	ret = vgtt_size_3d(vgdev, params, &bytes, &alignment);
	if (ret)
		return ret;
	if (bytes < SZ_64K)
		return 0;
	if (bytes > vgtt.led.gpu_total)
		return -ENOMEM;
	if (alignment > SZ_64K)
		piece = min_t(u64, VGTT_BLOCK, roundup_pow_of_two(alignment));
	contig = vgtt_screen_sized(vgdev, params);
	if (contig)
		piece = VGTT_BLOCK;		/* VideoOut shows it in place: 2 MiB aligned and sized */
	return vgtt_alloc(round_up(bytes, piece), params->venus ? VGTT_GAME : VGTT_DESKTOP, contig, gtt_ptr);
}

/*
 * LKL_CREATE_3D_STORAGE in place of RESOURCE_CREATE_3D.  Consumes @g: bo's storage on success, freed or pended (bo's id then stays reserved) otherwise, or, when
 * the waiter left before the answer, vgtt_create_late's with the id (which stays reserved).
 */
int virtio_gpu_gtt_create_3d_storage(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *bo,
				     struct virtio_gpu_object_params *params, struct virtio_gpu_gtt *g)
{
	const struct virtio_gpu_sync_late late = { .fn = vgtt_create_late, .ptr = g, .id = bo->hw_res_handle };
	struct vgtt_cmd_create_3d_storage cmd = { 0 };
	struct virtio_gpu_mem_entry *ents = vgtt_entries(g);
	struct virtio_gpu_ctrl_hdr resp;
	int ret;

	if (!ents) {
		virtio_gpu_gtt_free(g);
		return -ENOMEM;
	}
	vgtt_fill_create_3d(&cmd.c, VIRTIO_GPU_CMD_LKL_CREATE_3D_STORAGE, bo->hw_res_handle, params);
	cmd.nr_entries = cpu_to_le32(g->npieces);
	ret = virtio_gpu_cmd_sync(vgdev, &cmd, sizeof(cmd), ents, g->npieces, &resp, sizeof(resp), &late);
	if (!ret)
		ret = vgtt_answer_errno(le32_to_cpu(resp.type));
	if (ret) {
		if (virtio_gpu_sync_left(ret) || vgtt_settle_failed(g, ret, bo->hw_res_handle))
			bo->id_reserved = true;
		return ret == -EIO ? -ENODEV : ret;
	}
	bo->gtt = g;
	bo->created = true;
	return 0;
}

/* ---- lazy CPU backing of shared window textures ---- */

int virtio_gpu_gtt_lazy_add(struct virtio_gpu_object *bo)
{
	return xa_err(xa_store(&vgtt_lazy, bo->hw_res_handle, bo, GFP_KERNEL));
}

void virtio_gpu_gtt_lazy_del(struct virtio_gpu_object *bo)
{
	xa_cmpxchg(&vgtt_lazy, bo->hw_res_handle, bo, NULL, 0);
}

/*
 * BACKING: a transfer in a held command stream needs the CPU pages of resource lkl_backing_wanted_res.  Always answered: the ATTACH_BACKING that lets the
 * device resume, or LKL_BACKING_NONE (unknown resource, no memory, attach refused) so it leaves that transfer out.
 */
static void vgtt_backing_work(struct work_struct *work)
{
	struct vgtt_cmd_res cmd = { .hdr.type = cpu_to_le32(VIRTIO_GPU_CMD_LKL_BACKING_NONE) };
	struct virtio_gpu_ctrl_hdr resp;
	struct virtio_gpu_object *bo;
	int ret = -ENOENT;
	u32 id;

	virtio_cread_le(vgtt.vgdev->vdev, struct virtio_gpu_lkl_config, lkl_backing_wanted_res, &id);
	if (!id)
		return;
	xa_lock(&vgtt_lazy);
	bo = xa_load(&vgtt_lazy, id);
	if (bo && !kref_get_unless_zero(&bo->base.base.refcount))
		bo = NULL;
	xa_unlock(&vgtt_lazy);
	if (bo) {
		ret = virtio_gpu_object_ensure_backing(vgtt.vgdev, bo);
		drm_gem_object_put(&bo->base.base);
	}
	if (!ret)
		return;
	cmd.resource_id = cpu_to_le32(id);
	virtio_gpu_cmd_sync(vgtt.vgdev, &cmd, sizeof(cmd), NULL, 0, &resp, sizeof(resp), NULL);
}

/* ---- pool chunks ---- */

static int vgtt_pool_give(u32 index)
{
	struct vgtt_cmd_pool cmd = { 0 };
	struct virtio_gpu_mem_entry *ents;
	struct virtio_gpu_ctrl_hdr resp;
	struct virtio_gpu_gtt *g;
	int ret;

	/* a chunk whose blocks could not all be found keeps those it has for the next try */
	g = vgtt.pool_partial;
	vgtt.pool_partial = NULL;
	if (!g) {
		ret = vgtt_begin(VGTT_POOL_CHUNK, VGTT_POOL, &g);
		if (ret)
			return ret;
	}
	ret = vgtt_alloc_scattered(g);
	if (ret) {
		vgtt.pool_partial = g;
		return ret;
	}
	ret = vgtt_finish(g);
	if (ret) {
		vgtt_abort(g);
		return ret;
	}
	ents = vgtt_entries(g);
	if (!ents) {
		virtio_gpu_gtt_free(g);
		return -ENOMEM;
	}
	cmd.hdr.type = cpu_to_le32(VIRTIO_GPU_CMD_LKL_POOL_GIVE);
	cmd.chunk_index = cpu_to_le32(index);
	cmd.nr_entries = cpu_to_le32(g->npieces);
	ret = virtio_gpu_cmd_sync(vgtt.vgdev, &cmd, sizeof(cmd), ents, g->npieces, &resp, sizeof(resp), NULL);
	if (!ret)
		ret = vgtt_answer_errno(le32_to_cpu(resp.type));
	if (ret) {
		/* an uncertain chunk keeps its index blocked until its proof */
		if (vgtt_settle_failed(g, ret, VGTT_POOL_ID | index))
			vgtt.chunks[index] = g;
		return ret;
	}
	vgtt.chunks[index] = g;
	return 0;
}

static int vgtt_pool_take(u32 index)
{
	struct vgtt_cmd_pool cmd = { 0 };
	struct virtio_gpu_ctrl_hdr resp;
	int ret;

	cmd.hdr.type = cpu_to_le32(VIRTIO_GPU_CMD_LKL_POOL_TAKE);
	cmd.chunk_index = cpu_to_le32(index);
	ret = virtio_gpu_cmd_sync(vgtt.vgdev, &cmd, sizeof(cmd), NULL, 0, &resp, sizeof(resp), NULL);
	if (ret)
		return ret;
	if (resp.type != cpu_to_le32(VIRTIO_GPU_RESP_OK_NODATA))
		return -EBUSY;		/* still in use: kept, tried again at the next pool event */
	virtio_gpu_gtt_free(vgtt.chunks[index]);
	vgtt.chunks[index] = NULL;
	return 0;
}

/*
 * Hold `wanted` chunks (pool_lock held): GIVE into the lowest free index, or TAKE any held chunk the device can let go of (one still in use is skipped),
 * until the count matches.
 */
static int vgtt_pool_settle(void)
{
	for (;;) {
		u32 wanted, i;
		int ret;

		virtio_cread_le(vgtt.vgdev->vdev, struct virtio_gpu_lkl_config, lkl_pool_chunks_wanted, &wanted);
		wanted = min(wanted, vgtt.max_chunks);
		if (vgtt.nchunks < wanted) {
			for (i = 0; i < vgtt.max_chunks && vgtt.chunks[i]; i++)
				;
			if (i == vgtt.max_chunks)
				return -ENOSPC;
			ret = vgtt_pool_give(i);
			if (ret)
				return ret;
			vgtt.nchunks++;
		} else if (vgtt.nchunks > wanted) {
			ret = -EBUSY;
			for (i = vgtt.max_chunks; i-- > 0 && ret == -EBUSY;)
				if (vgtt.chunks[i] && !vgtt.chunks[i]->pended)
					ret = vgtt_pool_take(i);
			if (ret)
				return ret;
			vgtt.nchunks--;
		} else {
			return 0;
		}
	}
}

/* A failed GIVE is tried again after a growing delay, and at once when GPU memory is freed; a TAKE still in use waits for the next pool event. */
static void vgtt_pool_work(struct work_struct *work)
{
	int ret;

	mutex_lock(&vgtt.pool_lock);
	ret = vgtt_pool_settle();
	mutex_unlock(&vgtt.pool_lock);
	WRITE_ONCE(vgtt.pool_failed, ret && ret != -EBUSY);
	if (!READ_ONCE(vgtt.pool_failed)) {
		vgtt.pool_delay = 0;
		return;
	}
	vgtt.pool_delay = clamp(vgtt.pool_delay * 2, (unsigned long)VGTT_RETRY_MIN, (unsigned long)VGTT_RETRY_MAX);
	if (READ_ONCE(vgtt.running))
		queue_delayed_work(system_unbound_wq, &vgtt.pool_work, vgtt.pool_delay);
}

/* A new display mode: the screen pieces are cut for it. */
void virtio_gpu_gtt_display_changed(struct virtio_gpu_device *vgdev)
{
	vgtt_kick(&vgtt.refill_work);
}

void virtio_gpu_gtt_event(struct virtio_gpu_device *vgdev, u32 events)
{
	if (!READ_ONCE(vgtt.running))
		return;
	if (events & VIRTIO_GPU_EVENT_LKL_POOL)
		mod_delayed_work(system_unbound_wq, &vgtt.pool_work, 0);
	if (events & VIRTIO_GPU_EVENT_LKL_BACKING)
		queue_work(system_unbound_wq, &vgtt.backing_work);
	if (events & VIRTIO_GPU_EVENT_LKL_PROOFS)
		queue_work(vgtt.proofs_wq, &vgtt.proofs_work);
}

/* ---- probe and teardown ---- */

static int vgtt_set_limits(struct virtio_gpu_device *vgdev)
{
	struct vgtt_cmd_set_limits cmd = { 0 };
	struct virtio_gpu_ctrl_hdr resp;
	int ret;

	cmd.hdr.type = cpu_to_le32(VIRTIO_GPU_CMD_LKL_SET_LIMITS);
	cmd.game_heap_bytes = cpu_to_le64(vgtt.led.game_heap);
	cmd.gl_vram_bytes = cpu_to_le64(vgtt.led.gl_vram);
	ret = virtio_gpu_cmd_sync(vgdev, &cmd, sizeof(cmd), NULL, 0, &resp, sizeof(resp), NULL);
	if (ret)
		return ret;
	return resp.type == cpu_to_le32(VIRTIO_GPU_RESP_OK_NODATA) ? 0 : -ENODEV;
}

/*
 * At probe, before the capsets: the GPU total (the movable zone the core sized), the pool chunks the device wants now (the driver allowance), the game heap,
 * then LKL_SET_LIMITS.
 */
int virtio_gpu_gtt_init(struct virtio_gpu_device *vgdev)
{
	struct zone *mz = &NODE_DATA(numa_node_id())->node_zones[ZONE_MOVABLE];
	int ret, i;

	vgtt.vgdev = vgdev;
	spin_lock_init(&vgtt.lock);
	INIT_LIST_HEAD(&vgtt.pending);
	init_waitqueue_head(&vgtt.free_wq);
	spin_lock_init(&vgtt.sub_lock);
	for (i = 0; i < VGTT_BUDDY_ORDERS - 1; i++)
		vgtt.runs[i] = RB_ROOT_CACHED;
	spin_lock_init(&vgtt.ready_lock);
	INIT_LIST_HEAD(&vgtt.ready[0]);
	INIT_LIST_HEAD(&vgtt.ready[1]);
	INIT_LIST_HEAD(&vgtt.screens);
	INIT_DELAYED_WORK(&vgtt.refill_work, vgtt_refill_work);
	mutex_init(&vgtt.pool_lock);
	INIT_DELAYED_WORK(&vgtt.pool_work, vgtt_pool_work);
	INIT_WORK(&vgtt.backing_work, vgtt_backing_work);
	INIT_WORK(&vgtt.proofs_work, vgtt_proofs_work);

	vgtt.proofs_wq = alloc_workqueue("virtio_gpu_proofs", WQ_MEM_RECLAIM | WQ_UNBOUND, 1);
	if (!vgtt.proofs_wq)
		return -ENOMEM;
	vgtt.movable = mz;
	vgtt_ledger_init(&vgtt.led, (u64)zone_managed_pages(mz) << PAGE_SHIFT);
	if (populated_zone(mz)) {
		vgtt.mz_start = round_down(mz->zone_start_pfn, VGTT_BLOCK_PAGES);
		vgtt.mz_slots = DIV_ROUND_UP(zone_end_pfn(mz) - vgtt.mz_start, VGTT_BLOCK_PAGES);
		vgtt.mz_gpu = bitmap_zalloc(vgtt.mz_slots, GFP_KERNEL);
		if (!vgtt.mz_gpu)
			return -ENOMEM;
	}
	vgtt.max_chunks = div64_u64(vgtt.led.gpu_total, VGTT_POOL_CHUNK);
	vgtt.chunks = kvcalloc(max(vgtt.max_chunks, 1u), sizeof(*vgtt.chunks), GFP_KERNEL);
	if (!vgtt.chunks)
		return -ENOMEM;

	mutex_lock(&vgtt.pool_lock);
	ret = vgtt_pool_settle();
	mutex_unlock(&vgtt.pool_lock);
	if (ret)
		return ret;
	ret = vgtt_set_limits(vgdev);
	if (ret)
		return ret;

	vgtt.oom_nb.notifier_call = vgtt_oom_notify;
	register_oom_notifier(&vgtt.oom_nb);
	WRITE_ONCE(vgtt.running, true);
	queue_delayed_work(system_unbound_wq, &vgtt.refill_work, 0);
	queue_delayed_work(system_unbound_wq, &vgtt.pool_work, 0);	/* a change of the wanted count during probe */
	queue_work(vgtt.proofs_wq, &vgtt.proofs_work);
	return 0;
}

void virtio_gpu_gtt_fini(struct virtio_gpu_device *vgdev)
{
	struct vgtt_screen *sc, *tsc;
	struct page *page, *tmp;
	int stock;

	WRITE_ONCE(vgtt.running, false);
	unregister_oom_notifier(&vgtt.oom_nb);
	cancel_delayed_work_sync(&vgtt.refill_work);
	cancel_delayed_work_sync(&vgtt.pool_work);
	cancel_work_sync(&vgtt.backing_work);
	cancel_work_sync(&vgtt.proofs_work);
	destroy_workqueue(vgtt.proofs_wq);
	if (vgtt.pool_partial) {
		vgtt_abort(vgtt.pool_partial);
		vgtt.pool_partial = NULL;
	}
	for (stock = 0; stock < 2; stock++) {
		list_for_each_entry_safe(page, tmp, &vgtt.ready[stock], lru) {
			list_del(&page->lru);
			vgtt_block_put(page);
		}
		vgtt.nready[stock] = 0;
	}
	list_for_each_entry_safe(sc, tsc, &vgtt.screens, node) {
		list_del(&sc->node);
		vgtt_mark(sc->pfn, sc->npages, false);
		free_contig_range(sc->pfn, sc->npages);
		kfree(sc);
	}
	vgtt.nscreens = 0;
}
