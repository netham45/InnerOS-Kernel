// SPDX-License-Identifier: GPL-2.0
/*
 * GPU memory is guest Linux pages, the way an APU's GTT is system RAM.  The guest allocates the pages of every GPU buffer in the thread that asks, hands
 * their addresses to the device and waits for its answer; the host only maps what it is given.  The device commands are LKL-private (0x0fxx) and
 * synchronous (docs: the memory contract, section A).
 *
 * - Venus guest-page blobs: RESOURCE_CREATE_BLOB (HOST3D) with entries.  Only clients that read use_guest_vram from the Venus capset get a Venus context.
 *   The CPU view is the same pages, mapped write-back through the shmem helpers.
 * - virgl textures and buffers of 64 KiB or more: LKL_SIZE_3D (cached per shape), then LKL_CREATE_3D_STORAGE with the pages.  Screen-sized scanout
 *   buffers get one physically contiguous piece, a CMA area of its own, 2 MiB aligned and sized, when one can be had (virtgpu_contig.c).
 * - Pool chunks of 2 MiB the device asks for in config space (its driver-internal arena), and the CPU backing of shared window textures on first use.  What it
 *   may keep empty follows the memory there is (vgtt_pool_spare); the rest comes back.
 *
 * Other pages come from Linux only as whole 2 MiB blocks of the movable zone outside CMA; a buffer takes whole blocks, and its tail (and every buffer under 2 MiB) is cut from
 * shared blocks inside the driver, as power-of-two runs of 16 KiB units, each aligned to its size (virtgpu_gtt_policy.h: a buddy system per block).  So every
 * buffer is at most (size / 2 MiB) + 7 pieces, GPU pages never pin the zone the kernel itself needs, and a block goes back to Linux when its last run is freed.
 * Buffers are 16 KiB multiples (virgl storage: of its SIZE_3D alignment).
 *
 * Moving: a whole block of a Vulkan program's device memory can be replaced by another while the program runs (vgtt_move): nobody maps it, the device stops the GPU for a
 * moment, copies it and maps the other one at the same address (LKL_MOVE).  So the memory kept for screen images can be lent to a game and had back when an image needs it.
 *
 * Freeing: the device answers UNREF of guest-page storage at once; the pages stay the device's until their id comes back in LKL_PROOFS (the GPU can no longer
 * reach them).  An uncertain create (ERR_UNSPEC, no answer) is kept the same way.  Until then the id stays reserved and the pages stay taken.
 *
 * Limits (virtgpu_gtt_idle.h): there is no GPU memory of its own, and none that is kept for programs.  A buffer is granted from what is free when it is asked for and
 * from what nobody used in the last seconds: page cache is dropped, programs' pages are swapped out.  A freed buffer is ordinary memory again.  What does not fit is
 * ENOMEM, after a bounded wait only when memory freed moments ago would make it fit.  A GPU allocation never invokes the OOM killer, and the OOM killer waits briefly for a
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
#include <linux/shrinker.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/sizes.h>
#include <linux/swap.h>
#include <linux/virtio_config.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>
#include <asm/virtgpu_export.h>

#include "virtgpu_contig.h"
#include "virtgpu_drv.h"
#include "virtgpu_gtt_idle.h"
#include "virtgpu_gtt_policy.h"

#define VGTT_BLOCK		SZ_2M
#define VGTT_BLOCK_ORDER	(21 - PAGE_SHIFT)
#define VGTT_BLOCK_PAGES	(1UL << VGTT_BLOCK_ORDER)
#define VGTT_UNIT		SZ_16K				/* the PS5 mapping unit: the smallest piece */
#define VGTT_UNIT_PAGES		(VGTT_UNIT >> PAGE_SHIFT)
static_assert(VGTT_BUDDY_UNITS == VGTT_BLOCK / VGTT_UNIT);
#define VGTT_READY_BLOCKS	32				/* the games' stock: 64 MiB of cleared 2 MiB blocks (the desktop's: vgtt_stock_blocks) */
#define VGTT_LOOK_AGAIN		HZ				/* after no unused page cache was found for the stocks */
#define VGTT_SPARE		2
#define VGTT_REFILL_BATCH	8				/* blocks per refill run */
#define VGTT_GAME_STOCK_ROOM	(128ULL << 20)			/* the games' stock is not refilled while games may take less than this */
#define VGTT_OOM_HOLD		(5 * HZ)			/* the OOM killer waits this long for a killed process's GPU pages */
#define VGTT_BLOCK_DEADLINE	(15 * HZ)			/* a buffer makes room for its blocks this long; then it takes only what is free */
#define VGTT_BLOCK_LEND		(HZ / 2)			/* a game's block nobody found room for this long comes out of the places for screen images */
#define VGTT_BUSY_PLACES	8				/* ... which are looked at after so many other places did not empty */
#define VGTT_EVACUATE_WAIT	HZ				/* longest room is made for the blocks that leave a place (virtio_gpu_gtt_evacuate) */
#define VGTT_COPY_WAIT		(HZ / 10)			/* longest a move waits for system calls that copy from or to its blocks */
#define VGTT_SHORT_HOLD		(2 * HZ)			/* games' buffers larger than what was found then wait for no blocks for this long, or until GPU memory is freed */
#define VGTT_PENDING_YOUNG	(3 * HZ)			/* a freed buffer is "about to come back" this long */
#define VGTT_RETURN_WAIT	(HZ / 10)			/* ... and for this long a game's buffer waits for it before others are swapped out */
#define VGTT_PENDING_WAIT	(2 * HZ)			/* longest an allocation waits for it */
#define VGTT_OOM_WAIT		HZ				/* longest the OOM killer waits for it */
#define VGTT_RETRY_MIN		(HZ / 10)			/* failed refill / pool give: retry after this, doubling ... */
#define VGTT_RETRY_MAX		(2 * HZ)			/* ... up to this, and at once when GPU memory is freed */
#define VGTT_POOL_CHUNK		VGTT_BLOCK
#define VGTT_POOL_MAX		4096u
#define VGTT_POOL_ANY		0xffffffffu			/* LKL_POOL_TAKE: the chunk the device chooses */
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
	unsigned long told;	/* the most pages it could have had when Vulkan started in it, its driver's included, or since */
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
	bool window;		/* an image of a Vulkan program's window (virtio_gpu_contig_window) */
	bool moves;		/* a Vulkan program's device memory: its whole blocks can be moved (vgtt_move) */
	struct virtio_gpu_object *bo;	/* ... and whose storage it is, while it is on vgtt.movable */
	struct list_head movable;
	unsigned int turn;	/* the block vgtt_move_any looks at first */
	bool refused;		/* the device answered that it did not map the pages (a create with a ticket): they need no proof */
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

/*
 * How long a buffer that was granted may make room for its blocks: a game that waits for a slow disk goes on, one that is refused ends.
 */
struct vgtt_clock {
	unsigned long start;
	bool lend;		/* its last block came out of the places for screen images: the next one looks there first */
	bool moves;		/* the block can be moved out of there again */
};

static bool vgtt_clock_patient(const struct vgtt_clock *c)
{
	return time_before(jiffies, c->start + VGTT_BLOCK_DEADLINE);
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
	__le32 nr_entries;	/* POOL_TAKE: how many chunks the device may keep empty */
};

struct vgtt_resp_pool {
	struct virtio_gpu_ctrl_hdr hdr;
	__le32 chunk_index;
	__le32 padding;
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
	struct list_head movable;	/* buffers the device has and whose blocks can be moved */
	u64 freed_pages;		/* pages ever given back: the waiters' clock */
	wait_queue_head_t free_wq;
	struct {			/* a game's buffer was granted, but Linux found blocks for only @found bytes of it */
		u64 found, freed_pages;
		unsigned long until;
	} short_of;
	struct {			/* freed GPU memory did not come back within VGTT_RETURN_WAIT */
		u64 freed_pages;
		unsigned long until;
	} stuck;

	spinlock_t sub_lock;
	struct rb_root_cached runs[VGTT_BUDDY_ORDERS - 1];	/* shared blocks with a free run of order o, lowest address first */

	spinlock_t ready_lock;		/* the stocks */
	struct list_head ready[3];	/* 2 MiB blocks by page->lru: [0] desktop, [1] game, both cleared, [VGTT_SPARE] what emptying a place gave beside the block asked for */
	unsigned int nready[3];
	struct delayed_work refill_work;
	unsigned long refill_delay;
	struct shrinker *shrinker;	/* what the stocks have too much of */

	struct mutex told_lock;
	u64 told, gl_vram;		/* what the server last told Vulkan programs, and what it tells OpenGL ones for good */

	struct mutex pool_lock;
	struct virtio_gpu_gtt **chunks;	/* chunks[i]: index i held (or pended) */
	u32 max_chunks, nchunks;
	u32 pool_spare;			/* how many the device was told it may keep empty */
	struct delayed_work pool_work;
	unsigned long pool_delay;
	bool pool_failed;

	struct work_struct backing_work;
	struct work_struct proofs_work;
	struct workqueue_struct *proofs_wq;	/* WQ_MEM_RECLAIM: the work that returns GPU memory runs even when no new worker can be made */
	struct workqueue_struct *room_wq;	/* vgtt_crew_work */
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

/* Vulkan may start several times in a process (an overlay, DXVK beside Zink), and the first start goes on believing its number: the largest counts. */
static void vgtt_owner_tell(struct vgtt_owner *o, unsigned long pages)
{
	spin_lock(&vgtt_owner_lock);
	o->told = max(o->told, pages);
	spin_unlock(&vgtt_owner_lock);
}

/* @pages more for the process, from the moment they are granted; vgtt_owner_put takes them off again. */
static void vgtt_owner_add(struct vgtt_owner *o, unsigned long pages)
{
	spin_lock(&vgtt_owner_lock);
	o->pages += pages;
	spin_unlock(&vgtt_owner_lock);
}

/*
 * May a program have @asked more pages although others use the memory?  Up to what it was told when it started, or could have had at any
 * moment since, @room now: it believes that and mostly ends when it gets less, so others that grew since have to give way.
 */
static bool vgtt_owner_told(struct vgtt_owner *o, unsigned long asked, unsigned long room)
{
	bool told;

	spin_lock(&vgtt_owner_lock);
	o->told = max(o->told, o->pages + room);
	told = o->pages + asked <= o->told;
	spin_unlock(&vgtt_owner_lock);
	return told;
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

/* ---- what there is ---- */

/* What buffers of class @cls could get at this moment: what nobody uses (virtgpu_gtt_idle.h) and the ready blocks it may take.  Never sleeps. */
static u64 vgtt_available(enum vgtt_class cls, bool told)
{
	unsigned int ready = READ_ONCE(vgtt.nready[VGTT_SPARE]);

	if (cls != VGTT_POOL)
		ready += READ_ONCE(vgtt.nready[1]) + (cls == VGTT_GAME ? 0 : READ_ONCE(vgtt.nready[0]));
	return vgtt_idle(cls, told) + (u64)ready * VGTT_BLOCK;
}

/* ---- limits ---- */

/*
 * Freed storage younger than VGTT_PENDING_YOUNG is about to come back: its bytes, or with @blocks those that come as whole 2 MiB blocks, counted up to @enough (a level
 * is thousands of buffers, and every thread that waits asks again for each that came back).  The pending list is oldest first.  vgtt.lock held.
 */
static u64 vgtt_young_pending(u64 enough, bool blocks)
{
	struct virtio_gpu_gtt *g;
	u64 bytes = 0;

	list_for_each_entry_reverse(g, &vgtt.pending, pend) {
		if (bytes >= enough || !time_before(jiffies, g->since + VGTT_PENDING_YOUNG))
			break;
		if (!blocks)
			bytes += g->bytes;
		else if (g->blks[0].kind == VGTT_WHOLE)		/* its whole blocks come first; a screen's piece goes back to its area */
			bytes += round_down(g->bytes, VGTT_BLOCK);
	}
	return bytes;
}

/* Would a buffer of @bytes for class @cls be granted now? */
static bool vgtt_fits(enum vgtt_class cls, u64 bytes)
{
	bool fits;

	spin_lock(&vgtt.lock);
	fits = vgtt_ledger_fits(&vgtt.led, cls, bytes, vgtt_available(cls, false));
	spin_unlock(&vgtt.lock);
	return fits;
}

/*
 * A game that is refused a buffer tries smaller ones, dozens in a row and under a lock of its own (DXVK).  Only the first of them waits for blocks that do not come;
 * for a while the next ones take what is free.
 */
static bool vgtt_short_of(u64 bytes)
{
	bool is_short;

	spin_lock(&vgtt.lock);
	is_short = bytes > vgtt.short_of.found && vgtt.freed_pages == vgtt.short_of.freed_pages && time_before(jiffies, vgtt.short_of.until);
	spin_unlock(&vgtt.lock);
	return is_short;
}

static void vgtt_came_short(u64 found)
{
	spin_lock(&vgtt.lock);
	vgtt.short_of.found = found;
	vgtt.short_of.freed_pages = vgtt.freed_pages;
	vgtt.short_of.until = jiffies + VGTT_SHORT_HOLD;
	spin_unlock(&vgtt.lock);
}

/*
 * Promise @bytes to a buffer of @cls out of what Linux has or can free: at once, or, when memory freed moments ago would make it fit, after a bounded wait for it.
 * ENOMEM when there is not enough: for a game what nobody used lately and what its program was told (@owner), for all others whatever can be swapped out.  The promise
 * ends as its pages are taken (vgtt_blk_add).
 */
static int vgtt_charge(enum vgtt_class cls, u64 bytes, struct vgtt_owner *owner)
{
	unsigned long deadline = jiffies + VGTT_PENDING_WAIT;

	for (;;) {
		u64 seq, available;
		bool helps, told;
		long left;

		spin_lock(&vgtt.lock);
		available = vgtt_available(cls, cls != VGTT_GAME);
		told = cls != VGTT_GAME || vgtt_owner_told(owner, bytes >> PAGE_SHIFT, vgtt_ledger_room(&vgtt.led, available) >> PAGE_SHIFT);
		if (cls == VGTT_GAME && told)
			available = vgtt_available(cls, true);
		if (vgtt_ledger_fits(&vgtt.led, cls, bytes, available)) {
			vgtt.led.promised += bytes;
			if (owner)
				vgtt_owner_add(owner, bytes >> PAGE_SHIFT);	/* before the next request of the same program is looked at */
			spin_unlock(&vgtt.lock);
			return 0;
		}
		helps = vgtt_ledger_fits(&vgtt.led, cls, bytes, available + vgtt_young_pending(vgtt.led.promised + bytes, false));
		seq = vgtt.freed_pages;
		spin_unlock(&vgtt.lock);
		left = (long)(deadline - jiffies);
		if ((!helps && !told) || left <= 0)
			return -ENOMEM;
		left = min(left, (long)HZ / 10);	/* look again soon: what comes back wakes this, but swapping goes on too, and that may be enough first */
		if (wait_event_killable_timeout(vgtt.free_wq, READ_ONCE(vgtt.freed_pages) != seq, left) < 0)
			return -EINTR;
	}
}

/* @promised bytes were taken from Linux, or will not be; @pieces are gone. */
static void vgtt_uncharge(u64 promised, u32 pieces)
{
	spin_lock(&vgtt.lock);
	vgtt.led.promised -= promised;
	vgtt.led.pieces -= pieces;
	spin_unlock(&vgtt.lock);
}

/* ---- blocks from Linux ---- */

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
	if (stock != VGTT_SPARE)
		vgtt_kick(&vgtt.refill_work);
	return page;
}

static struct zone *vgtt_zone(enum zone_type idx)
{
	return &NODE_DATA(numa_node_id())->node_zones[idx];
}

static struct page *vgtt_block_alloc(gfp_t gfp)
{
	/* it will not move: never in the CMA areas, which screen buffers must be able to empty */
	unsigned int flags = memalloc_flags_save(PF_MEMALLOC_NOCMA);
	struct page *page = alloc_pages(gfp | __GFP_COMP | __GFP_NOWARN, VGTT_BLOCK_ORDER);

	memalloc_flags_restore(flags);
	return page;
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

/* A 2 MiB block that is free now in the movable zone, not cleared; Linux starts to make more in the background. */
static struct page *vgtt_block_free(void)
{
	struct zone *zone = vgtt_zone(ZONE_MOVABLE);
	struct page *page = NULL;

	if (!populated_zone(zone))
		return NULL;
	if (zone_watermark_ok(zone, VGTT_BLOCK_ORDER, low_wmark_pages(zone), ZONE_MOVABLE, 0))	/* or Linux goes on to the normal zone */
		page = vgtt_block_alloc((GFP_HIGHUSER_MOVABLE & ~__GFP_RECLAIM) | __GFP_NOMEMALLOC);
	else
		wakeup_kswapd(zone, GFP_HIGHUSER_MOVABLE, 0, ZONE_MOVABLE);	/* asked for free 2 MiB blocks it would swap on and on: they are made (vgtt_block_vacate) */
	if (page && page_zonenum(page) != ZONE_MOVABLE) {	/* another thread was faster */
		__free_pages(page, VGTT_BLOCK_ORDER);
		page = NULL;
	}
	return page;
}

/* Empties a place in the movable zone (virtio_gpu_vacate): the first block of it is *@page, not cleared; the others are the next ones' (VGTT_SPARE). */
static enum vgtt_vacated vgtt_block_vacate(unsigned int cost, struct page **page)
{
	struct page *blocks[VGTT_VACATE_BLOCKS];
	enum vgtt_vacated room = virtio_gpu_vacate(ZONE_MOVABLE, cost, blocks);
	unsigned int i;

	*page = NULL;
	if (room != VGTT_VACATED)
		return room;
	*page = blocks[0];
	spin_lock(&vgtt.ready_lock);
	for (i = 1; i < VGTT_VACATE_BLOCKS; i++)
		list_add_tail(&blocks[i]->lru, &vgtt.ready[VGTT_SPARE]);
	vgtt.nready[VGTT_SPARE] += VGTT_VACATE_BLOCKS - 1;
	spin_unlock(&vgtt.ready_lock);
	return room;
}

/*
 * A 2 MiB block of the normal zone, not cleared.  It is the only zone that has room for the kernel's own memory, and GPU buffers neither move nor can be swapped: the
 * last resort, and only while the kernel can still grow there (vgtt_normal_spare).  *@room: VGTT_VACATE_NOMEM if there is one, once something is reclaimed; VGTT_VACATE_BUSY: another place may do.
 */
static struct page *vgtt_block_normal(enum vgtt_vacated *room)
{
	struct page *blocks[VGTT_VACATE_BLOCKS], *page;
	enum vgtt_vacated here;
	unsigned int i;

	if (vgtt_normal_spare() <= 0)
		return NULL;
	page = vgtt_block_alloc((GFP_HIGHUSER & ~__GFP_RECLAIM) | __GFP_NOMEMALLOC);
	if (page || *room == VGTT_VACATE_NOMEM)
		return page;
	here = virtio_gpu_vacate(ZONE_NORMAL, VGTT_VACATE_ANY, blocks);
	if (here == VGTT_VACATE_NOMEM || here == VGTT_VACATE_BUSY)
		*room = here;
	if (here == VGTT_VACATED) {
		page = blocks[0];
		for (i = 1; i < VGTT_VACATE_BLOCKS; i++)
			__free_pages(blocks[i], VGTT_BLOCK_ORDER);
	}
	return page;
}

/* Linux makes room for one place to be emptied into.  False: there was nothing to free. */
static bool vgtt_reclaim(void)
{
	return lkl_reclaim_pages(pageblock_nr_pages);
}

/*
 * A game that starts a new level has just freed the old one: its memory is on the way back (vgtt.pending), and nobody has to be swapped out for it.  True: some
 * came.  Only when that is enough blocks for all that was promised: a desktop frees a window's texture every moment, and all loading threads waited for it, then made
 * room all the same.  When none comes for VGTT_RETURN_WAIT, the next buffers do not wait for it either, until some does.  A buffer waits that long in all, not for each
 * of its blocks: others may take what comes.
 */
static bool vgtt_wait_returning(const struct vgtt_clock *clock)
{
	const long whole = (long)(clock->start + VGTT_RETURN_WAIT - jiffies);
	u64 seq, need;
	bool soon;
	long left;

	if (whole <= 0)
		return false;
	spin_lock(&vgtt.lock);
	seq = vgtt.freed_pages;
	need = max_t(u64, round_up(vgtt.led.promised, VGTT_BLOCK), VGTT_BLOCK);
	soon = (seq != vgtt.stuck.freed_pages || !time_before(jiffies, vgtt.stuck.until)) && vgtt_young_pending(need, true) >= need;
	spin_unlock(&vgtt.lock);
	if (!soon)
		return false;
	left = wait_event_killable_timeout(vgtt.free_wq, READ_ONCE(vgtt.freed_pages) != seq, whole);
	if (!left && whole > VGTT_RETURN_WAIT / 2) {
		spin_lock(&vgtt.lock);
		vgtt.stuck.freed_pages = seq;
		vgtt.stuck.until = jiffies + VGTT_PENDING_YOUNG;
		spin_unlock(&vgtt.lock);
	}
	return left > 0;
}

/* ---- moving blocks ---- */

/* Block @at of @bo's storage, whose reference is held: from pfn @from to pfn @to. */
struct vgtt_move {
	struct virtio_gpu_object *bo;
	unsigned long at, from, to;
};

/* The blocks that can be moved and lie in [@pfn, @pfn + @npages): up to @max.  Not among them: those of buffers the device was not seen to have yet, and of buffers that are being freed. */
static unsigned int vgtt_moves_find(unsigned long pfn, unsigned long npages, struct vgtt_move *moves, unsigned int max)
{
	struct virtio_gpu_gtt *g;
	unsigned int n = 0;
	unsigned long i;

	spin_lock(&vgtt.lock);
	list_for_each_entry(g, &vgtt.movable, movable) {
		for (i = 0; i < g->nblks && g->blks[i].kind == VGTT_WHOLE && n < max; i++) {
			const unsigned long at = g->blks[i].pfn;

			if (at - pfn >= npages)
				continue;
			if (!kref_get_unless_zero(&g->bo->base.base.refcount))
				break;
			moves[n++] = (struct vgtt_move){ .bo = g->bo, .at = i, .from = at };
		}
		if (n == max)
			break;
	}
	spin_unlock(&vgtt.lock);
	return n;
}

/* One block that can be moved and lies in no area or place.  The buffers take turns, and the blocks of each: the last one may be in use by the program, or by the device for good. */
static bool vgtt_move_any(struct vgtt_move *move)
{
	struct virtio_gpu_gtt *g;

	spin_lock(&vgtt.lock);
	list_for_each_entry(g, &vgtt.movable, movable) {
		unsigned long whole = 0, i;

		while (whole < g->nblks && g->blks[whole].kind == VGTT_WHOLE)
			whole++;
		for (i = 0; i < whole; i++) {
			const unsigned long at = (g->turn + i) % whole;

			if (virtio_gpu_contig_has(g->blks[at].pfn))
				continue;
			if (!kref_get_unless_zero(&g->bo->base.base.refcount))
				break;
			*move = (struct vgtt_move){ .bo = g->bo, .at = at, .from = g->blks[at].pfn };
			g->turn = at + 1;
			list_move_tail(&g->movable, &vgtt.movable);
			spin_unlock(&vgtt.lock);
			return true;
		}
	}
	spin_unlock(&vgtt.lock);
	return false;
}

static void vgtt_moves_put(struct vgtt_move *moves, unsigned int n)
{
	while (n--)
		drm_gem_object_put(&moves[n].bo->base.base);
}

/* System calls that copy from or to a program's mapping hold the page meanwhile (lkl_ext_user_ram_page).  Nobody maps the block: none begins. */
static bool vgtt_block_wait_unused(unsigned long pfn)
{
	const unsigned long until = jiffies + VGTT_COPY_WAIT;
	unsigned long i;

	for (i = 0; i < VGTT_BLOCK_PAGES; i++)
		while (page_count(pfn_to_page(pfn + i)) != 1) {
			if (!time_before(jiffies, until))
				return false;
			schedule_timeout_uninterruptible(1);
		}
	return true;
}

/* LKL_MOVE: @n blocks, first where they are, each with its resource, then where they go. */
static int vgtt_move_send(const struct vgtt_move *moves, unsigned int n)
{
	struct virtio_gpu_mem_entry *ents = kvcalloc(2 * n, sizeof(*ents), GFP_KERNEL);
	struct vgtt_cmd_pool cmd = { 0 };
	struct virtio_gpu_ctrl_hdr resp;
	unsigned int i;
	int ret;

	if (!ents)
		return -ENOMEM;
	for (i = 0; i < n; i++) {
		ents[i].addr = cpu_to_le64(PFN_PHYS(moves[i].from));
		ents[i].length = cpu_to_le32(VGTT_BLOCK);
		ents[i].padding = cpu_to_le32(moves[i].bo->hw_res_handle);
		ents[n + i].addr = cpu_to_le64(PFN_PHYS(moves[i].to));
		ents[n + i].length = cpu_to_le32(VGTT_BLOCK);
	}
	cmd.hdr.type = cpu_to_le32(VIRTIO_GPU_CMD_LKL_MOVE);
	cmd.nr_entries = cpu_to_le32(2 * n);
	ret = virtio_gpu_cmd_sync(vgtt.vgdev, &cmd, sizeof(cmd), ents, 2 * n, &resp, sizeof(resp), NULL);
	return ret ? ret : vgtt_answer_errno(le32_to_cpu(resp.type));
}

/*
 * Moves blocks (vgtt_moves_find) while their program and the GPU go on.  The buffers stay locked: a program that touches one waits in its page fault.  0: all are at .to, and .from
 * is the caller's.  -EIO, -ETIMEDOUT: the device may have either, none may be used again.  Any other error: nothing was moved, .to is the caller's.  A worker only: a program that is
 * killed would leave before the answer.
 */
static int vgtt_move(struct vgtt_move *moves, unsigned int n)
{
	struct address_space *mapping = vgtt.vgdev->ddev->anon_inode->i_mapping;
	struct drm_gem_object **objs = kvcalloc(n, sizeof(*objs), GFP_KERNEL);
	struct ww_acquire_ctx ctx;
	unsigned int i, nobjs = 0;
	unsigned long k;
	int ret;

	if (!objs)
		return -ENOMEM;
	for (i = 0; i < n; i++)
		if (!i || moves[i].bo != moves[i - 1].bo)	/* a buffer's blocks come together */
			objs[nobjs++] = &moves[i].bo->base.base;
	ret = drm_gem_lock_reservations(objs, nobjs, &ctx);
	if (ret)
		goto out;
	for (i = 0; i < n && !ret; i++) {
		const struct drm_gem_shmem_object *shmem = &moves[i].bo->base;

		if (shmem->vmap_use_count || shmem->sgt || moves[i].bo->gtt->blks[moves[i].at].pfn != moves[i].from)
			ret = -EBUSY;
	}
	if (ret)
		goto unlock;
	for (i = 0; i < nobjs; i++)
		drm_vma_node_unmap(&objs[i]->vma_node, mapping);
	for (i = 0; i < n && !ret; i++)
		if (!vgtt_block_wait_unused(moves[i].from))
			ret = -EBUSY;
	if (!ret)
		ret = vgtt_move_send(moves, n);
	if (ret)
		goto unlock;
	for (i = 0; i < n; i++) {
		struct page **pages = moves[i].bo->base.pages + moves[i].at * VGTT_BLOCK_PAGES;	/* whole blocks are a buffer's first */
		struct virtio_gpu_gtt *g = moves[i].bo->gtt;

		for (k = 0; k < VGTT_BLOCK_PAGES; k++)
			pages[k] = pfn_to_page(moves[i].to + k);
		spin_lock(&vgtt.lock);
		g->blks[moves[i].at].pfn = moves[i].to;
		vgtt.led.pieces -= g->npieces;
		g->npieces = vgtt_walk(g->blks, g->nblks, NULL);
		vgtt.led.pieces += g->npieces;
		spin_unlock(&vgtt.lock);
	}
unlock:
	drm_gem_unlock_reservations(objs, nobjs, &ctx);
out:
	kvfree(objs);
	return ret;
}

static void vgtt_block_put(struct page *page)
{
	if (virtio_gpu_contig_unlend(page))
		return;
	__free_pages(page, VGTT_BLOCK_ORDER);
}

struct vgtt_move_work {
	struct work_struct work;
	struct vgtt_move move;
	int ret;
};

static void vgtt_move_one(struct work_struct *work)
{
	struct vgtt_move_work *w = container_of(work, struct vgtt_move_work, work);

	w->ret = vgtt_move(&w->move, 1);
}

/*
 * @lent, a block of a place for screen images, is for something that cannot be moved out of there again: a block small buffers share, a virgl resource.  A game's block that can
 * takes it, and this one gets that one's; when that did not work, the GPU was busy, or the program copied from the block: again with another one, while @clock allows it.  A try may keep
 * the GPU from new work until it gives up: the GPU then has as long for itself.  NULL: there is none.
 */
static struct page *vgtt_block_exchange(struct page *lent, const struct vgtt_clock *clock)
{
	struct vgtt_move_work w = { .ret = -ENOENT };
	struct page *page = NULL;

	while (vgtt_move_any(&w.move)) {
		const unsigned long began = jiffies;

		w.move.to = page_to_pfn(lent);
		INIT_WORK_ONSTACK(&w.work, vgtt_move_one);
		queue_work(system_unbound_wq, &w.work);
		flush_work(&w.work);
		destroy_work_on_stack(&w.work);
		vgtt_moves_put(&w.move, 1);
		if (!w.ret || vgtt_failure_keeps_pages(w.ret) || !vgtt_clock_patient(clock) || fatal_signal_pending(current))
			break;
		schedule_timeout_killable(max(jiffies - began, 1UL));
	}
	if (!w.ret)
		page = pfn_to_page(w.move.from);
	else if (!vgtt_failure_keeps_pages(w.ret))
		vgtt_block_put(lent);
	return page;
}

/* A block of the areas and places kept for screen images (virtio_gpu_contig_lend).  Once one took a search to get there, the rest of its buffer looks there first. */
static struct page *vgtt_block_lend(struct vgtt_clock *clock, bool last)
{
	struct page *page = virtio_gpu_contig_lend(last);

	if (page && !clock->moves)
		page = vgtt_block_exchange(page, clock);
	WRITE_ONCE(clock->lend, page && last);
	return page;
}

/*
 * A 2 MiB block for class @cls: its stock, what is free, for a window the games' stock, and for a game what games just freed.  Then, while @clock allows it, this
 * thread makes room in the movable zone: it empties the cheapest place (virtio_gpu_vacate: page cache nobody needs is dropped, the rest moves, also to the normal zone),
 * else in the normal zone.  Only when there is nowhere to move pages Linux frees page cache or swaps programs out: free memory in pieces needs no more of it.  Last,
 * for a game, the screen areas nobody uses, also when there is always another place to try and none of them empties (VGTT_BLOCK_LEND).
 * NULL: everything left is in use, or @clock is out.  Compound: the CPU mapping's fault path may take and drop references on any of its pages.
 */
static struct page *vgtt_block_make(enum vgtt_class cls, bool zero, struct vgtt_clock *clock)
{
	const unsigned long began = jiffies;
	unsigned int dry = 0, busy = 0;
	struct page *page;

	for (;;) {
		enum vgtt_vacated room;
		bool freed, late;

		page = cls == VGTT_POOL ? NULL : vgtt_ready_take(cls == VGTT_GAME ? 1 : 0);
		if (page)
			goto cleared;
		page = vgtt_ready_take(VGTT_SPARE);
		if (!page)
			page = vgtt_block_free();
		if (page)
			break;
		if (cls != VGTT_GAME && cls != VGTT_POOL)
			page = vgtt_ready_take(1);
		if (page)
			goto cleared;
		if (!vgtt_clock_patient(clock) || fatal_signal_pending(current))
			return NULL;
		if (cls == VGTT_GAME && vgtt_wait_returning(clock))
			continue;
		if (READ_ONCE(clock->lend))
			page = vgtt_block_lend(clock, true);
		if (page)
			break;
		room = vgtt_block_vacate(VGTT_VACATE_ANY, &page);
		if (page)
			break;
		if (room != VGTT_VACATE_BUSY)
			page = vgtt_block_normal(&room);
		if (page)
			break;
		late = time_after(jiffies, began + VGTT_BLOCK_LEND);
		if (room == VGTT_VACATE_BUSY) {		/* there are places not tried yet */
			if (cls == VGTT_GAME && !(++busy % VGTT_BUSY_PLACES))
				page = vgtt_block_lend(clock, late);
			if (page)
				break;
			cond_resched();
			continue;
		}
		freed = room == VGTT_VACATE_NOMEM && vgtt_reclaim();
		if (freed && ++dry % 4)
			continue;
		if (cls == VGTT_GAME)
			page = vgtt_block_lend(clock, late || !freed);
		if (page)
			break;
		if (!freed) {			/* other threads are at the same pages, or they are still being written out */
			if (vgtt_idle(cls, true) < VGTT_BLOCK)
				return NULL;
			lru_add_drain_all();	/* a page a CPU has yet to put on the lists does not move */
			schedule_timeout_killable(msecs_to_jiffies(10));
		}
	}
	if (zero)
		vgtt_clear(page_to_pfn(page), VGTT_BLOCK_PAGES);
cleared:
	return page;
}

/*
 * Room for games' blocks is made by workers, one for each CPU, and the thread that asked sleeps.  A game loads with more threads than there are CPUs: when each made room itself,
 * its other threads' computing and all the others that made room held it up, up to 350 ms for one large buffer.  The buffers take turns, block by block.  So many that some may
 * wait for something and the rest goes on; but a worker weighs as much on its CPU as all programs there together, and one that plays music came 40 ms too late: hence their nice value.
 */
#define VGTT_CREW	8
#define VGTT_CREW_NICE	5

struct vgtt_crew {
	struct vgtt_clock clock;
	enum vgtt_class cls;
	bool zero;
	spinlock_t lock;
	struct list_head pages;		/* blocks by page->lru */
	unsigned int todo, left;	/* blocks nobody has begun; those and the ones being made */
	struct completion done;
	struct vgtt_worker {
		struct work_struct work;
		struct vgtt_crew *crew;
	} worker[VGTT_CREW];
};

static unsigned int vgtt_crew_size(void)
{
	return clamp(num_online_cpus(), 2U, (unsigned int)VGTT_CREW);
}

static struct workqueue_struct *vgtt_crew_queue(void)
{
	struct workqueue_struct *wq = alloc_workqueue("virtio_gpu_room", WQ_UNBOUND, vgtt_crew_size());
	struct workqueue_attrs *attrs = alloc_workqueue_attrs();

	if (wq && attrs) {
		attrs->nice = VGTT_CREW_NICE;
		apply_workqueue_attrs(wq, attrs);	/* without the memory for it they keep the usual value */
	}
	free_workqueue_attrs(attrs);
	return wq;
}

static void vgtt_crew_work(struct work_struct *work)
{
	struct vgtt_crew *c = container_of(work, struct vgtt_worker, work)->crew;
	struct page *page;
	bool more;

	spin_lock(&c->lock);
	more = c->todo;
	if (more)
		c->todo--;
	spin_unlock(&c->lock);
	if (!more)
		return;
	page = vgtt_block_make(c->cls, c->zero, &c->clock);
	spin_lock(&c->lock);
	if (page) {
		list_add_tail(&page->lru, &c->pages);
	} else {			/* there is no more: the others are not begun */
		c->left -= c->todo;
		c->todo = 0;
	}
	more = c->todo;
	if (!--c->left)
		complete(&c->done);
	spin_unlock(&c->lock);
	if (more)
		queue_work(vgtt.room_wq, work);
}

/* Up to @n blocks for class @cls by the workers, onto @pages. */
static void vgtt_blocks_make(enum vgtt_class cls, bool zero, struct vgtt_clock *clock, unsigned int n, struct list_head *pages)
{
	struct vgtt_crew c = { .clock = *clock, .cls = cls, .zero = zero, .todo = n, .left = n };
	const unsigned int workers = min(n, vgtt_crew_size());
	unsigned int i;

	spin_lock_init(&c.lock);
	INIT_LIST_HEAD(&c.pages);
	init_completion(&c.done);
	for (i = 0; i < workers; i++) {
		c.worker[i].crew = &c;
		INIT_WORK_ONSTACK(&c.worker[i].work, vgtt_crew_work);
	}
	for (i = 0; i < workers; i++)
		queue_work(vgtt.room_wq, &c.worker[i].work);
	if (wait_for_completion_killable(&c.done))
		WRITE_ONCE(c.clock.start, jiffies - VGTT_BLOCK_DEADLINE);	/* those that are at it stop soon */
	for (i = 0; i < workers; i++) {
		cancel_work_sync(&c.worker[i].work);
		destroy_work_on_stack(&c.worker[i].work);
	}
	clock->lend = c.clock.lend;
	list_splice_tail(&c.pages, pages);
}

/* Does a block of @cls take no work? */
static bool vgtt_block_ready(enum vgtt_class cls)
{
	struct zone *zone = vgtt_zone(ZONE_MOVABLE);

	return READ_ONCE(vgtt.nready[VGTT_SPARE]) || (cls != VGTT_POOL && READ_ONCE(vgtt.nready[cls == VGTT_GAME ? 1 : 0])) ||
	       (populated_zone(zone) && zone_watermark_ok(zone, VGTT_BLOCK_ORDER, low_wmark_pages(zone), ZONE_MOVABLE, 0));
}

/* Is a block of @cls a matter for the workers?  Not when it is there, or when what games just freed is about to come: this waits for that. */
static bool vgtt_block_work(enum vgtt_class cls, const struct vgtt_clock *clock)
{
	if (cls != VGTT_GAME)
		return false;
	while (!vgtt_block_ready(cls)) {
		if (!vgtt_clock_patient(clock) || fatal_signal_pending(current))
			return false;
		if (!vgtt_wait_returning(clock))
			return true;
	}
	return false;
}

/* A 2 MiB block for class @cls, see vgtt_block_make. */
static struct page *vgtt_block_get(enum vgtt_class cls, bool zero, struct vgtt_clock *clock)
{
	struct page *page;
	LIST_HEAD(pages);

	if (!vgtt_block_work(cls, clock))
		return vgtt_block_make(cls, zero, clock);
	vgtt_blocks_make(cls, zero, clock, 1, &pages);
	page = list_first_entry_or_null(&pages, struct page, lru);
	if (page)
		list_del(&page->lru);
	return page;
}

/* Which of the @nblocks 2 MiB blocks from @start on can be moved: their bits in @map. */
void virtio_gpu_gtt_movable(unsigned long start, unsigned long nblocks, unsigned long *map)
{
	struct virtio_gpu_gtt *g;
	unsigned long i;

	spin_lock(&vgtt.lock);
	list_for_each_entry(g, &vgtt.movable, movable)
		for (i = 0; i < g->nblks && g->blks[i].kind == VGTT_WHOLE; i++) {
			const unsigned long at = (g->blks[i].pfn - start) >> VGTT_BLOCK_ORDER;

			if (at < nblocks)
				__set_bit(at, map);
		}
	spin_unlock(&vgtt.lock);
}

/*
 * The blocks in [@pfn, @pfn + @npages) that can be moved go to other memory, all or none; so much is made free first, as for a buffer of the desktop's.  Nothing new comes into that
 * range.  The screens' worker only.
 */
int virtio_gpu_gtt_evacuate(unsigned long pfn, unsigned long npages)
{
	const unsigned int max = npages >> VGTT_BLOCK_ORDER;
	struct vgtt_move *moves = kvcalloc(max, sizeof(*moves), GFP_KERNEL);
	struct vgtt_clock clock = { .start = jiffies - VGTT_BLOCK_DEADLINE + VGTT_EVACUATE_WAIT };
	unsigned int n, ready, i;
	int ret = 0;

	if (!moves)
		return -ENOMEM;
	n = vgtt_moves_find(pfn, npages, moves, max);
	for (ready = 0; ready < n; ready++) {
		struct page *page = vgtt_block_get(VGTT_SCREENS, false, &clock);

		if (!page)
			break;
		moves[ready].to = page_to_pfn(page);
	}
	if (ready < n)
		ret = -ENOMEM;
	else if (n)
		ret = vgtt_move(moves, n);
	for (i = 0; i < ready && !vgtt_failure_keeps_pages(ret); i++)
		vgtt_block_put(pfn_to_page(ret ? moves[i].to : moves[i].from));
	vgtt_moves_put(moves, n);
	kvfree(moves);
	return ret;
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
		struct vgtt_clock shared = *clock;

		s = kzalloc(sizeof(*s), GFP_KERNEL);
		if (!s)
			return NULL;
		shared.moves = false;		/* others will have parts of it */
		page = vgtt_block_get(cls, false, &shared);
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
			virtio_gpu_contig_put(b->pfn, b->npages);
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
	vgtt_uncharge(npages << PAGE_SHIFT, 0);
}

/* All whole blocks @g still needs, or as many as there are. */
static void vgtt_alloc_together(struct virtio_gpu_gtt *g, struct vgtt_clock *clock)
{
	struct page *page, *next;
	LIST_HEAD(pages);

	vgtt_blocks_make(g->cls, true, clock, (g->bytes - g->filled) / VGTT_BLOCK, &pages);
	list_for_each_entry_safe(page, next, &pages, lru) {
		list_del(&page->lru);
		vgtt_blk_add(g, page_to_pfn(page), VGTT_BLOCK_PAGES, VGTT_WHOLE, NULL);
	}
}

/*
 * Whole 2 MiB blocks, then the tail from shared blocks as its binary digits, largest first, from where @g stands: a failure keeps what was found.  A size that
 * is a multiple of a power of two up to 2 MiB comes in runs aligned to it.
 */
static int vgtt_alloc_scattered(struct virtio_gpu_gtt *g)
{
	struct vgtt_clock clock = { .start = jiffies, .moves = g->moves };

	if (g->cls == VGTT_GAME && vgtt_short_of(g->bytes))
		clock.start -= VGTT_BLOCK_DEADLINE;
	while (g->bytes - g->filled >= VGTT_BLOCK) {
		struct page *page;

		if (fatal_signal_pending(current))
			return -EINTR;
		if (g->bytes - g->filled >= 2 * VGTT_BLOCK && vgtt_block_work(g->cls, &clock)) {
			vgtt_alloc_together(g, &clock);
			if (g->bytes - g->filled < VGTT_BLOCK)
				break;
			return fatal_signal_pending(current) ? -EINTR : -ENOMEM;
		}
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

/* An empty buffer of @bytes for class @cls, which has their promise and is charged, except pool chunks, to the calling process and its memory cgroup. */
static int vgtt_begin(u64 bytes, enum vgtt_class cls, struct virtio_gpu_gtt **out)
{
	struct obj_cgroup *objcg = NULL;
	struct vgtt_owner *owner = NULL;
	struct virtio_gpu_gtt *g;
	int ret;

	if (cls != VGTT_POOL) {
		owner = vgtt_owner_get();
		if (!owner)
			return -ENOMEM;
	}
	ret = vgtt_charge(cls, bytes, owner);
	if (ret) {
		if (owner)
			vgtt_owner_put(owner, 0);
		return ret;
	}
	if (owner) {
		objcg = get_obj_cgroup_from_current();
		if (objcg && vgtt_memcg_charge(objcg, bytes)) {
			obj_cgroup_put(objcg);
			objcg = NULL;
			goto err_uncharge;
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
	INIT_LIST_HEAD(&g->movable);
	*out = g;
	return 0;

err_memcg:
	if (objcg) {
		vgtt_memcg_uncharge(objcg, bytes);
		obj_cgroup_put(objcg);
	}
err_uncharge:
	vgtt_uncharge(bytes, 0);
	if (owner)
		vgtt_owner_put(owner, bytes >> PAGE_SHIFT);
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
	vgtt_uncharge(g->bytes - g->filled, 0);
	vgtt_free_blocks(g);
	if (g->owner)
		vgtt_owner_put(g->owner, g->bytes >> PAGE_SHIFT);
	vgtt_memcg_put(g);
	kvfree(g);
}

/* A filled buffer takes its pieces. */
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
	return 0;
}

/*
 * @bytes (a multiple of 16 KiB) of cleared guest pages for class @cls.  A buffer for @screen (@bytes is then a multiple of 2 MiB) is one physically contiguous piece
 * of its own areas if one can be had, and like any other otherwise.  @moves: its owner lets its blocks be moved later (vgtt_movable).
 */
static int vgtt_alloc(u64 bytes, enum vgtt_class cls, enum vgtt_screen screen, bool moves, struct virtio_gpu_gtt **out)
{
	unsigned long npages = bytes >> PAGE_SHIFT, pfn = virtio_gpu_contig_get(screen, npages);
	struct virtio_gpu_gtt *g;
	int ret;

	/* the compositor's are never refused: what is not in the areas leaves as much of them to Linux */
	if (pfn || screen == VGTT_SCREEN_COMPOSITOR)
		cls = VGTT_SCREENS;
	ret = vgtt_begin(bytes, cls, &g);
	if (ret) {
		if (pfn)
			virtio_gpu_contig_put(pfn, npages);
		return ret;
	}
	g->moves = moves;
	if (pfn) {
		vgtt_clear(pfn, npages);
		vgtt_blk_add(g, pfn, npages, VGTT_CONTIG, NULL);
	} else {
		ret = vgtt_alloc_scattered(g);
		if (ret == -ENOMEM && cls == VGTT_GAME && !vgtt_short_of(bytes) && !fatal_signal_pending(current))
			vgtt_came_short(g->filled);
	}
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
	if (g->window)
		virtio_gpu_contig_window(false);
	vgtt_uncharge(0, g->npieces);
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
 * The host may still reach @g: its pages are never reused until @id comes back in LKL_PROOFS.  The id stays reserved and the pieces stay counted;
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

/* The device has @bo's storage: its blocks can be moved from now on, if they may be. */
static void vgtt_movable(struct virtio_gpu_object *bo)
{
	struct virtio_gpu_gtt *g = bo->gtt;

	if (!g->moves)
		return;
	spin_lock(&vgtt.lock);
	g->bo = bo;
	list_add_tail(&g->movable, &vgtt.movable);
	spin_unlock(&vgtt.lock);
}

/* UNREF of @bo was answered (or could not be sent): its storage waits for its proof.  Called from virtio_gpu_cleanup_object; bo's id stays reserved. */
void virtio_gpu_gtt_release(struct virtio_gpu_object *bo)
{
	struct virtio_gpu_gtt *g = bo->gtt;

	spin_lock(&vgtt.lock);
	list_del_init(&g->movable);
	spin_unlock(&vgtt.lock);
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
	if (g->refused) {
		virtio_gpu_gtt_free(g);
		return;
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

/* Up to @n blocks of a stock go back to Linux.  Returns how many did. */
static unsigned int vgtt_stock_give(int stock, unsigned int n)
{
	struct page *page, *tmp;
	unsigned int given = 0;
	LIST_HEAD(blocks);

	spin_lock(&vgtt.ready_lock);
	list_for_each_entry_safe(page, tmp, &vgtt.ready[stock], lru) {
		if (given == n)
			break;
		list_move(&page->lru, &blocks);
		vgtt.nready[stock]--;
		given++;
	}
	spin_unlock(&vgtt.ready_lock);
	list_for_each_entry_safe(page, tmp, &blocks, lru) {
		list_del(&page->lru);
		vgtt_block_put(page);
	}
	return given;
}

static u64 vgtt_mem_available(void)
{
	return (u64)max(si_mem_available(), 0L) << PAGE_SHIFT;
}

/* The ready blocks beyond what memory allows now: the desktop's (vgtt_stock_blocks), and the games' (vgtt_game_stock_blocks). */
static void vgtt_stock_excess(unsigned int *desktop, unsigned int *game)
{
	const u64 available = vgtt_mem_available();
	unsigned int have = READ_ONCE(vgtt.nready[0]), may = vgtt_stock_blocks(available);

	*desktop = have > may ? have - may : 0;
	have = READ_ONCE(vgtt.nready[1]) + READ_ONCE(vgtt.nready[VGTT_SPARE]);
	may = vgtt_game_stock_blocks(available, VGTT_READY_BLOCKS);
	*game = have > may ? have - may : 0;
}

/* The device's empty pool chunks cannot be had back from in here: the worker gets them. */
static unsigned long vgtt_shrink_count(struct shrinker *shrinker, struct shrink_control *sc)
{
	const u32 told = READ_ONCE(vgtt.pool_spare);
	unsigned int desktop, game;

	if (vgtt_pool_spare(vgtt_mem_available(), told) < told)
		vgtt_kick(&vgtt.pool_work);
	vgtt_stock_excess(&desktop, &game);
	return (desktop + game) * VGTT_BLOCK_PAGES ?: SHRINK_EMPTY;
}

static unsigned long vgtt_shrink_scan(struct shrinker *shrinker, struct shrink_control *sc)
{
	const unsigned int asked = DIV_ROUND_UP(sc->nr_to_scan, VGTT_BLOCK_PAGES);
	unsigned int desktop, game, n;

	vgtt_stock_excess(&desktop, &game);
	n = vgtt_stock_give(VGTT_SPARE, min(game, asked));
	n += vgtt_stock_give(1, min(game, asked) - n);
	n += vgtt_stock_give(0, min(desktop, asked - n));
	return n ? n * VGTT_BLOCK_PAGES : SHRINK_STOP;
}

/*
 * Before the OOM killer picks a victim: the stocks go back to Linux, or, when they are empty, freed GPU memory about to come back is waited for, briefly, and
 * counts as freed.
 */
static int vgtt_oom_notify(struct notifier_block *nb, unsigned long unused, void *parm)
{
	unsigned long *freed = parm;
	unsigned int given = vgtt_stock_give(0, UINT_MAX) + vgtt_stock_give(1, UINT_MAX) + vgtt_stock_give(VGTT_SPARE, UINT_MAX);
	bool young;
	u64 seq;

	if (given) {
		*freed += given * VGTT_BLOCK_PAGES;
		return NOTIFY_OK;
	}
	spin_lock(&vgtt.lock);
	young = vgtt_young_pending(1, false);
	seq = vgtt.freed_pages;
	spin_unlock(&vgtt.lock);
	if (!young)
		return NOTIFY_OK;
	wait_event_timeout(vgtt.free_wq, READ_ONCE(vgtt.freed_pages) != seq, VGTT_OOM_WAIT);
	*freed += READ_ONCE(vgtt.freed_pages) - seq;
	return NOTIFY_OK;
}

/* ---- the stocks: cleared 2 MiB blocks for the desktop and for games ---- */

/*
 * A block for a stock.  The desktop's first VGTT_STOCK_MIN are made at any price (@base: KWin gets a window buffer while a game makes the guest swap); all others
 * out of what is free and of page cache nobody uses: nothing is copied or swapped for them.
 */
static struct page *vgtt_stock_make(bool base)
{
	static unsigned long none_before;	/* no place was free of cost when the whole zone was looked at: not again until then */
	struct page *page = vgtt_ready_take(VGTT_SPARE);

	if (!page)
		page = vgtt_block_free();
	if (!page && base) {
		enum vgtt_vacated room = vgtt_block_vacate(VGTT_VACATE_ANY, &page);

		if (!page)
			page = vgtt_block_normal(&room);
		if (!page && room == VGTT_VACATE_NOMEM && vgtt_reclaim())
			vgtt_block_vacate(VGTT_VACATE_ANY, &page);
	} else if (!page && !time_before(jiffies, none_before)) {
		if (vgtt_block_vacate(0, &page) == VGTT_VACATE_NONE)
			none_before = jiffies + VGTT_LOOK_AGAIN;
	}
	if (page)
		vgtt_clear(page_to_pfn(page), VGTT_BLOCK_PAGES);
	return page;
}

/*
 * A few blocks per run, and a short pause between runs once the desktop has half of its stock: a burst, or a game that loads, is met by the blocks and by this
 * work together.  A failure retries after a growing delay, and at once when GPU memory is freed.
 */
static void vgtt_refill_work(struct work_struct *work)
{
	const u64 available = vgtt_mem_available();
	unsigned int target[2] = { vgtt_stock_blocks(available), vgtt_game_stock_blocks(available, VGTT_READY_BLOCKS) };
	unsigned int done = 0, stock;
	bool failed = false, more, low, want[2] = { true, true };

	/* near the limit a game takes the stock's last blocks, and none are put aside for it again */
	want[1] = vgtt_fits(VGTT_GAME, VGTT_GAME_STOCK_ROOM);
	for (stock = 0; stock < 2 && !failed; stock++)
		while (want[stock] && READ_ONCE(vgtt.running) && READ_ONCE(vgtt.nready[stock]) < target[stock] && done < VGTT_REFILL_BATCH) {
			const bool base = !stock && READ_ONCE(vgtt.nready[0]) < VGTT_STOCK_MIN;
			struct page *page = vgtt_stock_make(base);

			if (!page) {
				failed = base;
				if (!base)
					target[stock] = 0;	/* nothing to spare: the next buffer taken or freed asks again */
				break;
			}
			spin_lock(&vgtt.ready_lock);
			list_add_tail(&page->lru, &vgtt.ready[stock]);
			vgtt.nready[stock]++;
			spin_unlock(&vgtt.ready_lock);
			done++;
		}

	if (!READ_ONCE(vgtt.running))
		return;
	spin_lock(&vgtt.ready_lock);
	more = vgtt.nready[0] < target[0] || (want[1] && vgtt.nready[1] < target[1]);
	low = vgtt.nready[0] < target[0] / 2;
	spin_unlock(&vgtt.ready_lock);
	if (failed) {
		vgtt.refill_delay = clamp(vgtt.refill_delay * 2, (unsigned long)VGTT_RETRY_MIN, (unsigned long)VGTT_RETRY_MAX);
		queue_delayed_work(system_unbound_wq, &vgtt.refill_work, vgtt.refill_delay);
	} else {
		vgtt.refill_delay = 0;
		if (more)
			queue_delayed_work(system_unbound_wq, &vgtt.refill_work, low ? 0 : max(HZ / 100, 1));
	}
}

/* ---- Venus guest-page blobs ---- */

/*
 * Tells the server how much the calling process could hold as a game, for the heaps it reports to the next Vulkan program.  OpenGL's video memory is in the virgl
 * capset, which must not change once programs read it: it stays what was free at boot.
 */
static int vgtt_set_limits(struct virtio_gpu_device *vgdev, struct vgtt_owner *owner)
{
	struct vgtt_cmd_set_limits cmd = { 0 };
	struct virtio_gpu_ctrl_hdr resp;
	u64 heap, room = (u64)lkl_virtgpu_task_gpu_pages(current) << PAGE_SHIFT;
	int ret;

	spin_lock(&vgtt.lock);
	/* a few seconds unused are enough here (VGTT_POOL): beside a program that just started, half of memory is new and still counts as used for a game's buffer */
	room += vgtt_ledger_room(&vgtt.led, vgtt_available(VGTT_POOL, false));
	spin_unlock(&vgtt.lock);
	heap = vgtt_heap(room);
	if (owner)
		vgtt_owner_tell(owner, max(room, heap) >> PAGE_SHIFT);	/* a heap is no limit in Vulkan: a program that takes some more gets what its driver leaves */
	mutex_lock(&vgtt.told_lock);
	if (heap == vgtt.told) {
		mutex_unlock(&vgtt.told_lock);
		return 0;
	}
	cmd.hdr.type = cpu_to_le32(VIRTIO_GPU_CMD_LKL_SET_LIMITS);
	if (!vgtt.gl_vram)
		vgtt.gl_vram = heap;
	cmd.game_heap_bytes = cpu_to_le64(heap);
	cmd.gl_vram_bytes = cpu_to_le64(vgtt.gl_vram);
	ret = virtio_gpu_cmd_sync(vgdev, &cmd, sizeof(cmd), NULL, 0, &resp, sizeof(resp), NULL);
	if (!ret && resp.type != cpu_to_le32(VIRTIO_GPU_RESP_OK_NODATA))
		ret = -ENODEV;
	if (!ret)
		vgtt.told = heap;
	mutex_unlock(&vgtt.told_lock);
	return ret;
}

void virtio_gpu_gtt_caps_asked(struct virtio_gpu_fpriv *vfpriv, u32 cap_set_id, u32 size)
{
	if (cap_set_id == VIRTIO_GPU_CAPSET_VENUS && size >= VGTT_VENUS_CAPSET_GUEST_VRAM_END)
		WRITE_ONCE(vfpriv->guest_vram, true);
}

/*
 * A Venus context: only for a client that reads use_guest_vram (its memory is guest pages).  A program reads its heaps once, at its start: they are what it could
 * get at this moment, programs that can be swapped out included.  When the server does not take the number the last one stands.
 */
bool virtio_gpu_gtt_venus_allowed(struct virtio_gpu_device *vgdev, struct virtio_gpu_fpriv *vfpriv)
{
	if (!READ_ONCE(vfpriv->guest_vram))
		return false;
	if (!vfpriv->gtt_owner)
		vfpriv->gtt_owner = vgtt_owner_get();
	vgtt_set_limits(vgdev, vfpriv->gtt_owner);
	return true;
}

void virtio_gpu_gtt_postclose(struct virtio_gpu_fpriv *vfpriv)
{
	if (vfpriv->gtt_owner)
		vgtt_owner_put(vfpriv->gtt_owner, 0);
}

bool virtio_gpu_gtt_blob_wanted(struct virtio_gpu_device *vgdev, struct virtio_gpu_fpriv *vfpriv,
				const struct virtio_gpu_object_params *params)
{
	return vfpriv && (vfpriv->context_init & VIRTIO_GPU_CONTEXT_INIT_CAPSET_ID_MASK) == VIRTIO_GPU_CAPSET_VENUS &&
	       params->blob_mem == VIRTGPU_BLOB_MEM_HOST3D;
}

/* The display's size; false: there is none. */
static bool vgtt_display(struct virtio_gpu_device *vgdev, u32 *w, u32 *h)
{
	if (!vgdev->num_scanouts)
		return false;
	spin_lock(&vgdev->display_info_lock);
	*w = le32_to_cpu(vgdev->outputs[0].info.r.width);
	*h = le32_to_cpu(vgdev->outputs[0].info.r.height);
	spin_unlock(&vgdev->display_info_lock);
	return *w && *h;
}

/*
 * An image of a Vulkan program's window: the program shares it with the compositor.  A small window counts too (cursors and the like do not): games start in one, and once
 * they have filled memory no place for their fullscreen images is left (virtio_gpu_contig_window).
 */
static bool vgtt_window_blob(const struct virtio_gpu_object_params *p)
{
	return p->blob_id && (p->blob_flags & VIRTGPU_BLOB_FLAG_USE_SHAREABLE) && p->size >= SZ_256K;
}

/* Such an image in the display's tiles and size, which the host rounds to whole 2 MiB: a fullscreen window's. */
static enum vgtt_screen vgtt_screen_blob(struct virtio_gpu_device *vgdev, const struct virtio_gpu_object_params *p)
{
	u32 w, h;

	return vgtt_window_blob(p) && vgtt_display(vgdev, &w, &h) && p->size == vgtt_screen_bytes(w, h) ? VGTT_SCREEN_GAME : VGTT_SCREEN_NONE;
}

/*
 * The answer to a blob create nobody waited for.  The server keeps room for every ticket, so a refusal means that the context is lost: its program gets
 * VK_ERROR_DEVICE_LOST, and an error from every further create.
 */
static void vgtt_blob_answered(struct virtio_gpu_device *vgdev, struct virtio_gpu_vbuffer *vbuf)
{
	const struct virtio_gpu_resp_blob_id *resp = (const struct virtio_gpu_resp_blob_id *)vbuf->resp_buf;
	struct virtio_gpu_object *bo = gem_to_virtio_gpu_obj(vbuf->objs->objs[0]);
	struct virtio_gpu_tickets *tickets = vbuf->resp_cb_data;
	int ret = vgtt_answer_errno(le32_to_cpu(resp->hdr.type));

	if (!ret) {
		virtio_gpu_tickets_add(tickets, le32_to_cpu(resp->tickets), le32_to_cpu(resp->first), le32_to_cpu(resp->units));
		vgtt_movable(bo);
	} else {
		bo->created = false;	/* no UNREF: the device has no such resource */
		bo->gtt->refused = !vgtt_failure_keeps_pages(ret);
		virtio_gpu_tickets_void(tickets);
	}
	virtio_gpu_ticket_done(tickets);
}

/* The context's tickets, made with its first guest-page blob; NULL: no memory. */
static struct virtio_gpu_tickets *vgtt_tickets(struct virtio_gpu_fpriv *vfpriv)
{
	mutex_lock(&vfpriv->context_lock);
	if (!vfpriv->tickets)
		vfpriv->tickets = virtio_gpu_tickets_alloc();
	mutex_unlock(&vfpriv->context_lock);
	return vfpriv->tickets;
}

int virtio_gpu_gtt_blob_create(struct virtio_gpu_device *vgdev, struct virtio_gpu_fpriv *vfpriv,
			       struct virtio_gpu_object_params *params, struct virtio_gpu_object **bo_ptr)
{
	struct virtio_gpu_tickets *tickets = vgtt_tickets(vfpriv);
	/*
	 * Device memory is the game's; the context's rings and reply memory (blob_id 0) are its means of talking, kept with the desktop's.  So
	 * is what it shares, its window's images: a game that goes fullscreen makes new ones while its memory is full, and ends if it gets none.
	 */
	enum vgtt_class cls = params->blob_id && !(params->blob_flags & VIRTGPU_BLOB_FLAG_USE_SHAREABLE) ? VGTT_GAME : VGTT_DESKTOP;
	struct virtio_gpu_sync_late late;
	struct drm_gem_shmem_object *shmem;
	struct virtio_gpu_mem_entry *ents;
	struct virtio_gpu_object *bo;
	struct virtio_gpu_gtt *g;
	struct page **pages;
	bool window;
	u32 ticket;
	u64 size;
	int ret;

	*bo_ptr = NULL;
	if (!params->size)
		return -EINVAL;
	if (!tickets)
		return -ENOMEM;
	if (params->size > vgtt.led.total)
		return -ENOMEM;
	size = round_up(params->size, VGTT_UNIT);
	window = vgtt_window_blob(params);
	if (window)
		virtio_gpu_contig_window(true);
	ret = vgtt_alloc(size, cls, vgtt_screen_blob(vgdev, params), cls == VGTT_GAME, &g);
	if (ret) {
		if (window)
			virtio_gpu_contig_window(false);
		return ret;
	}
	g->window = window;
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
	ret = virtio_gpu_ticket_take(tickets, DIV_ROUND_UP_ULL(size, SZ_64K), &ticket);
	if (ret) {
		kvfree(pages);
		kvfree(ents);
		goto err_put_id;
	}
	if (!ticket) {
		late = (struct virtio_gpu_sync_late){ .fn = vgtt_create_late, .ptr = g, .id = bo->hw_res_handle };
		ret = virtio_gpu_cmd_resource_create_blob_sync(vgdev, bo, params, ents, g->npieces, &late, tickets);
		if (ret) {
			kvfree(pages);
			/* the waiter left: @g and the id are vgtt_create_late's */
			if (!virtio_gpu_sync_left(ret) && !vgtt_settle_failed(g, ret, bo->hw_res_handle))
				virtio_gpu_resource_id_put(vgdev, bo->hw_res_handle);
			drm_gem_shmem_free(shmem);
			return ret == -EIO ? -ENODEV : ret;
		}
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
	if (ticket) {
		/* from here on the answer may come at any time */
		ret = virtio_gpu_cmd_resource_create_blob_ticket(vgdev, bo, params, ents, g->npieces, ticket, vgtt_blob_answered, tickets);
		if (ret) {
			g->refused = true;
			virtio_gpu_tickets_add(tickets, 1, ticket, DIV_ROUND_UP_ULL(size, SZ_64K));	/* not used: it was never sent */
			virtio_gpu_ticket_done(tickets);
			drm_gem_object_put(&bo->base.base);
			return ret;
		}
	} else {
		vgtt_movable(bo);
	}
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

/* Whose buffer of exactly the display's size this is: the display shows that in place when it is one piece.  The compositor puts a fullscreen program's on it. */
static enum vgtt_screen vgtt_screen_user(struct virtio_gpu_device *vgdev, const struct virtio_gpu_object_params *p)
{
	u32 w, h;

	if (p->target != PIPE_TEXTURE_2D || !(p->bind & (VIRGL_BIND_SCANOUT | VIRGL_BIND_SHARED)) || p->venus || !vgtt_display(vgdev, &w, &h) ||
	    p->width != w || p->height != h)
		return VGTT_SCREEN_NONE;
	if (!(p->bind & VIRGL_BIND_SCANOUT))
		return p->display_server ? VGTT_SCREEN_NONE : VGTT_SCREEN_SHARED;
	return p->display_server ? VGTT_SCREEN_COMPOSITOR : VGTT_SCREEN_PROGRAM;
}

/* The guest storage of a virgl resource, or *gtt_ptr = NULL when it gets none (under 64 KiB, or the host wants none). */
int virtio_gpu_gtt_storage_3d(struct virtio_gpu_device *vgdev, struct virtio_gpu_object_params *params,
			      struct virtio_gpu_gtt **gtt_ptr)
{
	u64 bytes, piece = SZ_64K;
	enum vgtt_screen screen;
	u32 alignment;
	int ret;

	*gtt_ptr = NULL;
	if (!vgtt_maybe_big(params))
		return 0;
	ret = vgtt_size_3d(vgdev, params, &bytes, &alignment);
	if (ret)
		return ret;
	if (bytes < SZ_64K)
		return 0;
	if (bytes > vgtt.led.total)
		return -ENOMEM;
	if (alignment > SZ_64K)
		piece = min_t(u64, VGTT_BLOCK, roundup_pow_of_two(alignment));
	screen = vgtt_screen_user(vgdev, params);
	if (screen)
		piece = VGTT_BLOCK;		/* VideoOut shows it in place: 2 MiB aligned and sized */
	return vgtt_alloc(round_up(bytes, piece), params->venus ? VGTT_GAME : VGTT_DESKTOP, screen, false, gtt_ptr);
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

	ret = vgtt_begin(VGTT_POOL_CHUNK, VGTT_POOL, &g);
	if (ret)
		return ret;
	ret = vgtt_alloc_scattered(g);
	if (!ret)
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

/* A chunk the device has empty beyond the @spare it may keep.  EBUSY: there is none. */
static int vgtt_pool_take(u32 spare)
{
	struct vgtt_cmd_pool cmd = { 0 };
	struct vgtt_resp_pool resp;
	u32 index;
	int ret;

	cmd.hdr.type = cpu_to_le32(VIRTIO_GPU_CMD_LKL_POOL_TAKE);
	cmd.chunk_index = cpu_to_le32(VGTT_POOL_ANY);
	cmd.nr_entries = cpu_to_le32(spare);
	ret = virtio_gpu_cmd_sync(vgtt.vgdev, &cmd, sizeof(cmd), NULL, 0, &resp, sizeof(resp), NULL);
	if (ret)
		return ret;
	if (resp.hdr.type == cpu_to_le32(VIRTIO_GPU_RESP_OK_NODATA))
		return -EBUSY;
	index = le32_to_cpu(resp.chunk_index);
	if (resp.hdr.type != cpu_to_le32(VIRTIO_GPU_RESP_LKL_POOL_CHUNK) || index >= vgtt.max_chunks || !vgtt.chunks[index] || vgtt.chunks[index]->pended)
		return -EIO;
	virtio_gpu_gtt_free(vgtt.chunks[index]);
	vgtt.chunks[index] = NULL;
	return 0;
}

static u32 vgtt_pool_wanted(void)
{
	u32 wanted;

	virtio_cread_le(vgtt.vgdev->vdev, struct virtio_gpu_lkl_config, lkl_pool_chunks_wanted, &wanted);
	return min(wanted, vgtt.max_chunks);
}

/*
 * Hold `wanted` chunks (pool_lock held): GIVE into the lowest free index, or TAKE what the device has empty, until the count matches.  With less memory than before the
 * device is told to keep fewer empty, with more to keep more, once it uses those it has: then it wants another number, and its next event says which.
 */
static int vgtt_pool_settle(void)
{
	const u32 told = vgtt.pool_spare;
	u32 spare = READ_ONCE(vgtt.running) ? vgtt_pool_spare(vgtt_mem_available(), told) : told;

	if (spare > told && vgtt_pool_wanted() <= vgtt.nchunks)
		spare = told;
	while (spare != told) {
		int ret = vgtt_pool_take(spare);

		if (!ret) {
			vgtt.nchunks--;
			continue;
		}
		if (ret != -EBUSY)
			return ret;
		WRITE_ONCE(vgtt.pool_spare, spare);
		if (spare < told)
			return 0;
		break;
	}
	for (;;) {
		const u32 wanted = vgtt_pool_wanted();
		u32 i;
		int ret;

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
			ret = vgtt_pool_take(spare);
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

/*
 * At probe, before the capsets: the pool chunks the device wants now (the driver allowance), then LKL_SET_LIMITS with what games are told.
 */
int virtio_gpu_gtt_init(struct virtio_gpu_device *vgdev)
{
	int ret, i;

	vgtt.vgdev = vgdev;
	spin_lock_init(&vgtt.lock);
	vgtt.short_of.until = jiffies;
	INIT_LIST_HEAD(&vgtt.pending);
	INIT_LIST_HEAD(&vgtt.movable);
	init_waitqueue_head(&vgtt.free_wq);
	spin_lock_init(&vgtt.sub_lock);
	for (i = 0; i < VGTT_BUDDY_ORDERS - 1; i++)
		vgtt.runs[i] = RB_ROOT_CACHED;
	spin_lock_init(&vgtt.ready_lock);
	INIT_LIST_HEAD(&vgtt.ready[0]);
	INIT_LIST_HEAD(&vgtt.ready[1]);
	INIT_LIST_HEAD(&vgtt.ready[VGTT_SPARE]);
	INIT_DELAYED_WORK(&vgtt.refill_work, vgtt_refill_work);
	mutex_init(&vgtt.told_lock);
	mutex_init(&vgtt.pool_lock);
	INIT_DELAYED_WORK(&vgtt.pool_work, vgtt_pool_work);
	INIT_WORK(&vgtt.backing_work, vgtt_backing_work);
	INIT_WORK(&vgtt.proofs_work, vgtt_proofs_work);

	vgtt.proofs_wq = alloc_workqueue("virtio_gpu_proofs", WQ_MEM_RECLAIM | WQ_UNBOUND, 1);
	vgtt.room_wq = vgtt_crew_queue();
	if (!vgtt.proofs_wq || !vgtt.room_wq)
		return -ENOMEM;
	vgtt.led.total = (u64)totalram_pages() << PAGE_SHIFT;
	vgtt.max_chunks = min_t(u64, div64_u64(vgtt.led.total, VGTT_POOL_CHUNK), VGTT_POOL_MAX);
	vgtt.pool_spare = VGTT_POOL_SPARE_MAX;
	vgtt.chunks = kvcalloc(max(vgtt.max_chunks, 1u), sizeof(*vgtt.chunks), GFP_KERNEL);
	if (!vgtt.chunks)
		return -ENOMEM;

	mutex_lock(&vgtt.pool_lock);
	ret = vgtt_pool_settle();
	mutex_unlock(&vgtt.pool_lock);
	if (ret)
		return ret;
	ret = vgtt_set_limits(vgdev, NULL);
	if (ret)
		return ret;

	vgtt.shrinker = shrinker_alloc(0, "virtio-gpu-stock");
	if (!vgtt.shrinker)
		return -ENOMEM;
	vgtt.shrinker->count_objects = vgtt_shrink_count;
	vgtt.shrinker->scan_objects = vgtt_shrink_scan;
	vgtt.shrinker->batch = VGTT_BLOCK_PAGES;
	shrinker_register(vgtt.shrinker);
	vgtt.oom_nb.notifier_call = vgtt_oom_notify;
	register_oom_notifier(&vgtt.oom_nb);
	vgtt_idle_start();
	WRITE_ONCE(vgtt.running, true);
	queue_delayed_work(system_unbound_wq, &vgtt.refill_work, 0);
	queue_delayed_work(system_unbound_wq, &vgtt.pool_work, 0);	/* a change of the wanted count during probe */
	queue_work(vgtt.proofs_wq, &vgtt.proofs_work);
	return 0;
}

void virtio_gpu_gtt_fini(struct virtio_gpu_device *vgdev)
{
	WRITE_ONCE(vgtt.running, false);
	vgtt_idle_stop();
	unregister_oom_notifier(&vgtt.oom_nb);
	shrinker_free(vgtt.shrinker);
	cancel_delayed_work_sync(&vgtt.refill_work);
	cancel_delayed_work_sync(&vgtt.pool_work);
	cancel_work_sync(&vgtt.backing_work);
	cancel_work_sync(&vgtt.proofs_work);
	destroy_workqueue(vgtt.proofs_wq);
	destroy_workqueue(vgtt.room_wq);
	vgtt_stock_give(0, UINT_MAX);
	vgtt_stock_give(1, UINT_MAX);
	vgtt_stock_give(VGTT_SPARE, UINT_MAX);
	virtio_gpu_contig_fini();
}
