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
 * A desktop has more buffers of the display's size than that: the wallpaper's, Steam's.  They are there before a game starts and stay.  So a Vulkan game's screen images have
 * places of their own, outside the areas, that exist only while a Vulkan program has a window: VGTT_CONTIG_PLACES of the display's size, anywhere in the movable zone where
 * nothing lies that cannot move.  Making a place is a change of its pageblocks' type to that of the areas, no page moves: programs go on using it, GPU blocks stay out, and it
 * can be emptied when the game goes fullscreen, even when the rest of memory is full of the game's GPU blocks by then.  Two swapchains fit, the old and the new one of a change
 * of the game's settings.  Only without a place does a game take one of the programs' areas.
 *
 * Emptying a piece means copying up to 32 MiB elsewhere, and waiting for pages under I/O.  A worker does it, the cheapest first: the first buffer of a swapchain makes it empty a
 * whole swapchain's pieces, so the next buffers find theirs ready.  The buffers of a program's swapchain together wait VGTT_CONTIG_WAIT at most, then they are made of
 * ordinary GPU blocks, which the host composites.  A buffer of the compositor waits on its own and longer (VGTT_CONTIG_SCREEN_WAIT), whoever asked before it: areas that did
 * not empty, because of a page under I/O, are tried again.  So does a game's screen image, which the game keeps as long.  Pieces nobody took and pieces given back stay ready for VGTT_CONTIG_LINGER (a compositor that takes a mode change
 * back wants them again) and then return to Linux.
 *
 * A game that has its own screen buffers and finds no other memory gets the areas and places nobody uses, as 2 MiB blocks (virtio_gpu_contig_lend).  So does one without, and
 * that is every game in a window or at a smaller size than the display's, when its buffer would be refused otherwise: a game that is refused memory ends.  What is lent is not
 * lost to the images: when one waits for the piece, the worker has the game's blocks moved to other memory behind the game's back (contig_recall, virtio_gpu_gtt_evacuate), after
 * everything that costs less.  That takes as much memory as the image in pieces would have, and the image waits for it longer than for other pieces (VGTT_CONTIG_RECALL).  When
 * there is no place left at all, a new one is made where nothing but such blocks and movable pages lie.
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
#include <linux/page-isolation.h>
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
	struct page *page;		/* its first page; NULL: the area is Linux's, or there is no place */
	unsigned long npages;
	enum vgtt_screen user;		/* VGTT_SCREEN_NONE: ready for the next buffer of this size */
	DECLARE_BITMAP(lent, 512);	/* VGTT_SCREEN_LENT: its 2 MiB blocks a game has; 512 are a buffer of 16384x16384 */
};

#define SLOTS		(VGTT_CONTIG_PIECES + VGTT_CONTIG_PLACES)
#define COST_LENT	(1ULL << 40)	/* what emptying a lent piece costs at least: more than any other */

static struct {
	spinlock_t lock;
	struct contig_piece piece[SLOTS];	/* piece[i] is in areas[i], then come those in the games' places */
	unsigned long place[VGTT_CONTIG_PLACES];	/* the first pfn of each, 0: not made */
	atomic_t windows;		/* images of Vulkan programs' windows: there are places while there are any */
	unsigned int used[VGTT_SCREEN_USERS];
	unsigned long npages;		/* the size of the ready pieces */
	unsigned int todo[2];		/* pieces the worker still has to empty; [1]: for games */
	unsigned int asked;		/* counts the requests: the worker looks at every area again for a new one */
	unsigned int asking[2];		/* who waits for a piece right now; [1]: games */
	bool moving;			/* the worker has games' blocks moved: they wait for that, too */
	unsigned long since;		/* the first request of what it is at: a program's whole swapchain waits VGTT_CONTIG_WAIT from here */
	unsigned long expires;		/* the ready pieces go back to Linux then */
	unsigned long full_since;	/* programs have all they may and ask for more: one wait of VGTT_CONTIG_WAIT for all such buffers within a second */
	unsigned long late;		/* a game's image waited in vain then (0: never): the others of its swapchain do not */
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

/* ---- the areas, and the games' places after them ---- */

static unsigned long area_pages(void)
{
	return cma_get_size(areas[0]) >> PAGE_SHIFT;	/* a place has the same */
}

/* 0: there is no such place. */
static unsigned long area_pfn(int i)
{
	return i < VGTT_CONTIG_PIECES ? PHYS_PFN(cma_get_base(areas[i])) : READ_ONCE(contig.place[i - VGTT_CONTIG_PIECES]);
}

/* Empties @i, which is claimed.  NULL: a page in it did not move. */
static struct page *area_alloc(int i, unsigned long npages)
{
	unsigned long pfn = area_pfn(i);

	if (i < VGTT_CONTIG_PIECES)
		return cma_alloc(areas[i], npages, PIECE_ORDER, true);
	return alloc_contig_range(pfn, pfn + npages, MIGRATE_CMA, GFP_KERNEL | __GFP_NOWARN) ? NULL : pfn_to_page(pfn);
}

static void area_free(int i, struct page *page, unsigned long npages)
{
	if (i < VGTT_CONTIG_PIECES)
		cma_release(areas[i], page, npages);
	else
		free_contig_range(page_to_pfn(page), npages);
}

/* From now on nobody else empties @i, fills it or gives it up.  contig.lock */
static void contig_claim(int i)
{
	contig.piece[i].page = pfn_to_page(area_pfn(i));
	contig.piece[i].user = VGTT_SCREEN_MOVING;
}

/* @i is Linux's.  contig.lock */
static void contig_unclaim(int i)
{
	contig.piece[i].page = NULL;
	contig.piece[i].user = VGTT_SCREEN_NONE;
}

/* ---- who has what ---- */

/* The areas programs have, and with @ready those nobody has yet.  contig.lock */
static unsigned int contig_programs(bool ready)
{
	unsigned int n = 0;
	int i;

	for (i = 0; i < VGTT_CONTIG_PIECES; i++) {
		const struct contig_piece *p = &contig.piece[i];

		n += p->page && (p->user == VGTT_SCREEN_PROGRAM || p->user == VGTT_SCREEN_SHARED || p->user == VGTT_SCREEN_GAME || (ready && !p->user));
	}
	return n;
}

/* How many more pieces to have ready for @user that finds none; 0: it may not have more.  contig.lock */
static unsigned int contig_room(enum vgtt_screen user)
{
	if (user == VGTT_SCREEN_COMPOSITOR)
		return VGTT_CONTIG_CHAIN;
	if (user == VGTT_SCREEN_GAME)
		return min(VGTT_CONTIG_PLACES - min(contig.used[VGTT_SCREEN_GAME], VGTT_CONTIG_PLACES), VGTT_CONTIG_PLACES / 2);
	if (user == VGTT_SCREEN_SHARED && (contig.used[VGTT_SCREEN_PROGRAM] || contig.used[VGTT_SCREEN_GAME]))
		return 0;
	return VGTT_CONTIG_PROGRAMS - contig_programs(false);
}

/* A ready piece for @user in [@from, @to), or NULL.  contig.lock */
static struct page *contig_take_from(enum vgtt_screen user, unsigned long npages, int from, int to)
{
	int i;

	for (i = from; i < to; i++) {
		struct contig_piece *p = &contig.piece[i];

		if (p->page && !p->user && p->npages == npages) {
			p->user = user;
			contig.used[user]++;
			return p->page;
		}
	}
	return NULL;
}

/* A ready piece for @user, or NULL.  contig.lock */
static struct page *contig_take_locked(enum vgtt_screen user, unsigned long npages)
{
	struct page *page = NULL;

	if (!contig_room(user))
		return NULL;
	if (user == VGTT_SCREEN_GAME) {
		page = contig_take_from(user, npages, VGTT_CONTIG_PIECES, SLOTS);
		if (page || contig_programs(false) >= VGTT_CONTIG_PROGRAMS)
			return page;
	}
	return contig_take_from(user, npages, 0, VGTT_CONTIG_PIECES);
}

static struct page *contig_take(enum vgtt_screen user, unsigned long npages)
{
	struct page *page;

	spin_lock(&contig.lock);
	page = contig_take_locked(user, npages);
	spin_unlock(&contig.lock);
	return page;
}

/* The same for one that is counted in contig.asking, and is not any more once it has a piece. */
static struct page *contig_take_asked(enum vgtt_screen user, unsigned long npages)
{
	struct page *page;

	spin_lock(&contig.lock);
	page = contig_take_locked(user, npages);
	if (page)
		contig.asking[user == VGTT_SCREEN_GAME]--;
	spin_unlock(&contig.lock);
	return page;
}

/* The worker is done, and @user was not waiting for a program to give one back: nothing more comes. */
static bool contig_over(enum vgtt_screen user)
{
	bool over;

	spin_lock(&contig.lock);
	over = !contig.todo[user == VGTT_SCREEN_GAME] && contig_room(user);
	spin_unlock(&contig.lock);
	return over;
}

/* The ready pieces go back to Linux: all of them, or those that are not @keep pages long. */
static void contig_drop(unsigned long keep)
{
	struct zone *zone = NULL;
	int i;

	for (i = 0; i < SLOTS; i++) {
		struct contig_piece *p = &contig.piece[i], old;

		spin_lock(&contig.lock);
		old = *p;
		if (old.page && !old.user && old.npages != keep)
			contig_claim(i);
		else
			old.page = NULL;
		spin_unlock(&contig.lock);
		if (old.page) {
			area_free(i, old.page, old.npages);
			zone = page_zone(old.page);
			spin_lock(&contig.lock);
			contig_unclaim(i);
			spin_unlock(&contig.lock);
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

/* Which 2 MiB blocks of a zone, from @start on, are a game's and can be moved out of the way (virtio_gpu_gtt_movable). */
struct games_blocks {
	unsigned long start, n;
	unsigned long map[];
};

static bool games_block(const struct games_blocks *games, unsigned long pfn)
{
	const unsigned long at = games ? (pfn - games->start) >> PIECE_ORDER : 0;

	return games && at < games->n && test_bit(at, games->map);
}

/*
 * What emptying the pageblock at @pfn costs, in pages: free pages and page cache nobody needs any more (vacate_done_with) cost nothing, the cache is dropped where it is;
 * the rest is copied elsewhere, pages in use by programs count more, @games' blocks most.  UINT_MAX: something in it does not move, or not before some I/O is done.  *@used: not
 * all of it is free.  The pages may change meanwhile: a guide only.
 */
static unsigned int vacate_cost(unsigned long pfn, bool *used, const struct games_blocks *games)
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

			if (!folio_test_lru(folio) && !__folio_test_movable(folio)) {
				if (!games_block(games, pfn))
					return UINT_MAX;	/* a GPU block, or the kernel's */
				*used = true;
				n = (1UL << PIECE_ORDER) - pfn % (1UL << PIECE_ORDER);
				cost += 64 * n;
				pfn += n;
				continue;
			}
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

/* What emptying area or place @i costs; one with a page that does not move now comes after the others, and a lent one last. */
static u64 contig_cost(int i)
{
	unsigned long pfn = area_pfn(i), end = pfn + area_pages();
	const struct contig_piece *p = &contig.piece[i];
	bool used;
	u64 cost = 0;

	if (!pfn)
		return U64_MAX;
	if (READ_ONCE(p->page))
		return READ_ONCE(p->user) == VGTT_SCREEN_LENT ? COST_LENT + bitmap_weight(p->lent, 512) : U64_MAX;
	for (; pfn < end; pfn += pageblock_nr_pages)
		cost += vacate_cost(pfn, &used, NULL);
	return cost;
}

/* The cheapest of [@from, @to), -1: none. */
static int contig_least(const u64 *cost, int from, int to)
{
	int i, k = -1;

	for (i = from; i < to; i++)
		if (cost[i] != U64_MAX && (k < 0 || cost[i] < cost[k]))
			k = i;
	return k;
}

/* ---- the games' places ---- */

/*
 * @npages in one piece in the movable zone where everything moves, @games' blocks too, and that is no area and no place yet: the cheapest to empty, or the first that costs
 * nothing.  Its first pfn; 0: there is none.
 */
static unsigned long place_find(struct zone *zone, unsigned long npages, const struct games_blocks *games)
{
	static unsigned int cost[512];		/* of the last pageblocks, as many as a place has; only the worker is here */
	const unsigned long blocks = npages / pageblock_nr_pages, end = zone_end_pfn(zone);
	unsigned long pfn, i, run = 0, best = 0;
	u64 sum = 0, least = U64_MAX;
	bool used;

	for (pfn = pageblock_align(zone->zone_start_pfn), i = 0; pfn + pageblock_nr_pages <= end && least; pfn += pageblock_nr_pages, i++) {
		unsigned int c = get_pageblock_migratetype(pfn_to_page(pfn)) == MIGRATE_MOVABLE ? vacate_cost(pfn, &used, games) : UINT_MAX;

		if (!(i % 64))
			cond_resched();
		if (c == UINT_MAX) {
			run = sum = 0;
			continue;
		}
		if (run >= blocks)
			sum -= cost[i % blocks];
		cost[i % blocks] = c;
		sum += c;
		if (++run >= blocks && sum < least) {
			least = sum;
			best = pfn + pageblock_nr_pages - npages;
		}
	}
	return best;
}

/* The pageblocks of a place become @to, from @from; its pages stay where they are.  False: somebody is at one of them. */
static bool place_mark(unsigned long pfn, unsigned long npages, int from, int to)
{
	if (start_isolate_page_range(pfn, pfn + npages, from, 0, GFP_KERNEL | __GFP_NOWARN))
		return false;
	undo_isolate_page_range(pfn, pfn + npages, to);
	return true;
}

static struct games_blocks *games_blocks(struct zone *zone)
{
	const unsigned long start = pageblock_align(zone->zone_start_pfn), n = (zone_end_pfn(zone) - start) >> PIECE_ORDER;
	struct games_blocks *games = kvzalloc(struct_size(games, map, BITS_TO_LONGS(n)), GFP_KERNEL);

	if (games) {
		games->start = start;
		games->n = n;
		virtio_gpu_gtt_movable(start, n, games->map);
	}
	return games;
}

/*
 * As many places as there may be: half of the zone at least stays for everything else.  With @games one more, where games' blocks lie, which are moved out of it: that stops the
 * GPU for a moment, so only for an image that finds no other piece.  True: that one was made.  The worker only.
 */
static bool places_make(const struct games_blocks *games)
{
	struct zone *zone = &NODE_DATA(0)->node_zones[ZONE_MOVABLE];
	const unsigned long npages = area_pages();
	unsigned long pfn, at;
	int i, tries = 0;
	bool used;

	for (i = VGTT_CONTIG_PIECES; i < SLOTS && 2 * (i + 1) * npages <= zone_managed_pages(zone);) {
		if (area_pfn(i)) {
			i++;
			continue;
		}
		pfn = place_find(zone, npages, games);
		if (!pfn || ++tries > SLOTS)
			return false;
		if (!place_mark(pfn, npages, MIGRATE_MOVABLE, MIGRATE_CMA))
			continue;
		/* a GPU block may have come before the mark; none does after it */
		if (games)
			virtio_gpu_gtt_evacuate(pfn, npages);
		for (at = pfn; at < pfn + npages && vacate_cost(at, &used, NULL) != UINT_MAX; at += pageblock_nr_pages)
			;
		if (at < pfn + npages) {
			place_mark(pfn, npages, MIGRATE_CMA, MIGRATE_MOVABLE);
			if (games)
				return false;
			continue;
		}
		WRITE_ONCE(contig.place[i - VGTT_CONTIG_PIECES], pfn);
		if (games)
			return true;
	}
	return false;
}

/* The places nobody has become ordinary memory again.  False: some are in use. */
static bool places_drop(void)
{
	bool all = true;
	int i;

	for (i = VGTT_CONTIG_PIECES; i < SLOTS; i++) {
		unsigned long pfn;
		bool mine;

		spin_lock(&contig.lock);
		pfn = area_pfn(i);
		mine = pfn && !contig.piece[i].page;
		if (mine)
			contig_claim(i);
		spin_unlock(&contig.lock);
		if (mine)
			mine = place_mark(pfn, area_pages(), MIGRATE_CMA, MIGRATE_MOVABLE);
		else if (!pfn)
			continue;
		else
			pfn = 0;
		all &= mine;
		if (!pfn)
			continue;
		spin_lock(&contig.lock);
		contig_unclaim(i);
		if (mine)
			contig.place[i - VGTT_CONTIG_PIECES] = 0;
		spin_unlock(&contig.lock);
	}
	return all;
}

/* An image of a Vulkan program's window is made (@open), whatever its size, or is gone.  Before the first one of the display's size is asked for. */
void virtio_gpu_contig_window(bool open)
{
	if (!areas[0])
		return;
	if (open) {
		if (atomic_inc_return(&contig.windows) == 1)
			queue_work(system_unbound_wq, &contig.fill);
	} else if (atomic_dec_and_test(&contig.windows)) {
		spin_lock(&contig.lock);
		contig_linger();
		spin_unlock(&contig.lock);
	}
}

/* ---- pieces ---- */

/*
 * The cheapest one to empty that was not tried yet, -1: none is left.  A game has its places first, then what programs may have of the areas; one that is lent comes after both.
 * contig.lock
 */
static int contig_next(const u64 *cost, bool game)
{
	int i = game ? contig_least(cost, VGTT_CONTIG_PIECES, SLOTS) : -1, k;

	if ((i >= 0 && cost[i] < COST_LENT) || (game && contig_programs(true) >= VGTT_CONTIG_PROGRAMS))
		return i;
	k = contig_least(cost, 0, VGTT_CONTIG_PIECES);
	return i < 0 || (k >= 0 && cost[k] < COST_LENT) ? k : i;
}

/* Does a buffer wait for which no piece is ready?  Games' blocks are moved for that, not for the buffers that may follow: it stops the GPU.  contig.lock */
static bool contig_wanted(bool game)
{
	unsigned int ready = 0;
	int i;

	for (i = 0; i < SLOTS; i++)
		ready += contig.piece[i].page && !contig.piece[i].user;
	return contig.asking[game] > ready;
}

static void contig_moving(bool on)
{
	WRITE_ONCE(contig.moving, on);
	if (!on)
		wake_up_all(&contig.wait);
}

static bool contig_none_lent(int i)
{
	bool none;

	spin_lock(&contig.lock);
	none = bitmap_empty(contig.piece[i].lent, 512);
	spin_unlock(&contig.lock);
	return none;
}

/*
 * The games' blocks in the lent piece @i go elsewhere (it is claimed: no more are lent of it).  One that is just being made or freed cannot be moved, it is there or gone a moment
 * later; and the GPU may be busy longer than its server waits.  The piece's first page, @npages of it are the caller's; NULL: some are still lent.
 */
static struct page *contig_recall(int i, unsigned long npages)
{
	struct contig_piece *p = &contig.piece[i];
	const unsigned long until = jiffies + VGTT_CONTIG_RECALL;
	bool none;

	contig_moving(true);
	do {
		virtio_gpu_gtt_evacuate(page_to_pfn(p->page), p->npages);
		none = wait_event_timeout(contig.wait, contig_none_lent(i), max(HZ / 50, 1));
	} while (!none && time_before(jiffies, until));
	contig_moving(false);
	if (!none)
		return NULL;
	if (npages < p->npages)
		area_free(i, p->page + npages, p->npages - npages);
	return p->page;
}

/*
 * Empties @i for the worker.  What is moved out of one piece must not go into the next, but when memory is full of GPU blocks, programs' pages have nowhere else to go
 * than to the other areas and places: it is better to copy some twice than to wait until as much is swapped out of the little that is left outside.
 */
static struct page *contig_empty(int i, unsigned long npages)
{
	unsigned int flags = 0;
	struct page *page;
	long room = 0;
	int k;

	for (k = 0; k <= ZONE_MOVABLE; k++) {
		struct zone *zone = &NODE_DATA(0)->node_zones[k];

		if (populated_zone(zone))
			room += zone_page_state(zone, NR_FREE_PAGES) - zone_page_state(zone, NR_FREE_CMA_PAGES) - high_wmark_pages(zone);
	}
	if (room > (long)npages)
		flags = memalloc_flags_save(PF_MEMALLOC_NOCMA);
	page = area_alloc(i, npages);
	if (room > (long)npages)
		memalloc_flags_restore(flags);
	return page;
}

/* Empties what was asked for: for the compositor and other programs, or for games, until the others ask. */
static void contig_fill(bool game)
{
	u64 cost[SLOTS];
	unsigned int asked;
	bool stuck = false;		/* a lent piece did not come back: there is no memory for what is in it, or the GPU does not stop; the others would not either */
	int i;

again:
	for (i = 0; i < SLOTS; i++)
		cost[i] = contig_cost(i);
	spin_lock(&contig.lock);
	asked = contig.asked;
	while (contig.todo[game] && !(game && contig.todo[0])) {
		struct contig_piece *p;
		unsigned long npages = contig.npages;
		struct page *page;
		bool lent;

		i = contig_next(cost, game);
		if (i < 0 || (cost[i] >= COST_LENT && (stuck || !contig_wanted(game))))
			break;
		cost[i] = U64_MAX;
		p = &contig.piece[i];
		lent = p->page && p->user == VGTT_SCREEN_LENT;
		if (p->page && !lent)
			continue;
		if (lent)
			p->user = VGTT_SCREEN_MOVING;
		else
			contig_claim(i);
		spin_unlock(&contig.lock);
		page = lent ? contig_recall(i, npages) : contig_empty(i, npages);
		if (!page && lent) {
			spin_lock(&contig.lock);
			p->user = VGTT_SCREEN_LENT;
			lent = !bitmap_empty(p->lent, 512);
			if (!lent)
				p->user = VGTT_SCREEN_MOVING;	/* the last one came back just now: it is Linux's */
			spin_unlock(&contig.lock);
			if (!lent)
				area_free(i, p->page, p->npages);
			stuck = true;
		} else {
			lent = false;
		}
		if (page && READ_ONCE(contig.npages) != npages) {	/* another size is wanted now */
			area_free(i, page, npages);
			page = NULL;
		}
		spin_lock(&contig.lock);
		if (lent)
			continue;
		contig_unclaim(i);
		if (!page)
			continue;
		p->page = page;
		p->npages = npages;
		contig.todo[game]--;
		contig_linger();
		wake_up_all(&contig.wait);
	}
	if (game && contig.todo[0]) {
		spin_unlock(&contig.lock);
		return;
	}
	if (game && contig.todo[1] && !stuck && contig_wanted(true)) {	/* no place is left, but one can be made out of a game's memory */
		struct games_blocks *games;
		bool made;

		spin_unlock(&contig.lock);
		contig_moving(true);
		games = games_blocks(&NODE_DATA(0)->node_zones[ZONE_MOVABLE]);
		made = games && places_make(games);
		contig_moving(false);
		kvfree(games);
		if (made)
			goto again;
		spin_lock(&contig.lock);
	}
	if (contig.todo[game] && contig.asked != asked && !stuck) {
		spin_unlock(&contig.lock);
		goto again;
	}
	contig.todo[game] = 0;
	spin_unlock(&contig.lock);
	wake_up_all(&contig.wait);
}

static void contig_fill_work(struct work_struct *work)
{
	do {
		contig_fill(false);
		if (atomic_read(&contig.windows))
			places_make(NULL);
		contig_fill(true);
	} while (READ_ONCE(contig.todo[0]));
}

static void contig_expire_work(struct work_struct *work)
{
	long left = (long)(READ_ONCE(contig.expires) - jiffies);

	if (left <= 0) {
		contig_drop(0);
		if (atomic_read(&contig.windows) || places_drop())
			return;
		left = VGTT_CONTIG_LINGER;	/* a game that ends gives its last blocks back late */
	}
	queue_delayed_work(system_unbound_wq, &contig.expire, left);
}

/*
 * A piece may still come: for the compositor while an area is not in use, or a swapchain before its last two is on its way back; for a game while a place is not in use,
 * or an area programs may have.
 */
static bool contig_may_come(enum vgtt_screen user)
{
	const bool game = user == VGTT_SCREEN_GAME;
	bool may;
	int i;

	spin_lock(&contig.lock);
	may = game ? contig_programs(false) < VGTT_CONTIG_PROGRAMS : contig.used[VGTT_SCREEN_COMPOSITOR] >= 2 * VGTT_CONTIG_CHAIN;
	for (i = game ? VGTT_CONTIG_PIECES : 0; i < (game ? SLOTS : VGTT_CONTIG_PIECES) && !may; i++)
		may = area_pfn(i) && (!contig.piece[i].page || !contig.piece[i].user || contig.piece[i].user == VGTT_SCREEN_MOVING || contig.piece[i].user == VGTT_SCREEN_LENT);
	may &= contig_room(user) > 0;
	spin_unlock(&contig.lock);
	return may;
}

/* A piece for @user: a ready one, or one the worker empties now, each area tried once.  The compositor and a game wait for that until @deadline. */
static struct page *contig_ask(enum vgtt_screen user, unsigned long npages, unsigned long deadline)
{
	const bool game = user == VGTT_SCREEN_GAME;
	struct page *page;
	unsigned int room;
	long left;
	bool beside;

	spin_lock(&contig.lock);
	beside = user == VGTT_SCREEN_SHARED && (contig.used[VGTT_SCREEN_PROGRAM] || contig.used[VGTT_SCREEN_GAME]);
	room = contig_room(user);
	page = contig_take_locked(user, npages);
	if (!page && room) {
		contig.npages = npages;
		if (!contig.todo[game] && !game)
			contig.since = jiffies;
		contig.todo[game] = max(contig.todo[game], room);
		contig.asked++;
	}
	if (!room && time_after(jiffies, contig.full_since + HZ))
		contig.full_since = jiffies;
	if (user != VGTT_SCREEN_COMPOSITOR && !(game && room))
		deadline = (room ? contig.since : contig.full_since) + VGTT_CONTIG_WAIT;
	left = (long)(deadline - jiffies);
	if (!page && !beside)
		contig.asking[game]++;
	spin_unlock(&contig.lock);
	if (page || beside)
		return page;
	if (room) {
		contig_drop(npages);
		queue_work(system_unbound_wq, &contig.fill);
	}	/* else a program is replacing its buffers: the old ones are about to come back */
	do {
		if (wait_event_killable_timeout(contig.wait, (page = contig_take_asked(user, npages)) || contig_over(user), max(left, 0L)))
			break;
		left = max(HZ / 10, 1);
	} while (room && READ_ONCE(contig.moving) && time_before(jiffies, deadline + VGTT_CONTIG_RECALL));
	if (page)
		return page;
	spin_lock(&contig.lock);
	contig.asking[game]--;
	page = contig_take_locked(user, npages);	/* the worker's last piece may have come after the look and before it was seen to end */
	spin_unlock(&contig.lock);
	return page;
}

/*
 * The first page of @npages (a multiple of 2 MiB) in one piece for @user, 2 MiB aligned and not cleared, or 0 when none can be had soon: the areas are in use or too
 * small, or their pages take too long to move.
 */
unsigned long virtio_gpu_contig_get(enum vgtt_screen user, unsigned long npages)
{
	const bool game = user == VGTT_SCREEN_GAME, keeps = game || user == VGTT_SCREEN_COMPOSITOR;
	unsigned long late = READ_ONCE(contig.late), deadline = jiffies + VGTT_CONTIG_SCREEN_WAIT;
	struct page *page;

	if (!areas[0] || !user || (!VGTT_CONTIG_PROGRAMS && user != VGTT_SCREEN_COMPOSITOR) || npages > area_pages())
		return 0;
	if (game && late && time_before(jiffies, late + HZ))
		deadline = jiffies;
	page = contig_ask(user, npages, deadline);
	while (!page && keeps && time_before(jiffies, deadline) && contig_may_come(user)) {
		/* no area emptied: again in a moment, or as soon as a piece is given back */
		if (wait_event_killable_timeout(contig.wait, (page = contig_take(user, npages)), max(HZ / (game ? 20 : 100), 1)) < 0)
			break;
		if (!page)
			page = contig_ask(user, npages, deadline);
	}
	if (game && !page && !time_before(jiffies, deadline) && !(late && time_before(jiffies, late + HZ)))
		WRITE_ONCE(contig.late, jiffies | 1);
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
		contig_unclaim(i);
	spin_unlock(&contig.lock);
	if (!ready)
		area_free(i, page, npages);
	wake_up_all(&contig.wait);
}

/* A block of an area that is lent already, or NULL.  contig.lock */
static struct page *contig_lend_locked(void)
{
	int i;

	for (i = 0; i < SLOTS; i++) {
		struct contig_piece *p = &contig.piece[i];
		unsigned long blocks = p->npages >> PIECE_ORDER, at;

		if (!p->page || p->user != VGTT_SCREEN_LENT)
			continue;
		at = find_first_zero_bit(p->lent, blocks);
		if (at < blocks) {
			__set_bit(at, p->lent);
			SetPagePrivate(p->page + (at << PIECE_ORDER));	/* /proc/kpageflags tells it from a screen image's */
			return p->page + (at << PIECE_ORDER);
		}
	}
	return NULL;
}

/*
 * 2 MiB of an area nobody uses for a game, not cleared, when there is nothing else.  Until programs have a swapchain's pieces only as the @last resort: the game's own
 * screen buffers would find the areas taken, and be composited.  NULL: all are in use, or do not empty.
 */
struct page *virtio_gpu_contig_lend(bool last)
{
	unsigned int flags = memalloc_flags_save(PF_MEMALLOC_NOCMA);	/* what is moved out of one area must not go into the next */
	struct page *block = NULL;
	u64 cost[SLOTS];
	int i;

	if (!areas[0])
		goto out;
	spin_lock(&contig.lock);
	block = contig_lend_locked();
	spin_unlock(&contig.lock);
	if (block)
		goto out;
	for (i = 0; i < SLOTS; i++)
		cost[i] = contig_cost(i);
	spin_lock(&contig.lock);
	while (last || contig.used[VGTT_SCREEN_PROGRAM] + contig.used[VGTT_SCREEN_SHARED] + contig.used[VGTT_SCREEN_GAME] >= VGTT_CONTIG_CHAIN) {
		struct contig_piece *p;
		struct page *page;

		block = contig_lend_locked();
		if (block)
			break;
		for (i = SLOTS - 1; i >= 0; i--)		/* one that is ready costs nothing; the game's own places go first */
			if (contig.piece[i].page && !contig.piece[i].user)
				break;
		if (i >= 0) {
			p = &contig.piece[i];
			page = p->page;
			if (p->npages < area_pages()) {		/* for a smaller mode: the rest of the area is Linux's */
				contig_claim(i);
				spin_unlock(&contig.lock);
				area_free(i, page, p->npages);
				cost[i] = 0;
				spin_lock(&contig.lock);
				contig_unclaim(i);
				continue;
			}
		} else {
			i = contig_least(cost, VGTT_CONTIG_PIECES, SLOTS);
			if (i < 0 || cost[i] >= UINT_MAX)
				i = contig_least(cost, 0, VGTT_CONTIG_PIECES);
			if (i < 0 || cost[i] >= UINT_MAX)	/* tried, or a page in it is under I/O: the wait for that is too long */
				break;
			cost[i] = U64_MAX;
			p = &contig.piece[i];
			if (p->page || !area_pfn(i))
				continue;
			contig_claim(i);
			spin_unlock(&contig.lock);
			page = area_alloc(i, area_pages());
			spin_lock(&contig.lock);
			if (!page) {
				contig_unclaim(i);
				continue;
			}
			p->page = page;
			p->npages = area_pages();
		}
		p->user = VGTT_SCREEN_LENT;
		bitmap_zero(p->lent, 512);
	}
	spin_unlock(&contig.lock);
out:
	memalloc_flags_restore(flags);
	return block;
}

/* Is @pfn in an area or a place? */
bool virtio_gpu_contig_has(unsigned long pfn)
{
	int i;

	for (i = 0; areas[0] && i < SLOTS; i++) {
		const unsigned long base = area_pfn(i);

		if (base && pfn >= base && pfn < base + area_pages())
			return true;
	}
	return false;
}

/* A game gives a block back; false: it is not one of an area.  The last one gives the area back to Linux, or to the worker that waits for it (contig_recall). */
bool virtio_gpu_contig_unlend(struct page *page)
{
	unsigned long pfn = page_to_pfn(page), base, npages;
	struct contig_piece *p;
	bool empty, recalled;
	int i;

	for (i = 0; areas[0] && i < SLOTS; i++) {
		base = area_pfn(i);
		npages = area_pages();
		if (!base || pfn < base || pfn >= base + npages)
			continue;
		p = &contig.piece[i];
		ClearPagePrivate(page);
		spin_lock(&contig.lock);
		__clear_bit((pfn - base) >> PIECE_ORDER, p->lent);
		empty = bitmap_empty(p->lent, 512);
		recalled = p->user == VGTT_SCREEN_MOVING;
		if (empty && !recalled)
			contig_claim(i);
		spin_unlock(&contig.lock);
		if (empty && recalled) {
			wake_up_all(&contig.wait);
		} else if (empty) {
			area_free(i, pfn_to_page(base), npages);
			spin_lock(&contig.lock);
			contig_unclaim(i);
			spin_unlock(&contig.lock);
		}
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
	if (areas[0])
		places_drop();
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
				 get_pageblock_migratetype(pfn_to_page(pfn)) == MIGRATE_MOVABLE ? vacate_cost(pfn, &used, NULL) : UINT_MAX;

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
