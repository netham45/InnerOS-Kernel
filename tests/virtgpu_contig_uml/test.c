// SPDX-License-Identifier: GPL-2.0
/*
 * kernel/drivers/gpu/drm/virtio/virtgpu_contig.c in a running kernel (tests/virtgpu_contig_uml_host.py): the real page allocator, compaction and movable zone.
 * The zone (1 GiB) is fragmented the way a used guest's is: page cache with holes (shmem: it migrates), single pages that do not migrate (pinned), and 2 MiB
 * GPU blocks.
 */
#include <linux/delay.h>
#include <linux/file.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/ktime.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/pagemap.h>
#include <linux/prandom.h>
#include <linux/reboot.h>
#include <linux/shmem_fs.h>
#include <linux/vmalloc.h>

#include "virtgpu_contig.h"

#define SLOT		512UL			/* pages of 2 MiB */
#define SCREEN		(16 * SLOT)		/* a 3840x2160 buffer: 32 MiB */
#define CHAIN		3			/* the compositor's swapchain */

static int failures;
#define CHECK(c, fmt, ...) do { if (!(c)) { failures++; pr_emerg("FAIL %d: %s: " fmt "\n", __LINE__, #c, ##__VA_ARGS__); } } while (0)

static struct zone *mz;
static unsigned long first, nwin;		/* the zone's 32 MiB windows from its first whole 2 MiB slot */
static struct file *cache;
static unsigned long cache_pages;
static struct rnd_state rnd;

/* The search this replaced: from the zone's start, at most four positions, no memory of the last call.  Gives back what it finds. */
static bool first_four_positions(void)
{
	unsigned long w;

	for (w = 0; w < 4 && w < nwin; w++) {
		unsigned long pfn = first + w * SCREEN;

		if (!alloc_contig_range(pfn, pfn + SCREEN, MIGRATE_MOVABLE, GFP_HIGHUSER_MOVABLE | __GFP_NOWARN)) {
			free_contig_range(pfn, SCREEN);
			return true;
		}
	}
	return false;
}

static void cache_fill(unsigned long leave_free)
{
	while (zone_page_state(mz, NR_FREE_PAGES) > leave_free) {
		struct page *page = shmem_read_mapping_page(cache->f_mapping, cache_pages);

		if (IS_ERR(page))
			break;
		set_page_dirty(page);
		put_page(page);
		cache_pages++;
	}
}

static void cache_punch(unsigned long holes)
{
	while (holes--) {
		loff_t at = (loff_t)prandom_u32_state(&rnd) % cache_pages << PAGE_SHIFT;

		shmem_truncate_range(file_inode(cache), at, at + PAGE_SIZE - 1);
	}
}

/* Pages read again where holes were: new pages, wherever the allocator has room. */
static void cache_touch(unsigned long n)
{
	while (n--) {
		struct page *page = shmem_read_mapping_page(cache->f_mapping, prandom_u32_state(&rnd) % cache_pages);

		if (!IS_ERR(page)) {
			set_page_dirty(page);
			put_page(page);
		}
	}
}

static int refill_all(void)
{
	int ret, steps = 0;

	while ((ret = virtio_gpu_contig_refill()) && ret != -ENOSPC && steps++ < 1000)
		;
	return ret;
}

static bool whole(unsigned long pfn)
{
	return pfn && !(pfn % SLOT) && pfn >= mz->zone_start_pfn && pfn + SCREEN <= zone_end_pfn(mz);
}

static int __init contig_test(void)
{
	unsigned long win[6], chain[CHAIN] = { 0 }, next[CHAIN], pins[64], before, i, r, got = 0, asked = 0, npins = 0;
	struct page *gpu[24];
	u64 t, worst = 0;
	int ret;

	mz = &NODE_DATA(0)->node_zones[ZONE_MOVABLE];
	first = round_up(mz->zone_start_pfn, SLOT);
	nwin = (zone_end_pfn(mz) - first) / SCREEN;
	prandom_seed_state(&rnd, 1);
	pr_emerg("movable zone %lu MiB, %lu windows\n", zone_managed_pages(mz) >> 8, nwin);
	if (nwin < 24) {
		pr_emerg("FAIL: no usable movable zone\n");
		failures++;
		goto out;
	}
	lru_add_drain_all();
	before = zone_page_state(mz, NR_FREE_PAGES);
	cache = shmem_file_setup("contig-test", 1LL << 32, VM_NORESERVE);
	CHECK(!IS_ERR(cache), "shmem");

	/* 1. driver start: the pieces are set aside */
	CHECK(!virtio_gpu_contig_init(mz), "init");
	virtio_gpu_contig_keep(SCREEN);
	CHECK(refill_all() == 0, "start");
	CHECK(before - zone_page_state(mz, NR_FREE_PAGES) >= VGTT_SCREEN_PIECES * SCREEN, "pieces kept");

	/* 2. the lowest eight windows get a page that never moves, the rest of the zone GPU blocks and page cache with holes */
	for (i = 0; i < nwin && npins < 8; i++) {
		unsigned long pfn = first + i * SCREEN + 3 * SLOT + 7;

		if (!alloc_contig_range(pfn, pfn + 1, MIGRATE_MOVABLE, GFP_HIGHUSER_MOVABLE | __GFP_NOWARN))
			pins[npins++] = pfn;
	}
	CHECK(npins == 8, "%lu pins", npins);
	for (i = 0; i < ARRAY_SIZE(gpu); i++) {
		gpu[i] = alloc_pages(GFP_HIGHUSER_MOVABLE | __GFP_COMP | __GFP_NOWARN, 9);
		CHECK(gpu[i], "gpu block %lu", i);
		if (gpu[i])
			virtio_gpu_contig_mark(page_to_pfn(gpu[i]), SLOT, true);
	}
	cache_fill(8 << 8);
	cache_punch(cache_pages / 2);
	lru_add_drain_all();
	pr_emerg("fragmented: %lu MiB free, cache %lu MiB with holes\n", zone_page_state(mz, NR_FREE_PAGES) >> 8, cache_pages >> 8);
	CHECK(!first_four_positions(), "the layout must defeat a search of the first four positions");

	/* 3. program windows as large as the screen do not take the compositor's pieces */
	for (i = 0; i < ARRAY_SIZE(win); i++)
		win[i] = virtio_gpu_contig_get(SCREEN, false);
	t = ktime_get_ns();
	for (i = 0; i < CHAIN; i++) {
		chain[i] = virtio_gpu_contig_get(SCREEN, true);
		CHECK(whole(chain[i]), "swapchain buffer %lu after %zu windows", i, ARRAY_SIZE(win));
	}
	pr_emerg("three swapchain buffers from the kept pieces in %llu us\n", (ktime_get_ns() - t) / 1000);
	for (i = 0, r = 0; i < ARRAY_SIZE(win); i++) {
		r += whole(win[i]);
		if (win[i])
			virtio_gpu_contig_put(win[i], SCREEN);
	}
	pr_emerg("%lu of %zu windows in one piece\n", r, ARRAY_SIZE(win));

	/* 4. mode changes: a new swapchain before the old one is given back, page cache moving about, the worker's steps between two of them */
	for (r = 0; r < 100; r++) {
		for (i = 0; i < 8 && (ret = virtio_gpu_contig_refill()) && ret != -ENOSPC; i++)
			;
		cache_touch(2000);
		cache_punch(2000);
		t = ktime_get_ns();
		for (i = 0; i < CHAIN; i++) {
			next[i] = virtio_gpu_contig_get(SCREEN, true);
			asked++;
			got += whole(next[i]);
		}
		worst = max(worst, ktime_get_ns() - t);
		for (i = 0; i < CHAIN; i++) {
			if (chain[i])
				virtio_gpu_contig_put(chain[i], SCREEN);
			chain[i] = next[i];
		}
	}
	pr_emerg("mode changes: %lu of %lu buffers in one piece, slowest swapchain %llu us\n", got, asked, worst / 1000);
	CHECK(got == asked, "%lu of %lu", got, asked);

	/* 5. every window pinned but the kept pieces, and programs ask for screen-sized windows first: the reserve alone carries the mode changes */
	refill_all();
	{
		unsigned long *more = vmalloc(array_size(nwin, sizeof(*more))), nmore = 0;

		for (i = 0; i < nwin; i++) {
			unsigned long pfn = first + i * SCREEN + 9 * SLOT + 5;

			if (!alloc_contig_range(pfn, pfn + 1, MIGRATE_MOVABLE, GFP_HIGHUSER_MOVABLE | __GFP_NOWARN))
				more[nmore++] = pfn;
		}
		for (i = 0; i < ARRAY_SIZE(win); i++)
			win[i] = virtio_gpu_contig_get(SCREEN, false);
		for (got = asked = r = 0; r < 20; r++) {
			for (i = 0; i < CHAIN; i++, asked++)
				got += whole(next[i] = virtio_gpu_contig_get(SCREEN, true));
			for (i = 0; i < CHAIN; i++) {
				if (chain[i])
					virtio_gpu_contig_put(chain[i], SCREEN);
				chain[i] = next[i];
			}
			virtio_gpu_contig_refill();
		}
		pr_emerg("pinned zone (%lu more pins): %lu of %lu buffers in one piece\n", nmore, got, asked);
		CHECK(got == asked, "%lu of %lu", got, asked);
		for (i = 0; i < ARRAY_SIZE(win); i++)
			if (win[i])
				virtio_gpu_contig_put(win[i], SCREEN);
		for (i = 0; i < nmore; i++)
			free_contig_range(more[i], 1);
		vfree(more);
	}

	/* 6. another display size drops the old pieces; everything comes back at the end */
	virtio_gpu_contig_keep(5 * SLOT);
	CHECK(refill_all() == 0, "new size");
	r = virtio_gpu_contig_get(5 * SLOT, true);
	CHECK(r, "a piece of the new size");
	if (r)
		virtio_gpu_contig_put(r, 5 * SLOT);
	for (i = 0; i < CHAIN; i++)
		if (chain[i])
			virtio_gpu_contig_put(chain[i], SCREEN);
	for (i = 0; i < ARRAY_SIZE(gpu); i++)
		if (gpu[i]) {
			virtio_gpu_contig_mark(page_to_pfn(gpu[i]), SLOT, false);
			__free_pages(gpu[i], 9);
		}
	virtio_gpu_contig_fini();
	while (npins)
		free_contig_range(pins[--npins], 1);
	shmem_truncate_range(file_inode(cache), 0, -1);
	fput(cache);
	lru_add_drain_all();
	drain_all_pages(mz);
	i = zone_page_state(mz, NR_FREE_PAGES);
	CHECK(i + 256 >= before, "%lu pages free, %lu before", i, before);
out:
	pr_emerg("DONE %d\n", failures);
	kernel_power_off();
	return 0;
}
late_initcall(contig_test);
