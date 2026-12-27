// SPDX-License-Identifier: GPL-2.0
/*
 * kernel/drivers/gpu/drm/virtio/virtgpu_contig.c in a running kernel (tests/virtgpu_contig_uml_host.py): the real page allocator, migration and CMA.
 * The movable zone (1.5 GiB, with the CMA areas of a 3840x2160 display at its start) is filled the way a used guest's is: page cache with holes (shmem: it
 * migrates), 2 MiB GPU blocks that never move, long-term pins, and pages somebody holds for a while.
 */
#include <linux/blkdev.h>
#include <linux/cma.h>
#include <linux/delay.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/init_syscalls.h>
#include <linux/kdev_t.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/major.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/mmu_context.h>
#include <linux/mmzone.h>
#include <linux/pagemap.h>
#include <linux/prandom.h>
#include <linux/reboot.h>
#include <linux/sched/mm.h>
#include <linux/shmem_fs.h>
#include <linux/swap.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include "virtgpu_contig.h"

#define SLOT		512UL				/* pages of 2 MiB */
#define SCREEN		(16 * SLOT)			/* a 3840x2160 buffer: 32 MiB */
#define AREA		(VGTT_CONTIG_PIECES * SCREEN)
#define PINS		2048
#define GAME_CHAIN	(VGTT_CONTIG_PLACES / 2)	/* a Vulkan game's swapchain */

static int failures;
#define CHECK(c, fmt, ...) do { if (!(c)) { failures++; pr_emerg("FAIL %d: %s: " fmt "\n", __LINE__, #c, ##__VA_ARGS__); } } while (0)

static struct zone *mz;
static struct file *cache;
static unsigned long cache_pages, area_pfn;
static struct rnd_state rnd;

static bool in_area(unsigned long pfn)
{
	return pfn >= area_pfn && pfn < area_pfn + AREA;
}

static unsigned long area_in_use(void)
{
	return AREA - zone_page_state(mz, NR_FREE_CMA_PAGES);
}

static struct page *cache_page(unsigned long index)
{
	struct page *page = shmem_read_mapping_page(cache->f_mapping, index);

	if (!IS_ERR(page))
		set_page_dirty(page);
	return page;
}

static void cache_fill(unsigned long leave_free)
{
	while (zone_page_state(mz, NR_FREE_PAGES) > leave_free) {
		struct page *page = cache_page(cache_pages);

		if (IS_ERR(page))
			break;
		put_page(page);
		cache_pages++;
	}
}

/* Pages dropped at random, and as many read again: new pages, wherever the allocator has room. */
static void cache_churn(unsigned long n)
{
	while (n--) {
		loff_t at = (loff_t)(prandom_u32_state(&rnd) % cache_pages) << PAGE_SHIFT;
		struct page *page;

		shmem_truncate_range(file_inode(cache), at, at + PAGE_SIZE - 1);
		page = cache_page(prandom_u32_state(&rnd) % cache_pages);
		if (!IS_ERR(page))
			put_page(page);
	}
}

static bool whole(unsigned long pfn)
{
	return pfn && !(pfn % SLOT) && in_area(pfn) && in_area(pfn + SCREEN - 1);
}

/* A swapchain for the display's mode: how many of its buffers are one piece; the longest wait for one. */
static unsigned long chain_get(unsigned long *chain, u64 *worst)
{
	unsigned long i, n = 0;

	for (i = 0; i < VGTT_CONTIG_CHAIN; i++) {
		u64 t = ktime_get_ns();

		chain[i] = virtio_gpu_contig_get(VGTT_SCREEN_COMPOSITOR, SCREEN);
		*worst = max(*worst, ktime_get_ns() - t);
		n += whole(chain[i]);
	}
	return n;
}

static void chain_put(unsigned long *chain)
{
	unsigned long i;

	for (i = 0; i < VGTT_CONTIG_CHAIN; i++)
		if (chain[i])
			virtio_gpu_contig_put(chain[i], SCREEN);
}

/*
 * Programs that compute, and one that must react at once: at every tick it looks for a page that is locked because it is being moved, and waits for it as a page fault does.
 * There is one CPU: whoever is seen moving pages has lost it.
 */
static struct {
	bool stop;
	atomic_t running;
	unsigned long waits;
	u64 worst;
} beside;

static int computes(void *arg)
{
	while (!READ_ONCE(beside.stop))
		cond_resched();
	atomic_dec(&beside.running);
	return 0;
}

static int reacts(void *arg)
{
	unsigned long pfn;
	u64 t;

	sched_set_fifo(current);
	while (!READ_ONCE(beside.stop)) {
		for (pfn = mz->zone_start_pfn; pfn < zone_end_pfn(mz) && !PageLocked(pfn_to_page(pfn)); pfn++)
			;
		t = ktime_get_ns();
		schedule_timeout_uninterruptible(1);
		if (pfn == zone_end_pfn(mz) || !PageLocked(pfn_to_page(pfn)))
			continue;
		while (PageLocked(pfn_to_page(pfn)))
			schedule_timeout_uninterruptible(1);
		beside.waits++;
		beside.worst = max(beside.worst, ktime_get_ns() - t);
	}
	atomic_dec(&beside.running);
	return 0;
}

/* One page held in every area that is not in use, as while it is under I/O: the area does not empty.  How many areas. */
static unsigned long held[VGTT_CONTIG_PIECES];

static unsigned long hold_pages(void)
{
	unsigned long i, n = 0;

	for (i = 0; i < VGTT_CONTIG_PIECES; i++) {
		unsigned long pfn = area_pfn + i * SCREEN + SCREEN / 2;

		if (!alloc_contig_range(pfn, pfn + 1, MIGRATE_CMA, GFP_KERNEL)) {
			held[i] = pfn;
			n++;
		}
	}
	return n;
}

static void let_go(struct work_struct *work)
{
	int i;

	for (i = 0; i < VGTT_CONTIG_PIECES; i++)
		if (held[i])
			free_contig_range(held[i], 1);
	memset(held, 0, sizeof(held));
}
static DECLARE_DELAYED_WORK(let_go_work, let_go);

/* As after VGTT_CONTIG_LINGER: the ready pieces are Linux's again. */
static void expire(void)
{
	virtio_gpu_contig_fini();
}

/*
 * Page cache of a disk's files, by turns: mapped by a program (its code), read again and again, read once, read ahead.  Every place it lies in is emptied for GPU
 * blocks: what is in use or still to be read is there afterwards, without the disk, and what was read once is gone.  Then files that were just read once: a place of
 * theirs is not given at the first look, only at the next.  A thread of its own: it has the program's address space.
 */
#define FILE_PAGES	(64 * SLOT)
#define FILE_USE(i)	((i) / 16 % 4)			/* 0 mapped, 1 read again, 2 read once, 3 read ahead; a page fault maps its neighbours in 64 KiB too */

static int file_cache_test(void *arg)
{
	struct mm_struct *mm = mm_alloc();
	struct file *disk = bdev_file_open_by_dev(MKDEV(RAMDISK_MAJOR, 0), BLK_OPEN_READ, NULL, NULL);
	unsigned long at, i, r, emptied = 0, lost[4] = { }, unmapped = 0, there[2] = { };
	struct page *blocks[VGTT_VACATE_BLOCKS];
	enum vgtt_vacated look[2];
	struct address_space *mapping;
	struct folio *folio;

	CHECK(mm && !IS_ERR(disk), "setup");
	if (!mm || IS_ERR(disk))
		goto out;
	mapping = disk->f_mapping;
	mapping_set_gfp_mask(mapping, GFP_HIGHUSER_MOVABLE);	/* as a file system's; a disk's own cache is the kernel's */
	kthread_use_mm(mm);
	at = vm_mmap(disk, SZ_256M, FILE_PAGES * PAGE_SIZE, PROT_READ, MAP_SHARED | MAP_FIXED, 0);
	CHECK(at == SZ_256M, "mmap: %ld", (long)at);
	for (i = 0; i < FILE_PAGES; i++) {
		folio = read_mapping_folio(mapping, i, NULL);
		CHECK(!IS_ERR(folio), "read");
		if (IS_ERR(folio))
			goto unuse;
		folio_clear_referenced(folio);		/* read_mapping_folio read it: as read ahead, nobody has */
		folio_put(folio);
	}
	lru_add_drain_all();
	for (i = 0; i < FILE_PAGES; i++) {
		if (FILE_USE(i) == 0) {
			mmap_read_lock(mm);
			CHECK(!fixup_user_fault(mm, at + i * PAGE_SIZE, 0, NULL), "fault");
			mmap_read_unlock(mm);
		} else if (FILE_USE(i) < 3) {
			folio = filemap_get_folio(mapping, i);
			folio_mark_accessed(folio);
			if (FILE_USE(i) == 1)
				folio_mark_accessed(folio);
			folio_put(folio);
		}
	}
	lru_add_drain_all();
	for (i = 0; i < FILE_PAGES; i++) {
		unsigned long pfn;

		if (FILE_USE(i) < 2)
			continue;
		folio = filemap_get_folio(mapping, i);
		if (IS_ERR(folio))
			continue;	/* its place was emptied already */
		pfn = pageblock_start_pfn(folio_pfn(folio));
		folio_put(folio);
		if (page_zone(pfn_to_page(pfn)) != mz || in_area(pfn) || lkl_alloc_pageblock(pfn, VGTT_VACATE_ORDER, GFP_KERNEL | __GFP_NORETRY | __GFP_NOWARN))
			continue;
		emptied++;
		for (unsigned long b = 0; b < VGTT_VACATE_BLOCKS; b++)
			__free_pages(pfn_to_page(pfn + (b << VGTT_VACATE_ORDER)), VGTT_VACATE_ORDER);
	}
	for (i = 0; i < FILE_PAGES; i++) {
		folio = filemap_get_folio(mapping, i);
		if (IS_ERR(folio)) {
			lost[FILE_USE(i)]++;
			continue;
		}
		unmapped += FILE_USE(i) == 0 && !folio_mapped(folio);
		folio_put(folio);
	}
	pr_emerg("%lu places of page cache emptied: of %lu pages each it dropped %lu mapped, %lu read again, %lu read once, %lu read ahead\n", emptied, FILE_PAGES / 4,
		 lost[0], lost[1], lost[2], lost[3]);
	CHECK(emptied >= FILE_PAGES / pageblock_nr_pages / 2, "%lu", emptied);
	CHECK(!lost[0] && !unmapped, "code in use went back to the disk: %lu, %lu unmapped", lost[0], unmapped);
	CHECK(!lost[1], "%lu", lost[1]);
	CHECK(lost[2] > FILE_PAGES / 8, "cache nobody uses was copied instead: %lu", lost[2]);
	CHECK(!lost[3], "%lu pages went back to the disk before they were read", lost[3]);
	vm_munmap(at, FILE_PAGES * PAGE_SIZE);

	/* in places of its own */
	invalidate_mapping_pages(mapping, 0, -1);
	shmem_truncate_range(file_inode(cache), 0, -1);
	lru_add_drain_all();
	for (i = 0; i < FILE_PAGES; i++) {
		folio = read_mapping_folio(mapping, i, NULL);
		CHECK(!IS_ERR(folio), "read");
		if (IS_ERR(folio))
			goto unuse;
		folio_put(folio);
	}
	lru_add_drain_all();
	for (r = 0; r < 2; r++) {
		look[r] = virtio_gpu_vacate(ZONE_MOVABLE, 0, blocks);
		for (i = 0; look[r] == VGTT_VACATED && i < VGTT_VACATE_BLOCKS; i++)
			__free_pages(blocks[i], VGTT_VACATE_ORDER);
		there[r] = mapping->nrpages;
	}
	pr_emerg("files just read: %lu of %lu pages there after the first look, %lu after the second\n", there[0], FILE_PAGES, there[1]);
	CHECK(look[0] == VGTT_VACATE_NONE && there[0] == FILE_PAGES, "%d, %lu", look[0], there[0]);
	CHECK(look[1] == VGTT_VACATED && there[1] < FILE_PAGES && there[1] >= FILE_PAGES - pageblock_nr_pages, "%d, %lu", look[1], there[1]);
unuse:
	kthread_unuse_mm(mm);
	invalidate_mapping_pages(mapping, 0, -1);
out:
	if (!IS_ERR(disk))
		fput(disk);
	if (mm)
		mmput(mm);
	complete(arg);
	return 0;
}

/* ---- programs that swap ---- */

static struct {
	bool stop;
	atomic_t running;
} swapping;

/* The second RAM disk is the swap device.  A thread of its own: the path has to be in a program's memory. */
static int swap_on(void *arg)
{
	struct file *disk = bdev_file_open_by_dev(MKDEV(RAMDISK_MAJOR, 1), BLK_OPEN_READ | BLK_OPEN_WRITE, NULL, NULL);
	union swap_header *header = (void *)get_zeroed_page(GFP_KERNEL);
	struct mm_struct *mm = mm_alloc();
	unsigned long at;
	loff_t pos = 0;
	long ret;

	CHECK(!IS_ERR(disk) && header && mm, "setup");
	header->info.version = 1;
	header->info.last_page = (1024 << 8) - 1;
	memcpy(header->magic.magic, "SWAPSPACE2", 10);
	CHECK(kernel_write(disk, header, PAGE_SIZE, &pos) == PAGE_SIZE, "swap header");
	vfs_fsync(disk, 0);
	fput(disk);
	kthread_use_mm(mm);
	at = vm_mmap(NULL, SZ_64M, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, 0);
	CHECK(at == SZ_64M && !copy_to_user((void __user *)at, "/swap", 6), "path");
	ret = sys_swapon((const char __user *)at, 0);
	CHECK(!ret, "swapon: %ld", ret);
	vm_munmap(at, PAGE_SIZE);
	kthread_unuse_mm(mm);
	mmput(mm);
	free_page((unsigned long)header);
	complete(arg);
	return 0;
}

/* Reads and writes all over more memory than there is.  Every sixteenth page has a number in it and goes to the swap device and back; Linux only notes the empty ones. */
static int swaps(void *arg)
{
	struct rnd_state r;

	prandom_seed_state(&r, 2);
	while (!READ_ONCE(swapping.stop)) {
		unsigned long at = prandom_u32_state(&r) % cache_pages, *word;
		struct page *page = cache_page(at);

		if (!IS_ERR(page)) {
			word = page_address(page);
			CHECK(!*word || (*word == at && !(at % 16)), "page %lu has the content of %lu", at, *word);
			if (!(at % 16))
				*word = at;
			put_page(page);
		}
		cond_resched();
	}
	atomic_dec(&swapping.running);
	return 0;
}

static unsigned long swapped(int item)
{
	static unsigned long events[NR_VM_EVENT_ITEMS];

	all_vm_events(events);
	return events[item];
}

/* The images of a game's swapchain: how many are one piece, outside the areas and in no other one's; the longest wait for one. */
static unsigned long game_get(unsigned long *image, const unsigned long *other, u64 *worst)
{
	unsigned long i, k, n = 0;

	for (i = 0; i < GAME_CHAIN; i++) {
		u64 t = ktime_get_ns();

		image[i] = virtio_gpu_contig_get(VGTT_SCREEN_GAME, SCREEN);
		*worst = max(*worst, ktime_get_ns() - t);
		if (!image[i])
			continue;
		CHECK(!(image[i] % SLOT) && !in_area(image[i]) && !in_area(image[i] + SCREEN - 1), "%lx", image[i]);
		for (k = 0; k < i; k++)
			CHECK(image[k] != image[i], "one piece twice");
		for (k = 0; other && k < GAME_CHAIN; k++)
			CHECK(other[k] != image[i], "one piece twice");
		clear_highpage(pfn_to_page(image[i]));
		clear_highpage(pfn_to_page(image[i] + SCREEN - 1));
		n++;
	}
	return n;
}

static void game_put(unsigned long *image)
{
	unsigned long i;

	for (i = 0; i < GAME_CHAIN; i++)
		if (image[i])
			virtio_gpu_contig_put(image[i], SCREEN);
}

/* The places of a game that just opened a window are there. */
static void places_wait(void)
{
	unsigned long pfn, n = 0, tries;

	for (tries = 0; tries < 100 && n < (AREA + VGTT_CONTIG_PLACES * SCREEN) / pageblock_nr_pages; tries++) {
		msleep(100);
		for (pfn = mz->zone_start_pfn, n = 0; pfn < zone_end_pfn(mz); pfn += pageblock_nr_pages)
			n += get_pageblock_migratetype(pfn_to_page(pfn)) == MIGRATE_CMA;
	}
	CHECK(tries < 100, "%lu pageblocks kept from GPU blocks", n);
}

/*
 * A desktop whose programs have all the areas they may have, then a Vulkan game: it opens a window, fills memory with GPU blocks that do not move until programs swap, goes
 * fullscreen, and changes its settings again and again, the new swapchain beside the old one.  Then the display's mode changes, and all of it is Linux's again at the end.
 */
static void game_test(void)
{
	DECLARE_COMPLETION_ONSTACK(swap_ready);
	unsigned long screen[VGTT_CONTIG_CHAIN], next[VGTT_CONTIG_CHAIN], desktop[VGTT_CONTIG_PROGRAMS], image[2][GAME_CHAIN], i, r, n, got, in, out, taken = 0;
	unsigned int flags;
	struct page *page, *tmp;
	LIST_HEAD(blocks);
	u64 worst = 0, first = 0;

	CHECK(!init_mknod("/swap", S_IFBLK | 0600, new_encode_dev(MKDEV(RAMDISK_MAJOR, 1))), "node");
	CHECK(!IS_ERR(kthread_run(swap_on, &swap_ready, "swap-on")), "thread");
	wait_for_completion(&swap_ready);

	expire();
	CHECK(chain_get(screen, &worst) == VGTT_CONTIG_CHAIN, "swapchain");
	for (i = got = 0; i < VGTT_CONTIG_PROGRAMS; i++) {
		desktop[i] = virtio_gpu_contig_get(VGTT_SCREEN_SHARED, SCREEN);
		got += whole(desktop[i]);
	}
	CHECK(got == VGTT_CONTIG_PROGRAMS, "%lu", got);
	CHECK(!virtio_gpu_contig_get(VGTT_SCREEN_PROGRAM, SCREEN), "the desktop has all there is for programs");

	virtio_gpu_contig_window(true);
	places_wait();
	/* the game's memory: until 160 MiB of the zone outside areas and places are left to programs */
	flags = memalloc_flags_save(PF_MEMALLOC_NOCMA);
	for (r = 0; r < (1536 - 32 * (VGTT_CONTIG_PIECES + VGTT_CONTIG_PLACES) - 128 - 160) / 2; r++) {
		struct page *two[VGTT_VACATE_BLOCKS];

		page = alloc_pages(GFP_NOWAIT | __GFP_HIGHMEM | __GFP_MOVABLE | __GFP_COMP | __GFP_NOWARN, 9);
		for (i = 0; !page && i < 64; i++) {
			memalloc_flags_restore(flags);
			switch (virtio_gpu_vacate(ZONE_MOVABLE, VGTT_VACATE_ANY, two)) {
			case VGTT_VACATED:
				page = two[0];
				for (n = 1; n < VGTT_VACATE_BLOCKS; n++)
					__free_pages(two[n], 9);
				break;
			default:
				shmem_truncate_range(file_inode(cache), (loff_t)taken * PAGE_SIZE, (loff_t)(taken + SLOT) * PAGE_SIZE - 1);
				taken += SLOT;
			}
			flags = memalloc_flags_save(PF_MEMALLOC_NOCMA);
		}
		if (!page)
			break;
		list_add_tail(&page->lru, &blocks);
	}
	memalloc_flags_restore(flags);
	cache_pages = 800 << 8;		/* what programs use: more than is left */
	atomic_set(&swapping.running, 2);
	CHECK(!IS_ERR(kthread_run(swaps, NULL, "swaps")) && !IS_ERR(kthread_run(swaps, NULL, "swaps")), "thread");
	msleep(3000);
	in = swapped(PSWPIN);
	out = swapped(PSWPOUT);

	first = 0;
	got = game_get(image[0], NULL, &first);
	pr_emerg("a game goes fullscreen, %lu MiB of GPU blocks in memory: %lu of %d images in one piece, longest wait %llu ms\n", r * 2, got, GAME_CHAIN, first / NSEC_PER_MSEC);
	CHECK(got == GAME_CHAIN && r > 100, "%lu, %lu blocks", got, r);
	for (r = got = 0, worst = 0; r < 10; r++) {
		got += game_get(image[~r & 1], image[r & 1], &worst);
		game_put(image[r & 1]);
		msleep(200);
	}
	pr_emerg("ten changes of its settings: %lu of %d images in one piece, longest wait %llu ms; programs swapped %lu MiB in and %lu out meanwhile\n", got, 10 * GAME_CHAIN,
		 worst / NSEC_PER_MSEC, (swapped(PSWPIN) - in) >> 8, (swapped(PSWPOUT) - out) >> 8);
	CHECK(got == 10 * GAME_CHAIN, "%lu", got);
	CHECK(swapped(PSWPIN) - in > 1000 && swapped(PSWPOUT) - out > 1000, "programs did not swap");
	worst = 0;
	got = chain_get(next, &worst);
	pr_emerg("a change of mode beside the game: %lu of %d in one piece, longest wait %llu ms\n", got, VGTT_CONTIG_CHAIN, worst / NSEC_PER_MSEC);
	CHECK(got == VGTT_CONTIG_CHAIN, "%lu", got);
	WRITE_ONCE(swapping.stop, true);
	while (atomic_read(&swapping.running))
		msleep(10);

	chain_put(next);
	game_put(image[0]);
	virtio_gpu_contig_window(false);
	list_for_each_entry_safe(page, tmp, &blocks, lru) {
		list_del(&page->lru);
		__free_pages(page, 9);
	}
	for (i = 0; i < VGTT_CONTIG_PROGRAMS; i++)
		if (desktop[i])
			virtio_gpu_contig_put(desktop[i], SCREEN);
	chain_put(screen);
	expire();
	shmem_truncate_range(file_inode(cache), 0, -1);
	lru_add_drain_all();
	drain_all_pages(mz);
	for (i = mz->zone_start_pfn, n = 0; i < zone_end_pfn(mz); i += pageblock_nr_pages)
		n += get_pageblock_migratetype(pfn_to_page(i)) == MIGRATE_CMA;
	CHECK(n == AREA / pageblock_nr_pages, "%lu pageblocks still kept from GPU blocks", n - AREA / pageblock_nr_pages);
}

/*
 * The driver's side (virtgpu_gtt.c): a game's blocks, which it can move.  Each has its number in every word of every page: a block that was moved must still have it, wherever it
 * is, and nobody else writes there.
 */
static struct game_block {
	struct page *page;
	bool busy;			/* being made or freed: it cannot be moved now */
} game[1024];
static unsigned long game_blocks, game_moved, game_refused;
static DEFINE_MUTEX(game_lock);

static void block_write(struct page *page, unsigned long value)
{
	unsigned long i;

	for (i = 0; i < SLOT; i++)
		memset64(page_address(page + i), value << 32 | i, PAGE_SIZE / 8);
}

static bool block_right(struct page *page, unsigned long value)
{
	unsigned long i, at;

	for (i = 0; i < SLOT; i++)
		for (at = 0; at < PAGE_SIZE / 8; at++)
			if (((u64 *)page_address(page + i))[at] != (value << 32 | i))
				return false;
	return true;
}

static struct page *block_make(void)
{
	unsigned int flags = memalloc_flags_save(PF_MEMALLOC_NOCMA), i;
	struct page *page = alloc_pages(GFP_NOWAIT | __GFP_HIGHMEM | __GFP_MOVABLE | __GFP_COMP | __GFP_NOWARN, 9), *two[VGTT_VACATE_BLOCKS];

	memalloc_flags_restore(flags);
	for (i = 0; !page && i < 256; i++)
		switch (virtio_gpu_vacate(ZONE_MOVABLE, VGTT_VACATE_ANY, two)) {
		case VGTT_VACATED:
			page = two[0];
			for (i = 1; i < VGTT_VACATE_BLOCKS; i++)
				__free_pages(two[i], 9);
			break;
		case VGTT_VACATE_NOMEM:		/* programs' memory is swapped out */
			if (!cache_pages)
				return NULL;
			cache_pages -= min(cache_pages, 2 * SLOT);
			shmem_truncate_range(file_inode(cache), (loff_t)cache_pages * PAGE_SIZE, -1);
			break;
		default:
			cond_resched();
		}
	return page;
}

static void block_put(struct page *page)
{
	if (!virtio_gpu_contig_unlend(page))
		__free_pages(page, 9);
}

void virtio_gpu_gtt_movable(unsigned long start, unsigned long nblocks, unsigned long *map)
{
	unsigned long i, at;

	mutex_lock(&game_lock);
	for (i = 0; i < game_blocks; i++) {
		at = game[i].page && !game[i].busy ? (page_to_pfn(game[i].page) - start) / SLOT : nblocks;
		if (at < nblocks)
			__set_bit(at, map);
	}
	mutex_unlock(&game_lock);
}

int virtio_gpu_gtt_evacuate(unsigned long pfn, unsigned long npages)
{
	unsigned long i, k;
	int ret = 0;

	mutex_lock(&game_lock);
	if (game_refused) {		/* the GPU does not come to rest */
		game_refused--;
		ret = -ENOMEM;
	}
	for (i = 0; i < game_blocks && !ret; i++) {
		struct page *from = game[i].page, *to;

		if (!from || game[i].busy || page_to_pfn(from) - pfn >= npages)
			continue;
		to = block_make();
		if (!to) {
			ret = -ENOMEM;
			break;
		}
		CHECK(page_to_pfn(to) - pfn >= npages, "a block for the place that is being emptied comes out of it");
		for (k = 0; k < SLOT; k++)
			copy_highpage(to + k, from + k);
		block_write(from, 0xdead);
		game[i].page = to;
		game_moved++;
		block_put(from);
	}
	mutex_unlock(&game_lock);
	return ret;
}

static unsigned long game_wrong(void)
{
	unsigned long i, wrong = 0;

	for (i = 0; i < game_blocks; i++)
		wrong += game[i].page && !block_right(game[i].page, i + 1);
	return wrong;
}

static void game_end(void)
{
	unsigned long i;

	for (i = 0; i < game_blocks; i++)
		if (game[i].page)
			block_put(game[i].page);
	game_blocks = 0;
}

/* @more blocks for the game: other memory first, then what is kept for screen images.  How many of those. */
static unsigned long game_grow(unsigned long more)
{
	unsigned long lent = 0;

	while (more-- && game_blocks < ARRAY_SIZE(game)) {
		struct page *page;

		while (!(page = block_make())) {
			page = virtio_gpu_contig_lend(true);
			lent += page != NULL;
			if (page || !cache_pages)
				break;
			cache_pages -= min(cache_pages, 2 * SLOT);	/* the pages in the places have nowhere to go: programs' memory is swapped out */
			shmem_truncate_range(file_inode(cache), (loff_t)cache_pages * PAGE_SIZE, -1);
		}
		if (!page)
			break;
		block_write(page, game_blocks + 1);
		game[game_blocks++].page = page;
	}
	return lent;
}

static void free_later(struct work_struct *work)
{
	mutex_lock(&game_lock);
	block_put(game[0].page);
	game[0].page = NULL;
	mutex_unlock(&game_lock);
}
static DECLARE_DELAYED_WORK(free_later_work, free_later);

/*
 * A game in a window smaller than the display has all memory, what is kept for screen images included, and goes fullscreen at the display's size: its images get one piece each,
 * and its memory is somewhere else, unchanged.  One of its blocks is just being freed, and the GPU does not stop at once.  Then a change of the display's mode beside it.
 */
static void borrowed_test(void)
{
	unsigned long screen[VGTT_CONTIG_CHAIN], next[VGTT_CONTIG_CHAIN], image[GAME_CHAIN], desktop[VGTT_CONTIG_PROGRAMS], lent, free, got, i;
	u64 worst = 0;

	expire();
	cache_pages = 0;
	cache_fill(24 << 8);
	CHECK(chain_get(screen, &worst) == VGTT_CONTIG_CHAIN, "swapchain");
	virtio_gpu_contig_window(true);
	places_wait();
	lent = game_grow(ARRAY_SIZE(game));
	CHECK(lent == (VGTT_CONTIG_PIECES + VGTT_CONTIG_PLACES - VGTT_CONTIG_CHAIN) * SCREEN / SLOT, "%lu blocks", lent);
	/* the images' own memory: the game frees that much before it makes them, or programs are swapped out */
	free = (GAME_CHAIN + VGTT_CONTIG_CHAIN) * SCREEN / SLOT + 8;
	for (i = 1; i < game_blocks && free; i++)
		if (!virtio_gpu_contig_has(page_to_pfn(game[i].page))) {
			block_put(game[i].page);
			game[i].page = NULL;
			free--;
		}
	for (i = 0; i < game_blocks; i++)		/* the first of the lent ones becomes number 0 */
		if (game[i].page && virtio_gpu_contig_has(page_to_pfn(game[i].page)))
			break;
	swap(game[0].page, game[i].page);
	block_write(game[0].page, 1);
	if (game[i].page)
		block_write(game[i].page, i + 1);
	game[0].busy = true;
	game_refused = 2;
	schedule_delayed_work(&free_later_work, msecs_to_jiffies(300));
	worst = 0;
	got = game_get(image, NULL, &worst);
	flush_delayed_work(&free_later_work);
	game[0].busy = false;
	pr_emerg("a game that borrowed %lu MiB kept for screen images goes fullscreen: %lu of %d images in one piece, longest wait %llu ms; %lu blocks moved, %lu wrong\n", lent * 2, got,
		 GAME_CHAIN, worst / NSEC_PER_MSEC, game_moved, game_wrong());
	CHECK(got == GAME_CHAIN && game_moved >= (GAME_CHAIN - 1) * SCREEN / SLOT, "%lu images, %lu moved", got, game_moved);
	CHECK(!game_wrong(), "%lu blocks lost what was in them", game_wrong());
	worst = 0;
	got = chain_get(next, &worst);
	pr_emerg("a change of mode beside it: %lu of %d in one piece, longest wait %llu ms; %lu blocks moved in all, %lu wrong\n", got, VGTT_CONTIG_CHAIN, worst / NSEC_PER_MSEC,
		 game_moved, game_wrong());
	CHECK(got == VGTT_CONTIG_CHAIN && !game_wrong(), "%lu, %lu", got, game_wrong());
	chain_put(next);
	game_put(image);
	game_end();
	virtio_gpu_contig_window(false);

	/* no place was ever made: the game opened no window before it had all memory.  One is made out of its memory for each image; the desktop's programs have their areas */
	expire();
	for (i = 0; i < VGTT_CONTIG_PROGRAMS; i++)
		desktop[i] = virtio_gpu_contig_get(VGTT_SCREEN_SHARED, SCREEN);
	game_moved = 0;
	game_grow(ARRAY_SIZE(game));
	for (i = 0, free = GAME_CHAIN * SCREEN / SLOT + 32; i < game_blocks && free; i += 3, free--) {
		block_put(game[i].page);
		game[i].page = NULL;
	}
	virtio_gpu_contig_window(true);
	worst = 0;
	got = game_get(image, NULL, &worst);
	pr_emerg("a game that had all memory before its first window: %lu of %d images in one piece, longest wait %llu ms; %lu blocks moved, %lu wrong\n", got, GAME_CHAIN,
		 worst / NSEC_PER_MSEC, game_moved, game_wrong());
	CHECK(got == GAME_CHAIN && game_moved && !game_wrong(), "%lu, %lu moved, %lu wrong", got, game_moved, game_wrong());
	game_put(image);
	game_end();
	for (i = 0; i < VGTT_CONTIG_PROGRAMS; i++)
		if (desktop[i])
			virtio_gpu_contig_put(desktop[i], SCREEN);
	virtio_gpu_contig_window(false);
	chain_put(screen);
	expire();
	shmem_truncate_range(file_inode(cache), 0, -1);
}

/*
 * A game whose window is smaller than the display never has an image that needs a place.  When memory is full and its next buffer would be refused, it gets the places and the
 * areas nobody uses; when it ends, the next game finds them again.
 */
static void small_game_test(void)
{
	const unsigned long unused = VGTT_CONTIG_PIECES + VGTT_CONTIG_PLACES - VGTT_CONTIG_CHAIN;
	unsigned long screen[VGTT_CONTIG_CHAIN], image[GAME_CHAIN], r, stray = 0, got;
	struct page *page, *tmp;
	LIST_HEAD(blocks);
	u64 worst = 0;

	cache_pages = 0;
	cache_fill(24 << 8);
	CHECK(chain_get(screen, &worst) == VGTT_CONTIG_CHAIN, "swapchain");
	virtio_gpu_contig_window(true);
	msleep(500);
	CHECK(!virtio_gpu_contig_lend(false), "places lent while other memory may do");
	for (r = 0; (page = virtio_gpu_contig_lend(true)); r++) {
		clear_highpage(page + SLOT - 1);
		list_add_tail(&page->lru, &blocks);
	}
	pr_emerg("a game in a small window got %lu of the %lu MiB kept for screen images\n", r * 2, unused * 32);
	CHECK(r == unused * SCREEN / SLOT, "%lu blocks", r);
	list_for_each_entry_safe(page, tmp, &blocks, lru) {
		list_del(&page->lru);
		stray += !virtio_gpu_contig_unlend(page);
	}
	CHECK(!stray, "%lu blocks of no place", stray);
	for (r = got = 0; r < GAME_CHAIN; r++) {
		image[r] = virtio_gpu_contig_get(VGTT_SCREEN_GAME, SCREEN);
		got += image[r] != 0;
	}
	CHECK(got == GAME_CHAIN, "%lu images of the next game in one piece", got);
	game_put(image);
	virtio_gpu_contig_window(false);
	chain_put(screen);
	expire();
	shmem_truncate_range(file_inode(cache), 0, -1);
}

static int __init contig_test(void)
{
	DECLARE_COMPLETION_ONSTACK(file_cache_done);
	unsigned long chain[VGTT_CONTIG_CHAIN], next[VGTT_CONTIG_CHAIN], program[VGTT_CONTIG_PROGRAMS + 1], extra, before, i, r, got, asked, stray = 0;
	struct page *gpu[64];
	struct folio **pins;
	u64 worst = 0, t0;
	long npins = 0;

	mz = &NODE_DATA(0)->node_zones[ZONE_MOVABLE];
	area_pfn = ALIGN(mz->zone_start_pfn, CMA_MIN_ALIGNMENT_PAGES);
	prandom_seed_state(&rnd, 1);
	pr_emerg("movable zone %lu MiB, CMA %lu MiB\n", zone_managed_pages(mz) >> 8, zone_cma_pages(mz) >> 8);
	CHECK(vgtt_screen_bytes(3840, 2160) == SCREEN << PAGE_SHIFT && vgtt_screen_bytes(1920, 1080) == 10 << 20, "screen sizes");
	CHECK(zone_cma_pages(mz) == AREA, "the area of a 3840x2160 display");
	if (failures)
		goto out;
	lru_add_drain_all();
	before = zone_page_state(mz, NR_FREE_PAGES);
	cache = shmem_file_setup("contig-test", 1LL << 32, VM_NORESERVE);
	pins = vmalloc(array_size(PINS, sizeof(*pins)));
	CHECK(!IS_ERR(cache) && pins, "setup");

	/* 1. GPU blocks stay out of the area even when it is all that is free; ordinary pages use it */
	{
		unsigned int flags = memalloc_flags_save(PF_MEMALLOC_NOCMA);
		struct page *page, *tmp;
		LIST_HEAD(blocks);

		for (r = 0; (page = alloc_pages(GFP_HIGHUSER_MOVABLE | __GFP_COMP | __GFP_NOWARN | __GFP_NORETRY, 9)); r++) {
			stray += in_area(page_to_pfn(page));
			list_add_tail(&page->lru, &blocks);
		}
		memalloc_flags_restore(flags);
		i = 0;
		list_for_each_entry_safe(page, tmp, &blocks, lru) {
			list_del(&page->lru);
			if (i < ARRAY_SIZE(gpu))
				gpu[i++] = page;
			else
				__free_pages(page, 9);
		}
		pr_emerg("%lu GPU blocks until none was left, %lu in the area\n", r, stray);
		CHECK(i == ARRAY_SIZE(gpu) && r * SLOT + AREA + 4096 > before, "GPU blocks did not fill the zone: %lu", r);
	}
	cache_fill(24 << 8);
	lru_add_drain_all();
	pr_emerg("zone full: %lu MiB free, %lu of %lu MiB of the area hold page cache\n", zone_page_state(mz, NR_FREE_PAGES) >> 8, area_in_use() >> 8, AREA >> 8);
	CHECK(area_in_use() > AREA / 2, "Linux does not use the area: %lu pages", area_in_use());
	{
		unsigned int flags = memalloc_flags_save(PF_MEMALLOC_NOCMA);

		shmem_truncate_range(file_inode(cache), 0, (loff_t)cache_pages / 4 * PAGE_SIZE - 1);
		for (i = 0; i < 4096; i++) {
			struct page *page = alloc_page(GFP_HIGHUSER_MOVABLE | __GFP_NOWARN);

			if (page) {
				stray += in_area(page_to_pfn(page));
				__free_page(page);
			}
		}
		memalloc_flags_restore(flags);
	}
	CHECK(!stray, "%lu pages that do not move in the area", stray);
	cache_churn(cache_pages / 2);

	/* 2. long-term pins (io_uring buffers, udmabuf): their pages leave the area */
	npins = memfd_pin_folios(cache, (loff_t)cache_pages / 2 * PAGE_SIZE, ((loff_t)cache_pages / 2 + PINS) * PAGE_SIZE - 1, pins, PINS, &(pgoff_t){ 0 });
	for (i = 0, stray = 0; npins > 0 && i < npins; i++)
		stray += in_area(folio_pfn(pins[i]));
	pr_emerg("%ld pages pinned for good, %lu in the area\n", npins, stray);
	CHECK(npins == PINS && !stray, "long-term pins");

	/* 3. a hundred changes to the display's mode; between two of them the pieces are Linux's and fill up again */
	for (r = got = asked = 0; r < 100; r++) {
		cache_churn(20000);
		got += chain_get(chain, &worst);
		asked += VGTT_CONTIG_CHAIN;
		chain_put(chain);
		if (r % 4)
			expire();	/* every fourth change comes back while the pieces are still ready */
	}
	pr_emerg("mode changes: %lu of %lu buffers in one piece, longest wait %llu us\n", got, asked, worst / 1000);
	CHECK(got * 100 >= asked * 97, "%lu of %lu", got, asked);	/* a busy host makes one late now and then */

	/*
	 * 3b. a login: KWin makes two buffers and makes the third when it first needs it.  In between the splash screen takes the piece that was ready for it and asks for
	 * two more, and pages in all other areas are under I/O for 300 ms.  Then the same for a change of mode: a whole swapchain beside the one that is shown.
	 */
	expire();
	cache_churn(cache_pages / 2);
	for (i = 0; i < 2; i++)
		chain[i] = virtio_gpu_contig_get(VGTT_SCREEN_COMPOSITOR, SCREEN);
	msleep(200);
	program[0] = virtio_gpu_contig_get(VGTT_SCREEN_SHARED, SCREEN);
	CHECK(whole(chain[0]) && whole(chain[1]) && whole(program[0]), "%lx %lx %lx", chain[0], chain[1], program[0]);
	r = hold_pages();
	CHECK(r == VGTT_CONTIG_PIECES - 3, "a page held in every free area: %lu", r);
	schedule_delayed_work(&let_go_work, msecs_to_jiffies(300));
	for (i = 1; i < 3; i++)
		program[i] = virtio_gpu_contig_get(VGTT_SCREEN_SHARED, SCREEN);
	t0 = ktime_get_ns();
	chain[2] = virtio_gpu_contig_get(VGTT_SCREEN_COMPOSITOR, SCREEN);
	t0 = ktime_get_ns() - t0;
	pr_emerg("login: KWin's third buffer after the splash screen's three %s in one piece, after %llu ms\n", whole(chain[2]) ? "is" : "is NOT", t0 / NSEC_PER_MSEC);
	CHECK(whole(chain[2]), "KWin's third buffer is in pieces for the whole session");
	flush_delayed_work(&let_go_work);
	for (i = 0; i < 3; i++)
		if (program[i])
			virtio_gpu_contig_put(program[i], SCREEN);
	expire();
	cache_churn(cache_pages / 2);
	r = hold_pages();
	schedule_delayed_work(&let_go_work, msecs_to_jiffies(300));
	got = chain_get(next, &worst);
	pr_emerg("mode change with a page under I/O in %lu areas: %lu of %d in one piece\n", r, got, VGTT_CONTIG_CHAIN);
	CHECK(r == VGTT_CONTIG_PIECES - VGTT_CONTIG_CHAIN && got == VGTT_CONTIG_CHAIN, "%lu areas, %lu", r, got);
	flush_delayed_work(&let_go_work);
	chain_put(next);
	chain_put(chain);
	expire();
	worst = 0;

	/* 4. a change of mode while the old swapchain is still held and a program in fullscreen has all it may have */
	expire();
	CHECK(chain_get(chain, &worst) == VGTT_CONTIG_CHAIN, "swapchain");
	for (i = got = 0; i < VGTT_CONTIG_PROGRAMS; i++) {
		program[i] = virtio_gpu_contig_get(VGTT_SCREEN_PROGRAM, SCREEN);
		got += whole(program[i]);
	}
	CHECK(got == VGTT_CONTIG_PROGRAMS, "%lu pieces for a program", got);
	/* the program finds no other memory: the areas nobody uses are its too, and Linux's again afterwards */
	{
		struct page *page, *tmp;
		LIST_HEAD(blocks);

		for (r = stray = 0; (page = virtio_gpu_contig_lend(false)); r++) {
			stray += !in_area(page_to_pfn(page)) || page_to_pfn(page) % SLOT;
			clear_highpage(page + SLOT - 1);
			list_add_tail(&page->lru, &blocks);
		}
		got = area_in_use();
		list_for_each_entry_safe(page, tmp, &blocks, lru) {
			list_del(&page->lru);
			stray += !virtio_gpu_contig_unlend(page);
		}
		pr_emerg("lent to a program: %lu of %lu blocks, %lu not of the areas\n", r, VGTT_CONTIG_CHAIN * SCREEN / SLOT, stray);
		CHECK(r == VGTT_CONTIG_CHAIN * SCREEN / SLOT && !stray && got == AREA, "%lu blocks, %lu, %lu pages in use", r, stray, got);
		CHECK(!virtio_gpu_contig_unlend(gpu[0]), "a block of Linux taken for an area's");
	}
	t0 = ktime_get_ns();
	for (i = 0; i < 4; i++)
		CHECK(!virtio_gpu_contig_get(VGTT_SCREEN_PROGRAM, SCREEN), "a program takes the compositor's pieces");
	t0 = ktime_get_ns() - t0;
	CHECK(t0 < 110 * NSEC_PER_MSEC, "a second program's swapchain waited %llu ms", t0 / NSEC_PER_MSEC);
	expire();	/* nothing is ready when the change comes */
	got = chain_get(next, &worst);
	pr_emerg("a second swapchain beside the first and a program's: %lu of %d in one piece\n", got, VGTT_CONTIG_CHAIN);
	CHECK(got == VGTT_CONTIG_CHAIN, "%lu", got);
	for (i = 0; i < VGTT_CONTIG_CHAIN; i++)
		for (r = 0; r < VGTT_CONTIG_CHAIN; r++)
			CHECK(chain[i] != next[r], "one piece twice");
	CHECK(!virtio_gpu_contig_get(VGTT_SCREEN_COMPOSITOR, SCREEN), "more pieces than there are");
	chain_put(next);
	for (i = 1; i < VGTT_CONTIG_PROGRAMS; i++)
		virtio_gpu_contig_put(program[i], SCREEN);
	CHECK(!virtio_gpu_contig_lend(false), "areas lent before the program has its screen buffers");
	CHECK(!virtio_gpu_contig_get(VGTT_SCREEN_SHARED, SCREEN), "a piece for a copy beside a program's own buffer");
	if (VGTT_CONTIG_PROGRAMS)
		virtio_gpu_contig_put(program[0], SCREEN);
	for (i = got = 0; i < VGTT_CONTIG_PROGRAMS; i++) {
		program[i] = virtio_gpu_contig_get(VGTT_SCREEN_SHARED, SCREEN);
		got += whole(program[i]);
	}
	CHECK(got == VGTT_CONTIG_PROGRAMS, "%lu pieces for a Wayland program", got);
	for (i = 0; i < VGTT_CONTIG_PROGRAMS; i++)
		virtio_gpu_contig_put(program[i], SCREEN);
	chain_put(chain);
	expire();

	/* 5. pages in the area held by somebody (I/O under way): the buffer is refused in bounded time and nothing is lost */
	cache_churn(cache_pages / 2);
	r = hold_pages();
	CHECK(r == VGTT_CONTIG_PIECES, "a page held in every piece: %lu", r);
	worst = 0;
	got = chain_get(chain, &worst);
	pr_emerg("a held page in every piece: %lu buffers in one piece, longest wait %llu us\n", got, worst / 1000);
	CHECK(!got && worst < 1200 * NSEC_PER_MSEC, "%lu, %llu us", got, worst / 1000);
	t0 = ktime_get_ns();
	CHECK(!virtio_gpu_contig_get(VGTT_SCREEN_COMPOSITOR, 2 * SCREEN) && ktime_get_ns() - t0 < 50 * NSEC_PER_MSEC, "waited for a buffer no area can hold");
	chain_put(chain);
	let_go(NULL);
	/* the worker may still be trying pieces of the refused swapchain; soon after, all are whole again */
	for (r = 0; (got = chain_get(chain, &worst)) != VGTT_CONTIG_CHAIN && r < 20; r++) {
		chain_put(chain);
		msleep(50);
	}
	pr_emerg("let go: whole again at try %lu\n", r + 1);
	CHECK(got == VGTT_CONTIG_CHAIN, "after they are let go: %lu", got);
	chain_put(chain);

	/* 6. a burst of 2 MiB blocks out of a zone full of page cache that nothing gathered: each found by emptying a place, and none in the screen's areas */
	expire();
	cache_fill(24 << 8);
	cache_churn(cache_pages / 2);
	{
		unsigned int flags = memalloc_flags_save(PF_MEMALLOC_NOCMA);
		struct page *page, *tmp;
		LIST_HEAD(blocks);
		u64 t, slowest = 0, all = 0;

		while ((page = alloc_pages(GFP_NOWAIT | __GFP_HIGHMEM | __GFP_MOVABLE | __GFP_COMP | __GFP_NOWARN, 9)))
			list_add_tail(&page->lru, &blocks);	/* what is free in one piece already */
		for (r = got = stray = 0; r < 96; r++) {
			shmem_truncate_range(file_inode(cache), (loff_t)r * 2 * SLOT * PAGE_SIZE, (loff_t)(r * 2 + 1) * SLOT * PAGE_SIZE - 1);
			t = ktime_get_ns();
			page = alloc_pages(GFP_NOWAIT | __GFP_HIGHMEM | __GFP_MOVABLE | __GFP_COMP | __GFP_NOWARN, 9);
			for (i = 0; !page && i < 8; i++) {
				struct page *two[VGTT_VACATE_BLOCKS];

				memalloc_flags_restore(flags);
				if (virtio_gpu_vacate(ZONE_MOVABLE, VGTT_VACATE_ANY, two) == VGTT_VACATED) {
					page = two[0];
					__free_pages(two[1], 9);
				}
				flags = memalloc_flags_save(PF_MEMALLOC_NOCMA);
			}
			if (!page)	/* nothing is free beside the reserve: what the driver does last */
				page = alloc_pages(GFP_HIGHUSER_MOVABLE | __GFP_COMP | __GFP_NOWARN | __GFP_RETRY_MAYFAIL, 9);
			t = ktime_get_ns() - t;
			all += t;
			slowest = max(slowest, t);
			if (!page)
				continue;
			got++;
			stray += in_area(page_to_pfn(page));
			list_add_tail(&page->lru, &blocks);
		}
		memalloc_flags_restore(flags);
		pr_emerg("burst: %lu of 96 blocks, %llu us each, %llu us the slowest, %lu in the area\n", got, all / 96000, slowest / 1000, stray);
		CHECK(got == 96 && !stray, "%lu, %lu", got, stray);
		list_for_each_entry_safe(page, tmp, &blocks, lru) {
			list_del(&page->lru);
			__free_pages(page, 9);
		}
	}

	/* 6b. while places are emptied and other programs compute: no program waits for a page that is being moved until the mover has its next turn */
	cache_fill(24 << 8);
	cache_churn(cache_pages / 2);
	atomic_set(&beside.running, 5);
	for (i = 0; i < 4; i++)
		CHECK(!IS_ERR(kthread_run(computes, NULL, "computes")), "thread");
	CHECK(!IS_ERR(kthread_run(reacts, NULL, "reacts")), "thread");
	for (r = got = 0; r < 256; r++) {
		struct page *two[VGTT_VACATE_BLOCKS];

		if (virtio_gpu_vacate(ZONE_MOVABLE, VGTT_VACATE_ANY, two) == VGTT_VACATED) {
			got++;
			for (i = 0; i < VGTT_VACATE_BLOCKS; i++)
				__free_pages(two[i], 9);
			cache_churn(4 * SLOT);
		}
	}
	WRITE_ONCE(beside.stop, true);
	while (atomic_read(&beside.running))
		msleep(10);
	pr_emerg("beside four programs that compute: %lu places emptied; a page being moved was waited for %lu times, %llu ms the longest\n",
		 got, beside.waits, beside.worst / NSEC_PER_MSEC);
	CHECK(got >= 32 && beside.worst < 15 * NSEC_PER_MSEC, "%lu places, %llu ms", got, beside.worst / NSEC_PER_MSEC);

	/* 7. page cache in use stays in memory when its place is emptied */
	shmem_truncate_range(file_inode(cache), 0, (loff_t)cache_pages / 2 * PAGE_SIZE - 1);
	CHECK(!IS_ERR(kthread_run(file_cache_test, &file_cache_done, "file-cache")), "thread");
	wait_for_completion(&file_cache_done);

	/* 8. a game on a full desktop, then one in a window, then one that goes fullscreen with the images' memory in use */
	game_test();
	small_game_test();
	borrowed_test();

	/* 9. another size drops the ready pieces; everything comes back at the end */
	msleep(1000);	/* the worker is through with what step 5 left it */
	extra = virtio_gpu_contig_get(VGTT_SCREEN_COMPOSITOR, 5 * SLOT);
	CHECK(extra && in_area(extra), "a piece of another size");
	if (extra)
		virtio_gpu_contig_put(extra, 5 * SLOT);
	expire();
	if (npins > 0)
		unpin_folios(pins, npins);
	for (i = 0; i < ARRAY_SIZE(gpu); i++)
		if (gpu[i])
			__free_pages(gpu[i], 9);
	shmem_truncate_range(file_inode(cache), 0, -1);
	fput(cache);
	flush_delayed_fput();
	lru_add_drain_all();
	drain_all_pages(mz);
	i = zone_page_state(mz, NR_FREE_PAGES);
	CHECK(i + 256 >= before, "%lu pages free, %lu before", i, before);
	CHECK(area_in_use() < 256, "%lu pages of the area still in use", area_in_use());
out:
	pr_emerg("DONE %d\n", failures);
	kernel_power_off();
	return 0;
}
late_initcall(contig_test);
