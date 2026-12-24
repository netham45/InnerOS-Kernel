// SPDX-License-Identifier: GPL-2.0
/*
 * Physically contiguous pieces of the movable zone for screen buffers (virtgpu_gtt.c): the display shows a buffer in place only when it is one piece.
 *
 * VGTT_SCREEN_PIECES pieces of the display's buffer size are set aside while the zone is still empty and kept for the driver's life: a screen buffer takes one,
 * gives it back when it is freed, and a worker finds a new one meanwhile.  VGTT_SCREEN_RESERVE of them only go to buffers made for scanout: the windows of
 * programs as large as the screen would take them all, and the compositor's next set of buffers (a mode change) would find none.
 *
 * Finding a piece: every 2 MiB slot of the zone is known to hold GPU memory (it cannot move), to be free, or neither.  Of the positions without GPU memory the
 * one with the most free slots is tried, so that the least has to be migrated.  The slot whose pages did not migrate is remembered and its positions are left
 * out until nothing else is left to try, so each search goes on where the last one failed.
 */
#include <linux/bitmap.h>
#include <linux/gfp.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/mutex.h>
#include <linux/pfn.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>

#include "virtgpu_contig.h"

#define SLOT_ORDER	(21 - PAGE_SHIFT)
#define SLOT_PAGES	(1UL << SLOT_ORDER)

static struct {
	unsigned long start, slots;	/* the zone in 2 MiB slots; 0 slots: no movable zone, no pieces */
	unsigned long *gpu;		/* slots holding GPU pages, and those not wholly in the zone */
	struct mutex search;		/* one search at a time: two would fail on each other's isolated pages */
	unsigned long *stuck;		/* @search: slots with pages that did not migrate */
	unsigned long *free;		/* @search: scratch, the slots free at the last look */

	spinlock_t lock;		/* the kept pieces */
	struct list_head kept;		/* their first pages by page->lru */
	unsigned int nkept;
	unsigned long npages;		/* their size; 0: none wanted */
} contig;

void virtio_gpu_contig_mark(unsigned long pfn, unsigned long npages, bool gpu)
{
	unsigned long s, e;

	if (pfn < contig.start || pfn >= contig.start + (contig.slots << SLOT_ORDER))
		return;
	s = (pfn - contig.start) >> SLOT_ORDER;
	e = min((pfn + npages - 1 - contig.start) >> SLOT_ORDER, contig.slots - 1);
	for (; s <= e; s++) {
		if (gpu)
			set_bit(s, contig.gpu);
		else
			clear_bit(s, contig.gpu);
	}
}

/* Is the slot inside one free block?  Read without the zone's lock: a wrong answer only makes a position look better or worse than it is. */
static bool contig_slot_free(unsigned long slot)
{
	unsigned long pfn = contig.start + (slot << SLOT_ORDER);
	unsigned int order;

	for (order = SLOT_ORDER; order <= MAX_PAGE_ORDER; order++) {
		unsigned long head = round_down(pfn, 1UL << order);
		struct page *page;

		if (head < contig.start || !pfn_valid(head))
			break;
		page = pfn_to_page(head);
		if (PageBuddy(page) && READ_ONCE(page_private(page)) >= order)
			return true;
	}
	return false;
}

/* The position of @n slots with no GPU or stuck slot and the most free ones; contig.slots when there is none. */
static unsigned long contig_best(unsigned long n)
{
	unsigned long slot, best = contig.slots;
	long blocked = 0, nfree = 0, most = -1;

	for (slot = 0; slot < contig.slots; slot++) {
		if (!test_bit(slot, contig.gpu) && contig_slot_free(slot)) {
			__set_bit(slot, contig.free);
			__clear_bit(slot, contig.stuck);
		} else {
			__clear_bit(slot, contig.free);
			if (test_bit(slot, contig.gpu))
				__set_bit(slot, contig.stuck);	/* one answer for the whole pass; dropped again below */
		}
	}
	for (slot = 0; slot < contig.slots; slot++) {
		blocked += test_bit(slot, contig.stuck);
		nfree += test_bit(slot, contig.free);
		if (slot >= n) {
			blocked -= test_bit(slot - n, contig.stuck);
			nfree -= test_bit(slot - n, contig.free);
		}
		if (slot + 1 >= n && !blocked && nfree > most) {
			most = nfree;
			best = slot + 1 - n;
			if (nfree == n)
				break;
		}
	}
	bitmap_andnot(contig.stuck, contig.stuck, contig.gpu, contig.slots);
	return best;
}

/* One try at a piece of @npages: its first page, 0 when the position did not come free (*@more: others are left), not cleared. */
static unsigned long contig_try(unsigned long npages, bool *more)
{
	unsigned long n = npages >> SLOT_ORDER, slot, pfn = 0, s;

	mutex_lock(&contig.search);
	slot = contig_best(n);
	*more = slot < contig.slots;
	if (!*more) {
		bitmap_zero(contig.stuck, contig.slots);	/* everything was tried: what was stuck may have moved by the next search */
		goto out;
	}
	pfn = contig.start + (slot << SLOT_ORDER);
	if (!alloc_contig_range(pfn, pfn + npages, MIGRATE_MOVABLE, GFP_HIGHUSER_MOVABLE | __GFP_NOWARN)) {
		virtio_gpu_contig_mark(pfn, npages, true);
		goto out;
	}
	pfn = 0;
	/* pages migrate in address order: the first slot that is not free now holds the page that did not */
	for (s = slot; s < slot + n - 1 && contig_slot_free(s); s++)
		;
	__set_bit(s, contig.stuck);
out:
	mutex_unlock(&contig.search);
	return pfn;
}

static unsigned long contig_kept_take(unsigned long npages, bool scanout)
{
	unsigned long pfn = 0;

	spin_lock(&contig.lock);
	if (npages == contig.npages && contig.nkept > (scanout ? 0 : VGTT_SCREEN_RESERVE)) {
		struct page *page = list_first_entry(&contig.kept, struct page, lru);

		list_del(&page->lru);
		contig.nkept--;
		pfn = page_to_pfn(page);
	}
	spin_unlock(&contig.lock);
	return pfn;
}

/* The first page of @npages (a multiple of 2 MiB) in one piece, 2 MiB aligned and not cleared, or 0.  @scanout: made to be shown, it may take the last pieces. */
unsigned long virtio_gpu_contig_get(unsigned long npages, bool scanout)
{
	unsigned long pfn;
	bool more = contig.slots;
	int tries;

	for (tries = 0;; tries++) {
		pfn = contig_kept_take(npages, scanout);
		if (pfn || !more || tries == VGTT_CONTIG_TRIES)
			return pfn;
		pfn = contig_try(npages, &more);
		if (pfn)
			return pfn;
		cond_resched();
	}
}

static void contig_release(unsigned long pfn, unsigned long npages)
{
	virtio_gpu_contig_mark(pfn, npages, false);
	free_contig_range(pfn, npages);
}

void virtio_gpu_contig_put(unsigned long pfn, unsigned long npages)
{
	bool keep;

	spin_lock(&contig.lock);
	keep = npages == contig.npages && contig.nkept < VGTT_SCREEN_PIECES;
	if (keep) {
		list_add(&pfn_to_page(pfn)->lru, &contig.kept);
		contig.nkept++;
	}
	spin_unlock(&contig.lock);
	if (!keep)
		contig_release(pfn, npages);
}

/* The size of the pieces to keep, in pages (0: none).  Kept pieces of another size go back to Linux. */
void virtio_gpu_contig_keep(unsigned long npages)
{
	struct page *page, *tmp;
	unsigned long old;
	LIST_HEAD(drop);

	spin_lock(&contig.lock);
	old = contig.npages;
	if (old != npages) {
		contig.npages = npages;
		list_splice_init(&contig.kept, &drop);
		contig.nkept = 0;
	}
	spin_unlock(&contig.lock);
	list_for_each_entry_safe(page, tmp, &drop, lru)
		contig_release(page_to_pfn(page), old);
}

/* Finds one missing piece.  0: none is missing now; 1: others are; -EBUSY: this position did not come free, try again; -ENOSPC: no position is left. */
int virtio_gpu_contig_refill(void)
{
	unsigned long npages = READ_ONCE(contig.npages), pfn;
	bool more;

	if (!contig.slots || !npages || READ_ONCE(contig.nkept) >= VGTT_SCREEN_PIECES)
		return 0;
	pfn = contig_try(npages, &more);
	if (!pfn)
		return more ? -EBUSY : -ENOSPC;
	virtio_gpu_contig_put(pfn, npages);
	return READ_ONCE(contig.nkept) < VGTT_SCREEN_PIECES;
}

int virtio_gpu_contig_init(struct zone *mz)
{
	unsigned long slot, pfn;

	mutex_init(&contig.search);
	spin_lock_init(&contig.lock);
	INIT_LIST_HEAD(&contig.kept);
	if (!populated_zone(mz))
		return 0;
	contig.start = round_down(mz->zone_start_pfn, SLOT_PAGES);
	contig.slots = DIV_ROUND_UP(zone_end_pfn(mz) - contig.start, SLOT_PAGES);
	contig.gpu = bitmap_zalloc(contig.slots, GFP_KERNEL);
	contig.stuck = bitmap_zalloc(contig.slots, GFP_KERNEL);
	contig.free = bitmap_zalloc(contig.slots, GFP_KERNEL);
	if (!contig.gpu || !contig.stuck || !contig.free) {
		virtio_gpu_contig_fini();
		return -ENOMEM;
	}
	for (slot = 0; slot < contig.slots; slot++) {
		pfn = contig.start + (slot << SLOT_ORDER);
		if (pfn < mz->zone_start_pfn || pfn + SLOT_PAGES > zone_end_pfn(mz))
			__set_bit(slot, contig.gpu);
	}
	return 0;
}

/* Every piece that was taken is back. */
void virtio_gpu_contig_fini(void)
{
	virtio_gpu_contig_keep(0);
	contig.slots = 0;
	bitmap_free(contig.gpu);
	bitmap_free(contig.stuck);
	bitmap_free(contig.free);
	contig.gpu = contig.stuck = contig.free = NULL;
}
