// SPDX-License-Identifier: GPL-2.0
/*
 * The game's side of tests/virtgpu_idle_uml_host.py: takes pages as GPU buffers do (they never move and are not swapped) as long as virtgpu_gtt_idle.c allows, and
 * lets the kernel's own memory grow.  Commands are written to /proc/gpu, the last one's numbers are read from it.
 *   fill          buffers of 4 MiB while vgtt_idle() has room for a game's
 *   take MIB      MIB of them, room made as the driver makes it (lkl_reclaim_pages)
 *   normal ROOM   buffers in the normal zone until ROOM MiB for the kernel are left there; -1: until vgtt_normal_spare() says no
 *   kernel MIB    the kernel takes MIB, a third of it in 16 KiB pieces as thread stacks are; stops when Linux would kill a program
 *   free          all of it goes back
 */
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/oom.h>
#include <linux/proc_fs.h>
#include <linux/sched/mm.h>
#include <linux/seq_file.h>
#include <linux/swap.h>
#include <linux/uaccess.h>
#include <asm/virtgpu_export.h>

#include "virtgpu_gtt_idle.h"

#define PAGES(mib)	((long)(mib) << (20 - PAGE_SHIFT))
#define STEP		PAGES(4)

static LIST_HEAD(gpu);
static LIST_HEAD(own);
static long ngpu, nown;
static bool oom;

static void give(struct list_head *list)
{
	struct page *page, *next;

	list_for_each_entry_safe(page, next, list, lru) {
		list_del(&page->lru);
		__free_pages(page, page_private(page));
	}
}

/* Linux is about to kill a program because the kernel's memory found no room: noted, and spared for the next try. */
static int on_oom(struct notifier_block *nb, unsigned long unused, void *parm)
{
	oom = true;
	*(unsigned long *)parm += nown + ngpu;
	give(&own);
	give(&gpu);
	nown = ngpu = 0;
	return NOTIFY_OK;
}
static struct notifier_block oom_nb = { .notifier_call = on_oom };

static void reclaim(void)
{
	unsigned int flags = memalloc_noreclaim_save();

	try_to_free_pages(node_zonelist(numa_node_id(), GFP_HIGHUSER_MOVABLE), 0, GFP_HIGHUSER_MOVABLE, NULL);
	memalloc_noreclaim_restore(flags);
}

static bool take(gfp_t gfp, struct list_head *list, unsigned int order)
{
	struct page *page = alloc_pages(gfp | __GFP_NOWARN, order);

	if (!page)
		return false;
	set_page_private(page, order);
	list_add(&page->lru, list);
	return true;
}

static struct zone *normal(void)
{
	return &NODE_DATA(numa_node_id())->node_zones[ZONE_NORMAL];
}

/* One page for a buffer: the movable zone's, then the normal zone's as far as the rule goes. */
static bool take_gpu(bool as_driver)
{
	int i;

	for (i = 0; i < 1000; i++) {
		struct page *page = alloc_page((GFP_HIGHUSER_MOVABLE & ~__GFP_DIRECT_RECLAIM) | __GFP_NOWARN);

		if (page && page_zone(page) == normal() && vgtt_normal_spare() <= 0) {
			__free_page(page);
			page = NULL;
		}
		if (page) {
			set_page_private(page, 0);
			list_add(&page->lru, &gpu);
			ngpu++;
			return true;
		}
		if (as_driver)
			lkl_reclaim_pages(STEP);
		else
			reclaim();
		cond_resched();
	}
	return false;
}

static long spare_with(long room)
{
	struct zone *z = normal();

	return vgtt_spare_pages(zone_page_state(z, NR_FREE_PAGES), zone_page_state(z, NR_ZONE_ACTIVE_FILE) + zone_page_state(z, NR_ZONE_INACTIVE_FILE),
				zone_page_state(z, NR_ZONE_ACTIVE_ANON) + zone_page_state(z, NR_ZONE_INACTIVE_ANON), max(get_nr_swap_pages(), 0L),
				low_wmark_pages(z), PAGES(room));
}

static ssize_t gpu_write(struct file *file, const char __user *buf, size_t len, loff_t *pos)
{
	char cmd[32] = { };
	long n, i;

	if (len >= sizeof(cmd) || copy_from_user(cmd, buf, len))
		return -EINVAL;
	if (!strncmp(cmd, "fill", 4)) {
		while (vgtt_idle(VGTT_GAME, false) >> PAGE_SHIFT >= STEP)
			for (i = 0; i < STEP; i++)
				if (!take_gpu(false))
					return -ENOMEM;
	} else if (sscanf(cmd, "take %ld", &n) == 1) {
		for (n = PAGES(n); n > 0; n--)
			if (!take_gpu(true))
				return -ENOMEM;
	} else if (sscanf(cmd, "normal %ld", &n) == 1) {
		while (n < 0 ? vgtt_normal_spare() > 0 : spare_with(n) > 0) {
			if (!take(GFP_HIGHUSER | __GFP_NORETRY, &gpu, 0)) {
				reclaim();
				cond_resched();
				if (signal_pending(current))
					return -EINTR;
				continue;
			}
			ngpu++;
		}
	} else if (sscanf(cmd, "kernel %ld", &n) == 1) {
		oom = false;
		register_oom_notifier(&oom_nb);
		for (n = PAGES(n), i = 0; n > 0 && !oom; i++) {
			unsigned int order = i % 9 ? 0 : 2;	/* 8 single pages, one piece of four */

			if (!take(GFP_KERNEL, &own, order))
				break;
			nown += 1 << order;
			n -= 1 << order;
		}
		unregister_oom_notifier(&oom_nb);
		if (n > 0)
			return -ENOMEM;
	} else if (!strncmp(cmd, "free", 4)) {
		give(&gpu);
		give(&own);
		ngpu = nown = 0;
	} else {
		return -EINVAL;
	}
	return len;
}

static int gpu_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%llu %llu %ld %ld %ld %ld %d %llu\n", vgtt_idle(VGTT_GAME, false) >> 20, vgtt_idle(VGTT_DESKTOP, false) >> 20, vgtt_normal_spare() * 2, ngpu >> 8, nown >> 8,
		   (long)totalreserve_pages >> 8, oom, vgtt_idle(VGTT_GAME, true) >> 20);
	return 0;
}

static int gpu_open(struct inode *inode, struct file *file)
{
	return single_open(file, gpu_show, NULL);
}

static const struct proc_ops ops = { .proc_open = gpu_open, .proc_read = seq_read, .proc_lseek = seq_lseek, .proc_release = single_release, .proc_write = gpu_write };

static int __init gpu_init(void)
{
	proc_create("gpu", 0600, NULL, &ops);
	vgtt_idle_start();
	return 0;
}
late_initcall(gpu_init);
