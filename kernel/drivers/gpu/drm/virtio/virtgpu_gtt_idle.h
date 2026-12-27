/* SPDX-License-Identifier: GPL-2.0 */
#ifndef VIRTGPU_GTT_IDLE_H
#define VIRTGPU_GTT_IDLE_H

/*
 * How much of Linux's memory a GPU buffer may take: all of it except what the kernel holds and what was used in the last seconds.  No amount is kept for programs, the
 * desktop or a game.  The arithmetic is here (host test: tests/virtgpu_gtt_idle_host.c, plain C); virtgpu_gtt_idle.c measures (tests/virtgpu_idle_uml_host.py).
 *
 * Linux's own lists do not say which pages are in use: they are only sorted when memory is short.  So a sample of 4096 pages spread over all memory is looked at every
 * 3 s: was it touched since the last time (page tables' accessed bits, read(), a new page)?  The share of untouched ones is the share of memory that is idle.
 * Page cache that was read once and is mapped nowhere is idle at once: a game streams gigabytes of files through it in the very seconds in which it takes its buffers.
 * What was read ahead for it is in use until it is read.
 *
 * The same looks say whose pages go when room is made, and of which kind: those that went unused longest (vgtt_cold_weight, mm/vmscan.c).
 * How much of each kind goes also depends on what comes back (vgtt_file_share).
 */
#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/pfn.h>
#include <linux/types.h>
#include <linux/virtio_gpu.h>
#endif
#include "virtgpu_gtt_policy.h"

#define VGTT_IDLE_SLOTS		4096u	/* one page in each 4096th of memory: on the console within 100 MiB */
#define VGTT_IDLE_BATCHES	12u	/* looked at in turns, one every VGTT_IDLE_TICK: each page every 3 s */
#define VGTT_IDLE_TICK		(HZ / 4)
/*
 * A page is idle for a game when it was untouched at two looks in a row (6 to 9 s), for the desktop at one (3 to 6 s): KWin still finds memory beside a game that
 * took all it could.
 */
#define VGTT_IDLE_GAME		2u
#define VGTT_IDLE_DESKTOP	1u
#define VGTT_IDLE_AGES		256u	/* looks are counted up to here: 13 minutes */

/*
 * What the kernel can still grow by in the normal zone, the only one its memory can live in, once GPU buffers have taken what they may there: they neither move nor
 * can be swapped, so without it the next kernel allocation finds nothing.  On top of what the kernel holds at that moment and of Linux's own low mark.
 */
#define VGTT_KERNEL_GROWTH	(128ULL << 20)

/* The state of memory in pages. */
struct vgtt_mem {
	long free, reserve;		/* free pages; what Linux keeps free itself (totalreserve_pages) */
	long file, anon;		/* idle page cache; idle program pages (and tmpfs), which need swap */
	long slab;			/* the kernel's reclaimable memory */
	long owed;			/* pages in use that were reclaimed all the same and are about to come back */
	long swap_ram, swap_disk;	/* free swap that stays in memory, compressed (zram); on a disk */
	long movable, spare;		/* where buffers can go: the movable zone's free and reclaimable pages above Linux's marks; vgtt_normal_spare's */
};

/* How often in a row a page was found untouched, now that it was looked at again. */
static inline unsigned int vgtt_idle_age(unsigned int age, bool untouched)
{
	return !untouched ? 0 : age < VGTT_IDLE_AGES - 1 ? age + 1 : age;
}

/*
 * The age from which on pages count as cold: the quarter of the sample that went unused longest is, or what is idle for a game, if that is less.  0, all of them, if
 * nothing is idle.  @ages: how many pages there are of each.
 */
static inline unsigned int vgtt_cold_age(const u16 ages[VGTT_IDLE_AGES])
{
	unsigned int age = VGTT_IDLE_AGES, all = 0, cold = 0, i;

	for (i = 0; i < VGTT_IDLE_AGES; i++)
		all += ages[i];
	while (age > (cold ? VGTT_IDLE_GAME : 0) && cold * 4 <= all)
		cold += ages[--age];
	return age;
}

/*
 * How much a list with @n sampled pages, @cold of them cold, gives compared to what its length says (@even), when all lists have @all and @all_cold.  One that is too
 * short to be in the sample gives next to nothing: there is little to gain, and it is the sound server's.  At most 16 times, so that a 16th of a list (mm/vmscan.c) is
 * never more than all.  Never 0: that says that nobody measures.
 */
static inline unsigned int vgtt_cold_weight(unsigned int cold, unsigned int n, unsigned int all_cold, unsigned int all, unsigned int even)
{
	u64 weight = !all_cold ? even : n ? (u64)even * cold * all / ((u64)all_cold * n) : 0;

	return !weight ? 1 : weight < 16 * even ? weight : 16 * even;
}

/* What came back is forgotten in 8 s: @sum of what is counted at every VGTT_IDLE_TICK, @new since the last. */
static inline unsigned long vgtt_lately(unsigned long sum, unsigned long new)
{
	return sum - sum / 32 + new;
}

/*
 * Ages say who used what last, not who will miss it: page cache read once is cold at once, and a game that comes back to its files every few seconds reads them from the
 * disk each time, beside program memory nobody used for a minute.  In Borderlands 4 0.5 GB of page cache was replaced every 7 s and four pages in five were read again,
 * 1.6 GB of program memory every 65 s.  So reclaim learns which kind it takes too much of.
 *
 * Lately @file pages came back to the @nfile of page cache and @anon to the @nanon program pages: the kind that loses more for each page it has gives less, until both lose
 * the same.  Then no page is worth more in the other kind.  All that come back count, not only those that more memory would have kept: else a game that needs longer for
 * its round loses its memory to files nobody reads again.
 * Returns the new @share, how much page cache gives compared to VGTT_SHARE_EVEN; it changes by an 8th at most, four times a second.  Next to nothing came back: it goes
 * to even.
 */
#define VGTT_SHARE_EVEN	4096u

static inline unsigned int vgtt_file_share(unsigned int share, u64 file, u64 nfile, u64 anon, u64 nanon)
{
	const u64 f = (file + nfile * share / VGTT_SHARE_EVEN / 1024) * nanon, a = (anon + nanon / 1024) * nfile;

	if (!(f + a))
		return share;
	share = share * (7 * (f + a) + 2 * a) / (8 * (f + a));
	return share < VGTT_SHARE_EVEN / 16 ? VGTT_SHARE_EVEN / 16 : share > VGTT_SHARE_EVEN * 16 ? VGTT_SHARE_EVEN * 16 : share;
}

static inline unsigned int vgtt_idle_min_age(enum vgtt_class cls)
{
	return cls == VGTT_GAME ? VGTT_IDLE_GAME : VGTT_IDLE_DESKTOP;
}

/*
 * Of @idle program pages counted when the lists held @then, what is left with @now on them and @stolen reclaimed since.  What left the lists is taken for idle: it is free memory
 * now, and counting it twice would grant it twice.
 */
static inline long vgtt_idle_left(long idle, long then, long now, long stolen)
{
	long gone = then - now > stolen ? then - now : stolen;

	idle -= gone > 0 ? gone : 0;
	if (idle > now)
		idle = now;
	return idle > 0 ? idle : 0;
}

/*
 * Linux does not know which pages are idle, and when much is asked for at once it also takes ones in use.  They come back within moments: until then their memory is not
 * free.  Else a game would get it, and the programs in use would push each other out for good.  @owed so far, and since then @stolen pages were reclaimed, @idle of them
 * idle, and @back came back.  What does not come back is forgotten in the time a page takes to become idle.
 */
static inline long vgtt_idle_owed(long owed, long stolen, long idle, long back)
{
	owed -= (owed + 2 * (long)VGTT_IDLE_BATCHES - 1) / (2 * (long)VGTT_IDLE_BATCHES);
	owed += (stolen > idle ? stolen - idle : 0) - back;
	return owed > 0 ? owed : 0;
}

/* Page cache nobody uses: of the @now pages on the lists all but those found in use.  What was read since the count is taken for read once. */
static inline long vgtt_idle_cache(long used, long now)
{
	return now > used ? now - used : 0;
}

/* Pages that buffers may take now.  A page swapped to zram frees two thirds of itself. */
static inline u64 vgtt_idle_pages(const struct vgtt_mem *m)
{
	long zram = m->anon < m->swap_ram ? m->anon : m->swap_ram;
	long disk = m->anon - zram < m->swap_disk ? m->anon - zram : m->swap_disk;
	long all = m->free - m->reserve + m->file + m->slab + zram / 3 * 2 + disk - m->owed;
	long place = m->movable + (m->spare > 0 ? m->spare : 0);

	if (all > place)
		all = place;
	return all > 0 ? all : 0;
}

/* Pages of the normal zone buffers may still take: @free, its page cache @file and program pages @anon as far as @swap goes, less Linux's low mark and @growth. */
static inline long vgtt_spare_pages(long free, long file, long anon, long swap, long low, long growth)
{
	return free + file + (anon < swap ? anon : swap) - low - growth;
}

#ifdef __KERNEL__
/*
 * Bytes a buffer of @cls may take now, without the driver's ready blocks and without what was promised to others.  @told: it may have them
 * although others use them: whatever can be swapped out counts, used lately or not.  Never sleeps; reads counters only.
 */
u64 vgtt_idle(enum vgtt_class cls, bool told);
/* 2 MiB blocks buffers may still take from the normal zone; 0 or less: none. */
long vgtt_normal_spare(void);
/* The looks at the sample; until the first two are over nothing in use counts as idle. */
void vgtt_idle_start(void);
void vgtt_idle_stop(void);
#endif

#endif
