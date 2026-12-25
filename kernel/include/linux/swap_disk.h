/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_SWAP_DISK_H
#define _LINUX_SWAP_DISK_H

#include <linux/mm_types.h>
#include <linux/types.h>

struct block_device;
struct notifier_block;

/*
 * InnerOS: slots of the swap disk for pages that zram moves out of memory (mm/swapfile.c).  The best swap device that is not memory gives them while it is less than half
 * full (vm_swap_full()'s rule): the rest is for pages that have no other place.  A slot has one user and goes back with swap_free().
 */
int swap_disk_alloc(swp_entry_t slots[], int nr);
/* Where a slot is.  The caller holds it. */
struct block_device *swap_disk_sector(swp_entry_t slot, sector_t *sector);

/* swapoff(): called with the type of a device from which swap_disk_alloc() takes no more slots.  The callee moves its pages elsewhere and frees their slots, or returns an error. */
int swap_disk_off_register(struct notifier_block *nb);
int swap_disk_off_unregister(struct notifier_block *nb);

#endif /* _LINUX_SWAP_DISK_H */
