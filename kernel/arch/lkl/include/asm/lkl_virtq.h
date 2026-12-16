/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_VIRTQ_H
#define _ASM_LKL_VIRTQ_H

#include <linux/types.h>

/*
 * Lock-free-ish view of one virtqueue for /proc/lkl_virtq (mm/lkl_virtq.c).  Filled by lkl_virtq_snapshot() in drivers/virtio/virtio_ring.c, which owns the
 * private ring state.  Built with CONFIG_LKL_EXT_USER_STATS.  Values are read without the queue lock, so a torn sample is possible; a lost interrupt shows up as
 * used_idx != last_used (and stays so across reads).  Packed rings have no used index counter: used_idx is reported as -1.
 */
struct lkl_virtq_info {
	char dev[32];		/* virtio device name, e.g. virtio-mmio.3 */
	char name[16];		/* virtqueue name given by the driver */
	unsigned int index;
	unsigned int num;
	unsigned int num_free;
	unsigned int last_used;	/* last used index the driver consumed */
	unsigned int avail_idx;	/* driver's published avail index (split) / next avail (packed) */
	int used_idx;		/* device's published used index (split), -1 for packed */
	bool broken;
	bool packed;
};

int lkl_virtq_snapshot(struct lkl_virtq_info *out, int max);

#endif
