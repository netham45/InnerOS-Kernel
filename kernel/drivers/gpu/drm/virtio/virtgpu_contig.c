// SPDX-License-Identifier: GPL-2.0
/*
 * Physically contiguous memory for screen buffers (virtgpu_gtt.c): the display shows a buffer in place only when it is one piece.
 *
 * The pieces are CMA areas at the start of the movable zone, reserved at boot for the display the core names (lkl_screen=WxH): one swapchain of its largest
 * mode and one more buffer.  Linux uses them for movable pages as long as no screen buffer needs them; GPU blocks, which cannot move, are allocated outside
 * (PF_MEMALLOC_NOCMA, vgtt_block_alloc), and long-term pins leave by themselves (FOLL_LONGTERM).  Each piece is an area of its own: in a common one a single
 * page that does not move would make cma_alloc try every 2 MiB offset around it.
 *
 * Emptying a piece means copying up to 32 MiB elsewhere, and waiting for pages under I/O.  A worker does it: the first buffer of a swapchain makes it empty a
 * whole swapchain's pieces, so the next buffers find theirs ready.  A buffer waits VGTT_CONTIG_WAIT at most, then it is made of ordinary GPU blocks, which the
 * host composites.  Pieces nobody took and pieces given back stay ready for VGTT_CONTIG_LINGER (a compositor that takes a mode change back wants them again)
 * and then return to Linux.
 */
#include <linux/cma.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/pfn.h>
#include <linux/sched/mm.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "virtgpu_contig.h"

#define PIECE_ORDER	(21 - PAGE_SHIFT)	/* 2 MiB: the alignment of a piece, and the areas' unit */

static struct cma *areas[VGTT_CONTIG_PIECES] __ro_after_init;	/* one per piece; none without a display or a movable zone to put them in */

static void contig_fill_work(struct work_struct *work);
static void contig_expire_work(struct work_struct *work);

static struct {
	spinlock_t lock;
	struct list_head ready;		/* emptied pieces nobody uses: their first pages by page->lru */
	unsigned int nready;
	unsigned long npages;		/* the size of the ready pieces */
	unsigned int todo;		/* pieces the worker still has to empty */
	bool filling;			/* the worker is at it */
	unsigned long expires;		/* the ready pieces go back to Linux then */
	wait_queue_head_t wait;
	struct work_struct fill;
	struct delayed_work expire;
} contig = {
	.lock = __SPIN_LOCK_UNLOCKED(contig.lock),
	.ready = LIST_HEAD_INIT(contig.ready),
	.wait = __WAIT_QUEUE_HEAD_INITIALIZER(contig.wait),
	.fill = __WORK_INITIALIZER(contig.fill, contig_fill_work),
	.expire = __DELAYED_WORK_INITIALIZER(contig.expire, contig_expire_work, 0),
};

static unsigned int screen_width __initdata, screen_height __initdata;

static int __init contig_screen_param(char *arg)
{
	if (!arg || sscanf(arg, "%ux%u", &screen_width, &screen_height) != 2 || screen_width > 16384 || screen_height > 16384)
		screen_width = screen_height = 0;
	return 0;
}
early_param("lkl_screen", contig_screen_param);

/* Called once by the architecture when the zones are laid out and before their pages are given to the page allocator. */
void __init virtio_gpu_contig_reserve(void)
{
	const struct zone *mz = &NODE_DATA(0)->node_zones[ZONE_MOVABLE];
	phys_addr_t base = ALIGN(PFN_PHYS((phys_addr_t)mz->zone_start_pfn), CMA_MIN_ALIGNMENT_BYTES);
	phys_addr_t size = ALIGN((phys_addr_t)vgtt_screen_bytes(screen_width, screen_height), CMA_MIN_ALIGNMENT_BYTES);
	int i;

	if (!size || !mz->spanned_pages || base + 4 * VGTT_CONTIG_PIECES * size > PFN_PHYS((phys_addr_t)zone_end_pfn(mz)))
		return;		/* screen buffers are then ordinary GPU blocks */
	for (i = 0; i < VGTT_CONTIG_PIECES; i++, base += size) {
		if (memblock_reserve(base, size))
			return;
		if (cma_init_reserved_mem(base, size, PIECE_ORDER, "screen", &areas[i])) {
			memblock_phys_free(base, size);
			areas[i] = NULL;
			return;
		}
	}
}

static void contig_release(struct page *page, unsigned long npages)
{
	int i;

	for (i = 0; i < VGTT_CONTIG_PIECES; i++)
		if (areas[i] && cma_release(areas[i], page, npages))
			return;
}

static struct page *contig_take_locked(unsigned long npages)
{
	struct page *page;

	if (!contig.nready || contig.npages != npages)
		return NULL;
	page = list_first_entry(&contig.ready, struct page, lru);
	list_del(&page->lru);
	contig.nready--;
	return page;
}

static struct page *contig_take(unsigned long npages)
{
	struct page *page;

	spin_lock(&contig.lock);
	page = contig_take_locked(npages);
	spin_unlock(&contig.lock);
	return page;
}

/* The ready pieces go back to Linux. */
static void contig_drop(void)
{
	struct page *page, *tmp;
	unsigned long npages;
	LIST_HEAD(drop);

	spin_lock(&contig.lock);
	list_splice_init(&contig.ready, &drop);
	contig.nready = 0;
	npages = contig.npages;
	spin_unlock(&contig.lock);
	list_for_each_entry_safe(page, tmp, &drop, lru)
		contig_release(page, npages);
}

/* @page, @npages long, is ready for the next buffer of that size; false: pieces of another size are kept now. */
static bool contig_ready(struct page *page, unsigned long npages)
{
	bool same;

	spin_lock(&contig.lock);
	same = contig.npages == npages;
	if (same) {
		list_add(&page->lru, &contig.ready);
		contig.nready++;
		contig.expires = jiffies + VGTT_CONTIG_LINGER;
	}
	spin_unlock(&contig.lock);
	if (same) {
		wake_up_all(&contig.wait);
		queue_delayed_work(system_unbound_wq, &contig.expire, VGTT_CONTIG_LINGER);
	}
	return same;
}

static void contig_fill_work(struct work_struct *work)
{
	/* what is moved out of one piece must not go into the next */
	unsigned int flags = memalloc_flags_save(PF_MEMALLOC_NOCMA);
	unsigned long npages;
	struct page *page;
	int i;

	for (i = 0; i < VGTT_CONTIG_PIECES; i++) {
		spin_lock(&contig.lock);
		npages = contig.npages;
		if (!contig.todo) {
			spin_unlock(&contig.lock);
			break;
		}
		spin_unlock(&contig.lock);

		page = cma_alloc(areas[i], npages, PIECE_ORDER, true);
		if (!page)
			continue;	/* in use, or a page in it did not move */
		spin_lock(&contig.lock);
		contig.todo--;
		spin_unlock(&contig.lock);
		if (!contig_ready(page, npages))
			contig_release(page, npages);
	}
	memalloc_flags_restore(flags);
	spin_lock(&contig.lock);
	contig.todo = 0;
	contig.filling = false;
	spin_unlock(&contig.lock);
	wake_up_all(&contig.wait);
}

static void contig_expire_work(struct work_struct *work)
{
	long left = (long)(READ_ONCE(contig.expires) - jiffies);

	if (left > 0)
		queue_delayed_work(system_unbound_wq, &contig.expire, left);
	else
		contig_drop();
}

/*
 * The first page of @npages (a multiple of 2 MiB) in one piece, 2 MiB aligned and not cleared, or 0 when none can be had soon: the areas are in use, or their
 * pages take too long to move.
 */
unsigned long virtio_gpu_contig_get(unsigned long npages)
{
	struct page *page;
	bool other;

	if (!areas[0])
		return 0;
	spin_lock(&contig.lock);
	other = contig.npages != npages && contig.nready;
	spin_unlock(&contig.lock);
	if (other)
		contig_drop();

	spin_lock(&contig.lock);
	if (!contig.nready)
		contig.npages = npages;
	page = contig_take_locked(npages);
	if (!page && contig.npages == npages && !contig.filling) {
		contig.todo = VGTT_CONTIG_CHAIN;
		contig.filling = true;
		queue_work(system_unbound_wq, &contig.fill);
	}
	spin_unlock(&contig.lock);
	if (!page) {
		wait_event_killable_timeout(contig.wait, (page = contig_take(npages)) || !READ_ONCE(contig.filling), VGTT_CONTIG_WAIT);
		if (!page)
			page = contig_take(npages);	/* the worker's last piece may have come after the look and before it was seen to end */
	}
	return page ? page_to_pfn(page) : 0;
}

void virtio_gpu_contig_put(unsigned long pfn, unsigned long npages)
{
	if (!contig_ready(pfn_to_page(pfn), npages))
		contig_release(pfn_to_page(pfn), npages);
}

/* No buffer is left, and none is asked for. */
void virtio_gpu_contig_fini(void)
{
	cancel_work_sync(&contig.fill);
	contig_drop();
	cancel_delayed_work_sync(&contig.expire);
}
