/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_SWAP_DISK_H
#define _LINUX_SWAP_DISK_H

#include <linux/mm_types.h>
#include <linux/types.h>

struct block_device;
struct block_device_operations;
struct folio;
struct notifier_block;
struct page;

/*
 * InnerOS: slots of the swap disk for pages that zram moves out of memory (mm/swapfile.c).  The best swap device that is not memory gives them while it is less than three
 * quarters full: the rest is for pages that have no other place, as these too when memory has run out (@all).  A slot has one user and goes back with swap_free().
 */
int swap_disk_alloc(swp_entry_t slots[], int nr, bool all);
/* How many slots that are, all in all; 0: there is no swap disk. */
unsigned long swap_disk_slots(void);
/* Where a slot is.  The caller holds it. */
struct block_device *swap_disk_sector(swp_entry_t slot, sector_t *sector);

/* swapoff(): called with the type of a device from which swap_disk_alloc() takes no more slots.  The callee moves its pages elsewhere and frees their slots, or returns an error. */
int swap_disk_off_register(struct notifier_block *nb);
int swap_disk_off_unregister(struct notifier_block *nb);

/*
 * Reading them back.  A page in zram's memory is read alone and at once; one on the disk costs a disk read, with others that proved useful beside it (mm/swap_state.c).
 * swap_disk_neighbours(): 0 if the page of @entry is in memory (a hint, it may move meanwhile), else how many pages were written with it and are still there, itself
 * included; @offsets gets their places on the swap device, unless it is NULL.
 */
#define SWAP_DISK_CHUNK	16

/* What comes back with a page a program waits for: so many more host blocks, that are at most so many pages away.  With its own as many as the core reads at once. */
#define SWAP_BACK_BLOCKS	7
#define SWAP_BACK_SPAN		256

/*
 * swap_read_memory(): fills @folio, a locked one with a swap entry, if the entry's page is in zram's memory; false: it is not, or it is damaged, and is to be read as from a disk.
 * There is no bio: nothing is submitted, waited for or completed.
 * swap_expect_read(): the entry is looked up and read in a moment.  What that needs of it starts to come from memory now, all at once.
 */
#ifdef CONFIG_SWAP
int swap_disk_neighbours(swp_entry_t entry, pgoff_t offsets[SWAP_DISK_CHUNK]);
bool swap_read_memory(struct folio *folio);
void swap_expect_read(swp_entry_t entry);
#else
static inline int swap_disk_neighbours(swp_entry_t entry, pgoff_t offsets[SWAP_DISK_CHUNK])
{
	return 0;
}
#endif

/* zram answers for its devices, those with @fops; NULL: it is gone. */
struct swap_memory_ops {
	const struct block_device_operations *fops;
	int (*neighbours)(struct block_device *bdev, pgoff_t offset, pgoff_t *offsets);
	int (*read)(struct block_device *bdev, pgoff_t offset, struct page *page);
	void (*expect)(struct block_device *bdev, pgoff_t offset);
};
void swap_disk_set_memory(const struct swap_memory_ops *ops);

#endif /* _LINUX_SWAP_DISK_H */
