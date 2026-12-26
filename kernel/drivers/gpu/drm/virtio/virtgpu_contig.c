// SPDX-License-Identifier: GPL-2.0
/*
 * Physically contiguous memory for screen buffers (virtgpu_gtt.c): the display shows a buffer in place only when it is one piece.
 *
 * The pieces are CMA areas at the start of the movable zone, reserved at boot for the display the core names (lkl_screen=WxH), one area each: in a common one a
 * single page that does not move would make cma_alloc try every 2 MiB offset around it.  Linux uses them for movable pages as long as no screen buffer needs
 * them; GPU blocks, which cannot move, are allocated outside (PF_MEMALLOC_NOCMA, vgtt_block_alloc) and do not count them as GPU memory, and long-term pins
 * leave by themselves (FOLL_LONGTERM).
 *
 * At a change of mode the compositor makes the new swapchain while it still holds the old one: two swapchains are always there for it, whatever programs do.
 * Programs share VGTT_CONTIG_PROGRAMS more: a fullscreen GL window goes to the display without a copy too.  Xwayland makes buffers of its own beside those of an
 * X11 program, which the display never shows: buffers that are not marked for scanout get none while a program's marked ones have some.
 *
 * Emptying a piece means copying up to 32 MiB elsewhere, and waiting for pages under I/O.  A worker does it, the cheapest first: the first buffer of a swapchain makes it empty a
 * whole swapchain's pieces, so the next buffers find theirs ready.  The buffers of a program's swapchain together wait VGTT_CONTIG_WAIT at most, then they are made of
 * ordinary GPU blocks, which the host composites.  A buffer of the compositor waits on its own and longer (VGTT_CONTIG_SCREEN_WAIT), whoever asked before it: areas that did
 * not empty, because of a page under I/O, are tried again.  Pieces nobody took and pieces given back stay ready for VGTT_CONTIG_LINGER (a compositor that takes a mode change
 * back wants them again) and then return to Linux.
 *
 * A game that has its own screen buffers and finds no other memory gets the areas nobody uses, as 2 MiB blocks (virtio_gpu_contig_lend).
 */
#include <linux/bitmap.h>
#include <linux/cma.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/page_idle.h>
#include <linux/pfn.h>
#include <linux/sched/mm.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "virtgpu_contig.h"

#define PIECE_ORDER	(21 - PAGE_SHIFT)	/* 2 MiB: the alignment of a piece, and the areas' unit */

static struct cma *areas[VGTT_CONTIG_PIECES] __ro_after_init;	/* all of them, or none without a display or a movable zone to put them in */
static_assert(VGTT_CONTIG_PIECES < MAX_CMA_AREAS);

static void contig_fill_work(struct work_struct *work);
static void contig_expire_work(struct work_struct *work);

struct contig_piece {
	struct page *page;		/* its first page; NULL: the area is Linux's */
	unsigned long npages;
	enum vgtt_screen user;		/* VGTT_SCREEN_NONE: ready for the next buffer of this size */
	DECLARE_BITMAP(lent, 512);	/* VGTT_SCREEN_LENT: its 2 MiB blocks a game has; 512 are a buffer of 16384x16384 */
};

static struct {
	spinlock_t lock;
	struct contig_piece piece[VGTT_CONTIG_PIECES];	/* piece[i] is in areas[i] */
	unsigned int used[VGTT_SCREEN_USERS];
	unsigned long npages;		/* the size of the ready pieces */
	unsigned int todo;		/* pieces the worker still has to empty */
	unsigned int asked;		/* counts the requests: the worker looks at every area again for a new one */
	bool filling;			/* the worker is at it */
	unsigned long since;		/* the first request of what it is at: a program's whole swapchain waits VGTT_CONTIG_WAIT from here */
	unsigned long expires;		/* the ready pieces go back to Linux then */
	unsigned long full_since;	/* programs have all they may and ask for more: one wait of VGTT_CONTIG_WAIT for all such buffers within a second */
	wait_queue_head_t wait;
	struct work_struct fill;
	struct delayed_work expire;
} contig = {
	.lock = __SPIN_LOCK_UNLOCKED(contig.lock),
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
	struct cma *made[VGTT_CONTIG_PIECES];
	int i;

	if (!size || !mz->spanned_pages || base + 4 * VGTT_CONTIG_PIECES * size > PFN_PHYS((phys_addr_t)zone_end_pfn(mz)))
		return;		/* screen buffers are then ordinary GPU blocks */
	if (memblock_reserve(base, VGTT_CONTIG_PIECES * size))
		return;
	for (i = 0; i < VGTT_CONTIG_PIECES; i++)
		if (cma_init_reserved_mem(base + i * size, size, PIECE_ORDER, "screen", &made[i]))
			return;		/* what is not an area stays reserved; an area nobody allocates from is ordinary memory */
	memcpy(areas, made, sizeof(areas));
}

/* How many more pieces to have ready for @user that finds none; 0: it may not have more.  contig.lock */
static unsigned int contig_room(enum vgtt_screen user)
{
	unsigned int programs = contig.used[VGTT_SCREEN_PROGRAM] + contig.used[VGTT_SCREEN_SHARED];

	if (user == VGTT_SCREEN_COMPOSITOR)
		return VGTT_CONTIG_CHAIN;
	if (user == VGTT_SCREEN_SHARED && contig.used[VGTT_SCREEN_PROGRAM])
		return 0;
	return VGTT_CONTIG_PROGRAMS - programs;
}

/* A ready piece for @user, or NULL.  contig.lock */
static struct page *contig_take_locked(enum vgtt_screen user, unsigned long npages)
{
	int i;

	if (!contig_room(user))
		return NULL;
	for (i = 0; i < VGTT_CONTIG_PIECES; i++) {
		struct contig_piece *p = &contig.piece[i];

		if (p->page && !p->user && p->npages == npages) {
			p->user = user;
			contig.used[user]++;
			return p->page;
		}
	}
	return NULL;
}

static struct page *contig_take(enum vgtt_screen user, unsigned long npages)
{
	struct page *page;

	spin_lock(&contig.lock);
	page = contig_take_locked(user, npages);
	spin_unlock(&contig.lock);
	return page;
}

/* The worker is done, and @user was not waiting for a program to give one back: nothing more comes. */
static bool contig_over(enum vgtt_screen user)
{
	bool over;

	spin_lock(&contig.lock);
	over = !contig.filling && contig_room(user);
	spin_unlock(&contig.lock);
	return over;
}

/* The ready pieces go back to Linux: all of them, or those that are not @keep pages long. */
static void contig_drop(unsigned long keep)
{
	struct zone *zone = NULL;
	int i;

	for (i = 0; i < VGTT_CONTIG_PIECES; i++) {
		struct contig_piece *p = &contig.piece[i], old;

		spin_lock(&contig.lock);
		old = *p;
		if (old.page && !old.user && old.npages != keep)
			p->page = NULL;
		else
			old.page = NULL;
		spin_unlock(&contig.lock);
		if (old.page) {
			cma_release(areas[i], old.page, old.npages);
			zone = page_zone(old.page);
		}
	}
	if (zone)
		drain_all_pages(zone);	/* order-0 pages by the ten thousand: the per-CPU list would keep them, and nobody would count them as free */
}

/* Ready pieces are there from now on.  contig.lock */
static void contig_linger(void)
{
	contig.expires = jiffies + VGTT_CONTIG_LINGER;
	queue_delayed_work(system_unbound_wq, &contig.expire, VGTT_CONTIG_LINGER);
}

/*
 * May this clean page cache, which nobody maps or read twice, be dropped?  Not what was read ahead and is still to be read, nor what was read since the last look at
 * this place: a game that loads looks at all of memory several times a second, and its next read may want the page again.
 */
static bool vacate_done_with(struct page *page, struct folio *folio)
{
	if (!folio_test_referenced(folio))
		return false;
	if (folio_test_idle(folio))
		return true;
	if (folio_try_get(folio)) {	/* a free page must not get the mark */
		if (page_folio(page) == folio && folio_test_lru(folio))
			folio_set_idle(folio);
		folio_put(folio);
	}
	return false;
}

/*
 * What emptying the pageblock at @pfn costs, in pages: free pages and page cache nobody needs any more (vacate_done_with) cost nothing, the cache is dropped where it is;
 * the rest is copied elsewhere, pages in use by programs count more.  UINT_MAX: something in it does not move, or not before some I/O is done.  *@used: not all of it is free.  The
 * pages may change meanwhile: a guide only.
 */
static unsigned int vacate_cost(unsigned long pfn, bool *used)
{
	unsigned long end = pfn + pageblock_nr_pages;
	unsigned int cost = 0;

	while (pfn < end) {
		struct page *page = pfn_to_page(pfn);
		unsigned long n = 1;

		if (PageReserved(page))
			return UINT_MAX;
		if (PageBuddy(page)) {
			n = 1UL << min_t(unsigned long, READ_ONCE(page_private(page)), MAX_PAGE_ORDER);
		} else if (page_count(page)) {
			struct folio *folio = page_folio(page);

			if (!folio_test_lru(folio) && !__folio_test_movable(folio))
				return UINT_MAX;	/* a GPU block, or the kernel's */
			*used = true;
			n = min(1UL << min_t(unsigned int, folio_order(folio), MAX_PAGE_ORDER), pageblock_nr_pages);
			if (folio_test_writeback(folio) || folio_test_locked(folio))
				return UINT_MAX;	/* it would have to be waited for */
			if (folio_mapped(folio))
				cost += 4 * n;
			else if (__folio_test_movable(folio) || folio_test_swapbacked(folio) || folio_test_dirty(folio) || folio_test_active(folio) ||
				 !vacate_done_with(page, folio))
				cost += n;		/* zram's compressed pages move too, though they are on no list */
		}
		pfn += n;
	}
	return cost;
}

/* What emptying area @i costs; one with a page that does not move now comes last. */
static u64 contig_cost(int i)
{
	unsigned long pfn = PHYS_PFN(cma_get_base(areas[i])), end = pfn + (cma_get_size(areas[i]) >> PAGE_SHIFT);
	bool used;
	u64 cost = 0;

	for (; pfn < end; pfn += pageblock_nr_pages)
		cost += vacate_cost(pfn, &used);
	return cost;
}

static void contig_fill_work(struct work_struct *work)
{
	/* what is moved out of one piece must not go into the next */
	unsigned int flags = memalloc_flags_save(PF_MEMALLOC_NOCMA), asked;
	u64 cost[VGTT_CONTIG_PIECES];
	int i, k;

again:
	for (i = 0; i < VGTT_CONTIG_PIECES; i++)
		cost[i] = READ_ONCE(contig.piece[i].page) ? U64_MAX : contig_cost(i);
	spin_lock(&contig.lock);
	asked = contig.asked;
	while (contig.todo) {
		struct contig_piece *p;
		unsigned long npages = contig.npages;
		struct page *page;

		for (i = 0, k = 1; k < VGTT_CONTIG_PIECES; k++)		/* the cheapest one not tried yet */
			if (cost[k] < cost[i])
				i = k;
		if (cost[i] == U64_MAX)
			break;
		cost[i] = U64_MAX;
		p = &contig.piece[i];
		if (p->page)
			continue;
		spin_unlock(&contig.lock);
		page = cma_alloc(areas[i], npages, PIECE_ORDER, true);	/* NULL: a page in it did not move, or the buffer is larger than the display */
		spin_lock(&contig.lock);
		if (!page)
			continue;
		if (contig.npages != npages) {		/* another size is wanted now */
			spin_unlock(&contig.lock);
			cma_release(areas[i], page, npages);
			spin_lock(&contig.lock);
			continue;
		}
		*p = (struct contig_piece){ .page = page, .npages = npages };
		contig.todo--;
		contig_linger();
		wake_up_all(&contig.wait);
	}
	if (contig.todo && contig.asked != asked) {
		spin_unlock(&contig.lock);
		goto again;
	}
	contig.todo = 0;
	contig.filling = false;
	spin_unlock(&contig.lock);
	memalloc_flags_restore(flags);
	wake_up_all(&contig.wait);
}

static void contig_expire_work(struct work_struct *work)
{
	long left = (long)(READ_ONCE(contig.expires) - jiffies);

	if (left > 0)
		queue_delayed_work(system_unbound_wq, &contig.expire, left);
	else
		contig_drop(0);
}

/* A piece may still come for the compositor: an area is not in use, or a swapchain before its last two is on its way back. */
static bool contig_may_come(void)
{
	bool may;
	int i;

	spin_lock(&contig.lock);
	may = contig.used[VGTT_SCREEN_COMPOSITOR] >= 2 * VGTT_CONTIG_CHAIN;
	for (i = 0; i < VGTT_CONTIG_PIECES && !may; i++)
		may = !contig.piece[i].page || !contig.piece[i].user;
	spin_unlock(&contig.lock);
	return may;
}

/* A piece for @user: a ready one, or one the worker empties now, each area tried once.  The compositor waits for that until @deadline. */
static struct page *contig_ask(enum vgtt_screen user, unsigned long npages, unsigned long deadline)
{
	struct page *page;
	unsigned int room;
	long left;
	bool beside;

	spin_lock(&contig.lock);
	beside = user == VGTT_SCREEN_SHARED && contig.used[VGTT_SCREEN_PROGRAM];
	room = contig_room(user);
	page = contig_take_locked(user, npages);
	if (!page && room) {
		contig.npages = npages;
		contig.todo = max(contig.todo, room);
		if (!contig.filling)
			contig.since = jiffies;
		contig.filling = true;
		contig.asked++;
	}
	if (!room && time_after(jiffies, contig.full_since + HZ))
		contig.full_since = jiffies;
	if (user != VGTT_SCREEN_COMPOSITOR)
		deadline = (room ? contig.since : contig.full_since) + VGTT_CONTIG_WAIT;
	left = (long)(deadline - jiffies);
	spin_unlock(&contig.lock);
	if (page || beside)
		return page;
	if (room) {
		contig_drop(npages);
		queue_work(system_unbound_wq, &contig.fill);
	}	/* else a program is replacing its buffers: the old ones are about to come back */
	wait_event_killable_timeout(contig.wait, (page = contig_take(user, npages)) || contig_over(user), max(left, 0L));
	if (!page)
		page = contig_take(user, npages);	/* the worker's last piece may have come after the look and before it was seen to end */
	return page;
}

/*
 * The first page of @npages (a multiple of 2 MiB) in one piece for @user, 2 MiB aligned and not cleared, or 0 when none can be had soon: the areas are in use or too
 * small, or their pages take too long to move.
 */
unsigned long virtio_gpu_contig_get(enum vgtt_screen user, unsigned long npages)
{
	const unsigned long deadline = jiffies + VGTT_CONTIG_SCREEN_WAIT;
	struct page *page;

	if (!areas[0] || !user || (!VGTT_CONTIG_PROGRAMS && user != VGTT_SCREEN_COMPOSITOR) || npages > cma_get_size(areas[0]) >> PAGE_SHIFT)
		return 0;
	page = contig_ask(user, npages, deadline);
	while (!page && user == VGTT_SCREEN_COMPOSITOR && time_before(jiffies, deadline) && contig_may_come()) {
		/* no area emptied: again in a moment, or as soon as a piece is given back */
		if (wait_event_killable_timeout(contig.wait, (page = contig_take(user, npages)), max(HZ / 100, 1)) < 0)
			break;
		if (!page)
			page = contig_ask(user, npages, deadline);
	}
	return page ? page_to_pfn(page) : 0;
}

void virtio_gpu_contig_put(unsigned long pfn, unsigned long npages)
{
	struct page *page = pfn_to_page(pfn);
	bool ready;
	int i;

	for (i = 0; contig.piece[i].page != page; i++)
		;
	spin_lock(&contig.lock);
	contig.used[contig.piece[i].user]--;
	contig.piece[i].user = VGTT_SCREEN_NONE;
	ready = contig.npages == npages;
	if (ready)
		contig_linger();
	else
		contig.piece[i].page = NULL;
	spin_unlock(&contig.lock);
	if (!ready)
		cma_release(areas[i], page, npages);
	wake_up_all(&contig.wait);
}

/* A block of an area that is lent already, or NULL.  contig.lock */
static struct page *contig_lend_locked(void)
{
	int i;

	for (i = 0; i < VGTT_CONTIG_PIECES; i++) {
		struct contig_piece *p = &contig.piece[i];
		unsigned long blocks = p->npages >> PIECE_ORDER, at;

		if (!p->page || p->user != VGTT_SCREEN_LENT)
			continue;
		at = find_first_zero_bit(p->lent, blocks);
		if (at < blocks) {
			__set_bit(at, p->lent);
			return p->page + (at << PIECE_ORDER);
		}
	}
	return NULL;
}

/*
 * 2 MiB of an area nobody uses for a game, not cleared, when there is nothing else.  Only while programs have a swapchain's pieces: before that the game's own
 * screen buffers would find the areas taken.  NULL: all are in use, or do not empty.
 */
struct page *virtio_gpu_contig_lend(void)
{
	unsigned int flags = memalloc_flags_save(PF_MEMALLOC_NOCMA);	/* what is moved out of one area must not go into the next */
	u64 cost[VGTT_CONTIG_PIECES];
	struct page *block = NULL;
	int i, k;

	if (!areas[0])
		goto out;
	for (i = 0; i < VGTT_CONTIG_PIECES; i++)
		cost[i] = READ_ONCE(contig.piece[i].page) ? U64_MAX : contig_cost(i);
	spin_lock(&contig.lock);
	while (contig.used[VGTT_SCREEN_PROGRAM] + contig.used[VGTT_SCREEN_SHARED] >= VGTT_CONTIG_CHAIN) {
		struct contig_piece *p;
		struct page *page;

		block = contig_lend_locked();
		if (block)
			break;
		for (i = 0; i < VGTT_CONTIG_PIECES; i++)		/* one that is ready costs nothing */
			if (contig.piece[i].page && !contig.piece[i].user)
				break;
		if (i < VGTT_CONTIG_PIECES) {
			p = &contig.piece[i];
			page = p->page;
			if (p->npages < cma_get_size(areas[i]) >> PAGE_SHIFT) {	/* for a smaller mode: the rest of the area is Linux's */
				unsigned long npages = p->npages;

				p->page = NULL;
				spin_unlock(&contig.lock);
				cma_release(areas[i], page, npages);
				cost[i] = 0;
				spin_lock(&contig.lock);
				continue;
			}
		} else {
			for (i = 0, k = 1; k < VGTT_CONTIG_PIECES; k++)
				if (cost[k] < cost[i])
					i = k;
			if (cost[i] >= UINT_MAX)	/* tried, or a page in it is under I/O: cma_alloc would wait for that */
				break;
			cost[i] = U64_MAX;
			p = &contig.piece[i];
			if (p->page)
				continue;
			p->page = pfn_to_page(PHYS_PFN(cma_get_base(areas[i])));	/* taken, and no block to give yet */
			p->npages = cma_get_size(areas[i]) >> PAGE_SHIFT;
			p->user = VGTT_SCREEN_LENT;
			bitmap_fill(p->lent, 512);
			spin_unlock(&contig.lock);
			page = cma_alloc(areas[i], p->npages, PIECE_ORDER, true);
			spin_lock(&contig.lock);
			if (!page) {
				p->page = NULL;
				p->user = VGTT_SCREEN_NONE;
				continue;
			}
		}
		p->user = VGTT_SCREEN_LENT;
		bitmap_zero(p->lent, 512);
	}
	spin_unlock(&contig.lock);
out:
	memalloc_flags_restore(flags);
	return block;
}

/* A game gives a block back; false: it is not one of an area.  The last one gives the area back to Linux. */
bool virtio_gpu_contig_unlend(struct page *page)
{
	unsigned long pfn = page_to_pfn(page), base, npages;
	struct contig_piece *p;
	bool empty;
	int i;

	for (i = 0; areas[0] && i < VGTT_CONTIG_PIECES; i++) {
		base = PHYS_PFN(cma_get_base(areas[i]));
		npages = cma_get_size(areas[i]) >> PAGE_SHIFT;
		if (pfn < base || pfn >= base + npages)
			continue;
		p = &contig.piece[i];
		spin_lock(&contig.lock);
		__clear_bit((pfn - base) >> PIECE_ORDER, p->lent);
		empty = bitmap_empty(p->lent, 512);
		if (empty) {
			p->page = NULL;
			p->user = VGTT_SCREEN_NONE;
		}
		spin_unlock(&contig.lock);
		if (empty)
			cma_release(areas[i], pfn_to_page(base), npages);
		return true;
	}
	return false;
}

/* No buffer is left, and none is asked for. */
void virtio_gpu_contig_fini(void)
{
	cancel_work_sync(&contig.fill);
	contig_drop(0);
	cancel_delayed_work_sync(&contig.expire);
}

/* ---- room for 2 MiB blocks ---- */

#define VACATE_WINDOW	64	/* pageblocks looked at for the cheapest one: about a millisecond */

#define VACATE_FAILED	8192	/* pageblocks: 16 GiB */

/*
 * The places of each zone that did not empty in the last tenth of a second: the others get their turn first.  A place with a page that does not move now may stay the cheapest
 * of its window for seconds, and everybody would try it over and over.
 */
static struct {
	DECLARE_BITMAP(map, VACATE_FAILED);
	unsigned long since;
} vacate_failed[MAX_NR_ZONES];

/*
 * The cheapest pageblock of @zone to empty: of the next VACATE_WINDOW from *@cursor on, or of the first window that has one that costs no more than *@cost, which
 * is then what it costs.  0: none in the whole zone.
 */
static unsigned long vacate_find(struct zone *zone, atomic_t *cursor, unsigned int *cost)
{
	unsigned long start = pageblock_align(zone->zone_start_pfn), blocks, i, at, best = 0;
	unsigned int least = UINT_MAX;
	const unsigned long *failed = vacate_failed[zone_idx(zone)].map;

	if (!populated_zone(zone) || zone_end_pfn(zone) < start + pageblock_nr_pages)
		return 0;
	blocks = (zone_end_pfn(zone) - start) / pageblock_nr_pages;
	at = (unsigned int)atomic_fetch_add(VACATE_WINDOW, cursor) % blocks;	/* threads that load at once must not all try the same place */
	for (i = 1; i <= blocks && least; i++) {
		unsigned long pfn = start + at * pageblock_nr_pages;
		bool used = false;
		unsigned int c = !test_bit(pfn / pageblock_nr_pages % VACATE_FAILED, failed) &&
				 get_pageblock_migratetype(pfn_to_page(pfn)) == MIGRATE_MOVABLE ? vacate_cost(pfn, &used) : UINT_MAX;

		at = (at + 1) % blocks;
		if (used && c < least) {	/* not the screen's, not the kernel's, and not free already */
			least = c;
			best = pfn;
		}
		if (!(i % VACATE_WINDOW)) {
			if (best && least <= *cost)
				break;
			cond_resched();
		}
	}
	if (least > *cost)
		return 0;
	*cost = least;
	return best;
}

/* The free pages lkl_move_target finds (mm/page_alloc.c): in the movable zone all of them. */
static long vacate_room(void)
{
	long room = 0;
	int i;

	for (i = 0; i <= ZONE_MOVABLE; i++) {
		struct zone *zone = &NODE_DATA(0)->node_zones[i];

		if (populated_zone(zone))
			room += max((long)zone_page_state(zone, NR_FREE_PAGES) -
				    (i == ZONE_MOVABLE ? 0L : (long)min_wmark_pages(zone) + zone->lowmem_reserve[ZONE_MOVABLE]), 0L);
	}
	return room;
}

/*
 * Empties one pageblock of zone @idx, the cheapest there is, if it costs no more than @cost, and hands it over as VGTT_VACATE_BLOCKS blocks of 2 MiB, not cleared.
 * Compaction gathers free pages and backs off after failures; this makes room out of page cache, at once, and nobody else can take it.  Cache is dropped only from a
 * place where nobody needs any of it (cost 0); elsewhere it is copied, and mm's lists decide what goes, oldest first (lkl_reclaim_pages).
 */
enum vgtt_vacated virtio_gpu_vacate(enum zone_type idx, unsigned int cost, struct page **blocks)
{
	static atomic_long_t moving;	/* pages the callers are moving at most */
	static atomic_t cursor[MAX_NR_ZONES];
	unsigned long pfn, npages;
	unsigned int i;
	gfp_t gfp;
	int ret;

	if (time_after(jiffies, READ_ONCE(vacate_failed[idx].since) + HZ / 10)) {
		WRITE_ONCE(vacate_failed[idx].since, jiffies);
		bitmap_zero(vacate_failed[idx].map, VACATE_FAILED);
	}
	pfn = vacate_find(&NODE_DATA(0)->node_zones[idx], &cursor[idx], &cost);
	if (!pfn)
		return VGTT_VACATE_NONE;
	gfp = cost ? GFP_KERNEL & ~__GFP_DIRECT_RECLAIM : GFP_KERNEL;
	/* a place that can only be emptied halfway is not begun: what was moved would have been moved for nothing */
	npages = min_t(unsigned long, cost, pageblock_nr_pages);
	if (atomic_long_add_return(npages, &moving) > vacate_room() && npages)
		ret = -ENOMEM;
	else
		ret = lkl_alloc_pageblock(pfn, VGTT_VACATE_ORDER, gfp | __GFP_NORETRY | __GFP_NOWARN);
	atomic_long_sub(npages, &moving);
	if (ret == -ENOMEM)
		return VGTT_VACATE_NOMEM;
	if (ret) {
		set_bit(pfn / pageblock_nr_pages % VACATE_FAILED, vacate_failed[idx].map);
		return VGTT_VACATE_BUSY;
	}
	for (i = 0; i < VGTT_VACATE_BLOCKS; i++)
		blocks[i] = pfn_to_page(pfn + ((unsigned long)i << VGTT_VACATE_ORDER));
	return VGTT_VACATED;
}
