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
 * Emptying a piece means copying up to 32 MiB elsewhere, and waiting for pages under I/O.  A worker does it: the first buffer of a swapchain makes it empty a
 * whole swapchain's pieces, so the next buffers find theirs ready.  The buffers of a swapchain together wait VGTT_CONTIG_WAIT at most, then they are made of ordinary GPU
 * blocks, which the host composites.  Pieces nobody took and pieces given back stay ready for VGTT_CONTIG_LINGER (a compositor that takes a mode change back wants them again)
 * and then return to Linux.
 */
#include <linux/cma.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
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

static struct cma *areas[VGTT_CONTIG_PIECES] __ro_after_init;	/* all of them, or none without a display or a movable zone to put them in */
static_assert(VGTT_CONTIG_PIECES < MAX_CMA_AREAS);

static void contig_fill_work(struct work_struct *work);
static void contig_expire_work(struct work_struct *work);

struct contig_piece {
	struct page *page;		/* its first page; NULL: the area is Linux's */
	unsigned long npages;
	enum vgtt_screen user;		/* VGTT_SCREEN_NONE: ready for the next buffer of this size */
};

static struct {
	spinlock_t lock;
	struct contig_piece piece[VGTT_CONTIG_PIECES];	/* piece[i] is in areas[i] */
	unsigned int used[VGTT_SCREEN_USERS];
	unsigned long npages;		/* the size of the ready pieces */
	unsigned int todo;		/* pieces the worker still has to empty */
	unsigned int asked;		/* counts the requests: the worker looks at every area again for a new one */
	bool filling;			/* the worker is at it */
	unsigned long since;		/* the first request of what it is at: the whole swapchain waits VGTT_CONTIG_WAIT from here */
	unsigned long expires;		/* the ready pieces go back to Linux then */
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

/* What GPU blocks cannot use of the movable zone. */
u64 virtio_gpu_contig_bytes(void)
{
	return areas[0] ? VGTT_CONTIG_PIECES * (u64)cma_get_size(areas[0]) : 0;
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

static void contig_fill_work(struct work_struct *work)
{
	/* what is moved out of one piece must not go into the next */
	unsigned int flags = memalloc_flags_save(PF_MEMALLOC_NOCMA), asked;
	int i;

	spin_lock(&contig.lock);
again:
	asked = contig.asked;
	for (i = 0; i < VGTT_CONTIG_PIECES && contig.todo; i++) {
		struct contig_piece *p = &contig.piece[i];
		unsigned long npages = contig.npages;
		struct page *page;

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
	if (contig.todo && contig.asked != asked)
		goto again;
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

/*
 * The first page of @npages (a multiple of 2 MiB) in one piece for @user, 2 MiB aligned and not cleared, or 0 when none can be had soon: the areas are in use, or
 * their pages take too long to move.
 */
unsigned long virtio_gpu_contig_get(enum vgtt_screen user, unsigned long npages)
{
	struct page *page;
	unsigned int room;
	long left;
	bool beside;

	if (!areas[0] || !user || (!VGTT_CONTIG_PROGRAMS && user != VGTT_SCREEN_COMPOSITOR))
		return 0;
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
	left = room ? (long)(contig.since + VGTT_CONTIG_WAIT - jiffies) : VGTT_CONTIG_WAIT;
	spin_unlock(&contig.lock);
	if (page)
		return page_to_pfn(page);
	if (beside)
		return 0;
	if (room) {
		contig_drop(npages);
		queue_work(system_unbound_wq, &contig.fill);
	}	/* else a program is replacing its buffers: the old ones are about to come back */
	wait_event_killable_timeout(contig.wait, (page = contig_take(user, npages)) || contig_over(user), max(left, 0L));
	if (!page)
		page = contig_take(user, npages);	/* the worker's last piece may have come after the look and before it was seen to end */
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

/* No buffer is left, and none is asked for. */
void virtio_gpu_contig_fini(void)
{
	cancel_work_sync(&contig.fill);
	contig_drop(0);
	cancel_delayed_work_sync(&contig.expire);
}
