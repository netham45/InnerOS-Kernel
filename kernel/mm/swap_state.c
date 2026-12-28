// SPDX-License-Identifier: GPL-2.0
/*
 *  linux/mm/swap_state.c
 *
 *  Copyright (C) 1991, 1992, 1993, 1994  Linus Torvalds
 *  Swap reorganised 29.12.95, Stephen Tweedie
 *
 *  Rewritten to use page cache, (C) 1998 Stephen Tweedie
 */
#include <linux/mm.h>
#include <linux/gfp.h>
#include <linux/kernel_stat.h>
#include <linux/mempolicy.h>
#include <linux/swap.h>
#include <linux/swap_disk.h>
#include <linux/swapops.h>
#include <linux/init.h>
#include <linux/pagemap.h>
#include <linux/pagevec.h>
#include <linux/backing-dev.h>
#include <linux/blkdev.h>
#include <linux/migrate.h>
#include <linux/vmalloc.h>
#include <linux/swap_slots.h>
#include <linux/huge_mm.h>
#include <linux/shmem_fs.h>
#include "internal.h"
#include "swap.h"

/*
 * swapper_space is a fiction, retained to simplify the path through
 * vmscan's shrink_folio_list.
 */
static const struct address_space_operations swap_aops = {
	.writepage	= swap_writepage,
	.dirty_folio	= noop_dirty_folio,
#ifdef CONFIG_MIGRATION
	.migrate_folio	= migrate_folio,
#endif
};

struct address_space *swapper_spaces[MAX_SWAPFILES] __read_mostly;
static unsigned int nr_swapper_spaces[MAX_SWAPFILES] __read_mostly;

/*
 * InnerOS: how much is read along from the disk is learned for each mapping, and for shared memory as a whole.  The window is as many pages as were used of the last ones:
 * it doubles while three quarters are, and shrinks to what was useful when less than half are, down to the one page asked for.  From there it starts again where a program
 * goes through its memory in order.  One long holds all of it (0: nothing learned yet): the window's order + 1 in bits 0-7, pages used in bits 8-31, pages read from bit 32.
 */
#define SWAP_RA_USED		(1L << 8)
#define SWAP_RA_READ		(1L << 32)
#define SWAP_RA_ORDER_START	2
#define SWAP_RA_ORDER_MAX	(ilog2(SWAP_DISK_CHUNK * (1 + SWAP_BACK_BLOCKS)))

static atomic_long_t shmem_readahead_info;

static unsigned int swap_ra_order(atomic_long_t *info, bool in_order, unsigned int max)
{
	const unsigned long v = atomic_long_read(info);
	const unsigned int old = v ? (v & 0xff) - 1 : SWAP_RA_ORDER_START;
	const unsigned int read = v >> 32;
	const unsigned int used = min((unsigned int)v >> 8, read);
	unsigned int order = old;

	if (!old)
		order = in_order;
	else if (read >= 2 * ((1U << old) - 1))	/* two windows: the last one may still be in use */
		order = used >= read - read / 4 ? old + 1 : used * 2 < read ? ilog2(1 + ((1U << old) - 1) * used / read) : old;
	else if (v)
		return min(old, max);
	order = min(order, max);
	if (!v || order != old || read)
		atomic_long_set(info, order + 1);
	return order;
}

/*
 * InnerOS: what was read along and when, the oldest first.  Reclaim drops what nobody used within a second, a hundred times as long as the read took, before it takes anything
 * that was in use.  With more than fit here the oldest age on the lists like all others.
 */
#define SWAP_RA_KEPT	8192

static struct {
	swp_entry_t entry;
	unsigned long when;	/* jiffies */
} swap_ra_kept[SWAP_RA_KEPT];
static unsigned int swap_ra_first, swap_ra_next;	/* they only count up */
static DEFINE_SPINLOCK(swap_ra_lock);

static atomic_t swapin_readahead_hits = ATOMIC_INIT(4);

void show_swap_cache_info(void)
{
	printk("%lu pages in swap cache\n", total_swapcache_pages());
	printk("Free swap  = %ldkB\n", K(get_nr_swap_pages()));
	printk("Total swap = %lukB\n", K(total_swap_pages));
}

void *get_shadow_from_swap_cache(swp_entry_t entry)
{
	struct address_space *address_space = swap_address_space(entry);
	pgoff_t idx = swap_cache_index(entry);
	void *shadow;

	shadow = xa_load(&address_space->i_pages, idx);
	if (xa_is_value(shadow))
		return shadow;
	return NULL;
}

/*
 * add_to_swap_cache resembles filemap_add_folio on swapper_space,
 * but sets SwapCache flag and private instead of mapping and index.
 */
int add_to_swap_cache(struct folio *folio, swp_entry_t entry,
			gfp_t gfp, void **shadowp)
{
	struct address_space *address_space = swap_address_space(entry);
	pgoff_t idx = swap_cache_index(entry);
	XA_STATE_ORDER(xas, &address_space->i_pages, idx, folio_order(folio));
	unsigned long i, nr = folio_nr_pages(folio);
	void *old;

	xas_set_update(&xas, workingset_update_node);

	VM_BUG_ON_FOLIO(!folio_test_locked(folio), folio);
	VM_BUG_ON_FOLIO(folio_test_swapcache(folio), folio);
	VM_BUG_ON_FOLIO(!folio_test_swapbacked(folio), folio);

	folio_ref_add(folio, nr);
	folio_set_swapcache(folio);
	folio->swap = entry;

	do {
		xas_lock_irq(&xas);
		xas_create_range(&xas);
		if (xas_error(&xas))
			goto unlock;
		for (i = 0; i < nr; i++) {
			VM_BUG_ON_FOLIO(xas.xa_index != idx + i, folio);
			if (shadowp) {
				old = xas_load(&xas);
				if (xa_is_value(old))
					*shadowp = old;
			}
			xas_store(&xas, folio);
			xas_next(&xas);
		}
		address_space->nrpages += nr;
		__node_stat_mod_folio(folio, NR_FILE_PAGES, nr);
		__lruvec_stat_mod_folio(folio, NR_SWAPCACHE, nr);
unlock:
		xas_unlock_irq(&xas);
	} while (xas_nomem(&xas, gfp));

	if (!xas_error(&xas))
		return 0;

	folio_clear_swapcache(folio);
	folio_ref_sub(folio, nr);
	return xas_error(&xas);
}

/*
 * This must be called only on folios that have
 * been verified to be in the swap cache.
 */
void __delete_from_swap_cache(struct folio *folio,
			swp_entry_t entry, void *shadow)
{
	struct address_space *address_space = swap_address_space(entry);
	int i;
	long nr = folio_nr_pages(folio);
	pgoff_t idx = swap_cache_index(entry);
	XA_STATE(xas, &address_space->i_pages, idx);

	xas_set_update(&xas, workingset_update_node);

	VM_BUG_ON_FOLIO(!folio_test_locked(folio), folio);
	VM_BUG_ON_FOLIO(!folio_test_swapcache(folio), folio);
	VM_BUG_ON_FOLIO(folio_test_writeback(folio), folio);

	for (i = 0; i < nr; i++) {
		void *entry = xas_store(&xas, shadow);
		VM_BUG_ON_PAGE(entry != folio, entry);
		xas_next(&xas);
	}
	folio->swap.val = 0;
	folio_clear_swapcache(folio);
	address_space->nrpages -= nr;
	__node_stat_mod_folio(folio, NR_FILE_PAGES, -nr);
	__lruvec_stat_mod_folio(folio, NR_SWAPCACHE, -nr);
}

/**
 * add_to_swap - allocate swap space for a folio
 * @folio: folio we want to move to swap
 *
 * Allocate swap space for the folio and add the folio to the
 * swap cache.
 *
 * Context: Caller needs to hold the folio lock.
 * Return: Whether the folio was added to the swap cache.
 */
bool add_to_swap(struct folio *folio)
{
	swp_entry_t entry;
	int err;

	VM_BUG_ON_FOLIO(!folio_test_locked(folio), folio);
	VM_BUG_ON_FOLIO(!folio_test_uptodate(folio), folio);

	entry = folio_alloc_swap(folio);
	if (!entry.val)
		return false;

	/*
	 * XArray node allocations from PF_MEMALLOC contexts could
	 * completely exhaust the page allocator. __GFP_NOMEMALLOC
	 * stops emergency reserves from being allocated.
	 *
	 * TODO: this could cause a theoretical memory reclaim
	 * deadlock in the swap out path.
	 */
	/*
	 * Add it to the swap cache.
	 */
	err = add_to_swap_cache(folio, entry,
			__GFP_HIGH|__GFP_NOMEMALLOC|__GFP_NOWARN, NULL);
	if (err)
		/*
		 * add_to_swap_cache() doesn't return -EEXIST, so we can safely
		 * clear SWAP_HAS_CACHE flag.
		 */
		goto fail;
	/*
	 * Normally the folio will be dirtied in unmap because its
	 * pte should be dirty. A special case is MADV_FREE page. The
	 * page's pte could have dirty bit cleared but the folio's
	 * SwapBacked flag is still set because clearing the dirty bit
	 * and SwapBacked flag has no lock protected. For such folio,
	 * unmap will not set dirty bit for it, so folio reclaim will
	 * not write the folio out. This can cause data corruption when
	 * the folio is swapped in later. Always setting the dirty flag
	 * for the folio solves the problem.
	 */
	folio_mark_dirty(folio);

	return true;

fail:
	put_swap_folio(folio, entry);
	return false;
}

/*
 * This must be called only on folios that have
 * been verified to be in the swap cache and locked.
 * It will never put the folio into the free list,
 * the caller has a reference on the folio.
 */
void delete_from_swap_cache(struct folio *folio)
{
	swp_entry_t entry = folio->swap;
	struct address_space *address_space = swap_address_space(entry);

	xa_lock_irq(&address_space->i_pages);
	__delete_from_swap_cache(folio, entry, NULL);
	xa_unlock_irq(&address_space->i_pages);

	put_swap_folio(folio, entry);
	folio_ref_sub(folio, folio_nr_pages(folio));
}

void clear_shadow_from_swap_cache(int type, unsigned long begin,
				unsigned long end)
{
	unsigned long curr = begin;
	void *old;

	for (;;) {
		swp_entry_t entry = swp_entry(type, curr);
		unsigned long index = curr & SWAP_ADDRESS_SPACE_MASK;
		struct address_space *address_space = swap_address_space(entry);
		XA_STATE(xas, &address_space->i_pages, index);

		xas_set_update(&xas, workingset_update_node);

		xa_lock_irq(&address_space->i_pages);
		xas_for_each(&xas, old, min(index + (end - curr), SWAP_ADDRESS_SPACE_PAGES)) {
			if (!xa_is_value(old))
				continue;
			xas_store(&xas, NULL);
		}
		xa_unlock_irq(&address_space->i_pages);

		/* search the next swapcache until we meet end */
		curr >>= SWAP_ADDRESS_SPACE_SHIFT;
		curr++;
		curr <<= SWAP_ADDRESS_SPACE_SHIFT;
		if (curr > end)
			break;
	}
}

/*
 * If we are the only user, then try to free up the swap cache.
 *
 * Its ok to check the swapcache flag without the folio lock
 * here because we are going to recheck again inside
 * folio_free_swap() _with_ the lock.
 * 					- Marcelo
 */
void free_swap_cache(struct folio *folio)
{
	if (folio_test_swapcache(folio) && !folio_mapped(folio) &&
	    folio_trylock(folio)) {
		folio_free_swap(folio);
		folio_unlock(folio);
	}
}

/*
 * Perform a free_page(), also freeing any swap cache associated with
 * this page if it is the last user of the page.
 */
void free_page_and_swap_cache(struct page *page)
{
	struct folio *folio = page_folio(page);

	free_swap_cache(folio);
	if (!is_huge_zero_folio(folio))
		folio_put(folio);
}

/*
 * Passed an array of pages, drop them all from swapcache and then release
 * them.  They are removed from the LRU and freed if this is their last use.
 */
void free_pages_and_swap_cache(struct encoded_page **pages, int nr)
{
	struct folio_batch folios;
	unsigned int refs[PAGEVEC_SIZE];

	lru_add_drain();
	folio_batch_init(&folios);
	for (int i = 0; i < nr; i++) {
		struct folio *folio = page_folio(encoded_page_ptr(pages[i]));

		free_swap_cache(folio);
		refs[folios.nr] = 1;
		if (unlikely(encoded_page_flags(pages[i]) &
			     ENCODED_PAGE_BIT_NR_PAGES_NEXT))
			refs[folios.nr] = encoded_nr_pages(pages[++i]);

		if (folio_batch_add(&folios, folio) == 0)
			folios_put_refs(&folios, refs);
	}
	if (folios.nr)
		folios_put_refs(&folios, refs);
}

/*
 * Lookup a swap entry in the swap cache. A found folio will be returned
 * unlocked and with its refcount incremented - we rely on the kernel
 * lock getting page table operations atomic even if we drop the folio
 * lock before returning.
 *
 * Caller must lock the swap device or hold a reference to keep it valid.
 */
struct folio *swap_cache_get_folio(swp_entry_t entry,
		struct vm_area_struct *vma, unsigned long addr)
{
	struct folio *folio;

	folio = filemap_get_folio(swap_address_space(entry), swap_cache_index(entry));
	if (!IS_ERR(folio)) {
		/*
		 * At the moment, we don't support PG_readahead for anon THP
		 * so let's bail out rather than confusing the readahead stat.
		 */
		if (unlikely(folio_test_large(folio)))
			return folio;

		if (folio_test_clear_readahead(folio)) {
			atomic_long_t *info = vma ? &vma->swap_readahead_info : &shmem_readahead_info;

			count_vm_event(SWAP_RA_HIT);
			atomic_inc(&swapin_readahead_hits);
			if (atomic_long_read(info))
				atomic_long_add(SWAP_RA_USED, info);
		}
	} else {
		folio = NULL;
	}

	return folio;
}

/**
 * filemap_get_incore_folio - Find and get a folio from the page or swap caches.
 * @mapping: The address_space to search.
 * @index: The page cache index.
 *
 * This differs from filemap_get_folio() in that it will also look for the
 * folio in the swap cache.
 *
 * Return: The found folio or %NULL.
 */
struct folio *filemap_get_incore_folio(struct address_space *mapping,
		pgoff_t index)
{
	swp_entry_t swp;
	struct swap_info_struct *si;
	struct folio *folio = filemap_get_entry(mapping, index);

	if (!folio)
		return ERR_PTR(-ENOENT);
	if (!xa_is_value(folio))
		return folio;
	if (!shmem_mapping(mapping))
		return ERR_PTR(-ENOENT);

	swp = radix_to_swp_entry(folio);
	/* There might be swapin error entries in shmem mapping. */
	if (non_swap_entry(swp))
		return ERR_PTR(-ENOENT);
	/* Prevent swapoff from happening to us */
	si = get_swap_device(swp);
	if (!si)
		return ERR_PTR(-ENOENT);
	index = swap_cache_index(swp);
	folio = filemap_get_folio(swap_address_space(swp), index);
	put_swap_device(si);
	return folio;
}

struct folio *__read_swap_cache_async(swp_entry_t entry, gfp_t gfp_mask,
		struct mempolicy *mpol, pgoff_t ilx, bool *new_page_allocated,
		bool skip_if_exists)
{
	struct swap_info_struct *si;
	struct folio *folio;
	struct folio *new_folio = NULL;
	struct folio *result = NULL;
	void *shadow = NULL;

	*new_page_allocated = false;
	si = get_swap_device(entry);
	if (!si)
		return NULL;

	for (;;) {
		int err;
		/*
		 * First check the swap cache.  Since this is normally
		 * called after swap_cache_get_folio() failed, re-calling
		 * that would confuse statistics.
		 */
		folio = filemap_get_folio(swap_address_space(entry),
					  swap_cache_index(entry));
		if (!IS_ERR(folio))
			goto got_folio;

		/*
		 * Just skip read ahead for unused swap slot.
		 * During swap_off when swap_slot_cache is disabled,
		 * we have to handle the race between putting
		 * swap entry in swap cache and marking swap slot
		 * as SWAP_HAS_CACHE.  That's done in later part of code or
		 * else swap_off will be aborted if we return NULL.
		 */
		if (!swap_swapcount(si, entry) && swap_slot_cache_enabled)
			goto put_and_return;

		/*
		 * Get a new folio to read into from swap.  Allocate it now if
		 * new_folio not exist, before marking swap_map SWAP_HAS_CACHE,
		 * when -EEXIST will cause any racers to loop around until we
		 * add it to cache.
		 */
		if (!new_folio) {
			new_folio = folio_alloc_mpol(gfp_mask, 0, mpol, ilx, numa_node_id());
			if (!new_folio)
				goto put_and_return;
		}

		/*
		 * Swap entry may have been freed since our caller observed it.
		 */
		err = swapcache_prepare(entry, 1);
		if (!err)
			break;
		else if (err != -EEXIST)
			goto put_and_return;

		/*
		 * Protect against a recursive call to __read_swap_cache_async()
		 * on the same entry waiting forever here because SWAP_HAS_CACHE
		 * is set but the folio is not the swap cache yet. This can
		 * happen today if mem_cgroup_swapin_charge_folio() below
		 * triggers reclaim through zswap, which may call
		 * __read_swap_cache_async() in the writeback path.
		 */
		if (skip_if_exists)
			goto put_and_return;

		/*
		 * We might race against __delete_from_swap_cache(), and
		 * stumble across a swap_map entry whose SWAP_HAS_CACHE
		 * has not yet been cleared.  Or race against another
		 * __read_swap_cache_async(), which has set SWAP_HAS_CACHE
		 * in swap_map, but not yet added its folio to swap cache.
		 */
		schedule_timeout_uninterruptible(1);
	}

	/*
	 * The swap entry is ours to swap in. Prepare the new folio.
	 */
	__folio_set_locked(new_folio);
	__folio_set_swapbacked(new_folio);

	if (mem_cgroup_swapin_charge_folio(new_folio, NULL, gfp_mask, entry))
		goto fail_unlock;

	/* May fail (-ENOMEM) if XArray node allocation failed. */
	if (add_to_swap_cache(new_folio, entry, gfp_mask & GFP_RECLAIM_MASK, &shadow))
		goto fail_unlock;

	mem_cgroup_swapin_uncharge_swap(entry, 1);

	/* InnerOS: not with skip_if_exists: nobody asked for that page yet, it is not in use */
	if (shadow && !skip_if_exists)
		workingset_refault(new_folio, shadow);

	/* Caller will initiate read into locked new_folio */
	folio_add_lru(new_folio);
	*new_page_allocated = true;
	folio = new_folio;
got_folio:
	result = folio;
	goto put_and_return;

fail_unlock:
	put_swap_folio(new_folio, entry);
	folio_unlock(new_folio);
put_and_return:
	put_swap_device(si);
	if (!(*new_page_allocated) && new_folio)
		folio_put(new_folio);
	return result;
}

/*
 * Locate a page of swap in physical memory, reserving swap cache space
 * and reading the disk if it is not already cached.
 * A failure return means that either the page allocation failed or that
 * the swap entry is no longer in use.
 *
 * get/put_swap_device() aren't needed to call this function, because
 * __read_swap_cache_async() call them and swap_read_folio() holds the
 * swap cache folio lock.
 */
struct folio *read_swap_cache_async(swp_entry_t entry, gfp_t gfp_mask,
		struct vm_area_struct *vma, unsigned long addr,
		struct swap_iocb **plug)
{
	bool page_allocated;
	struct mempolicy *mpol;
	pgoff_t ilx;
	struct folio *folio;

	mpol = get_vma_policy(vma, addr, 0, &ilx);
	folio = __read_swap_cache_async(entry, gfp_mask, mpol, ilx,
					&page_allocated, false);
	mpol_cond_put(mpol);

	if (page_allocated)
		swap_read_folio(folio, plug);
	return folio;
}

static unsigned int __swapin_nr_pages(unsigned long prev_offset,
				      unsigned long offset,
				      int hits,
				      int max_pages,
				      int prev_win)
{
	unsigned int pages, last_ra;

	/*
	 * This heuristic has been found to work well on both sequential and
	 * random loads, swapping to hard disk or to SSD: please don't ask
	 * what the "+ 2" means, it just happens to work well, that's all.
	 */
	pages = hits + 2;
	if (pages == 2) {
		/*
		 * We can have no readahead hits to judge by: but must not get
		 * stuck here forever, so check for an adjacent offset instead
		 * (and don't even bother to check whether swap type is same).
		 */
		if (offset != prev_offset + 1 && offset != prev_offset - 1)
			pages = 1;
	} else {
		unsigned int roundup = 4;
		while (roundup < pages)
			roundup <<= 1;
		pages = roundup;
	}

	if (pages > max_pages)
		pages = max_pages;

	/* Don't shrink readahead too fast */
	last_ra = prev_win / 2;
	if (pages < last_ra)
		pages = last_ra;

	return pages;
}

static unsigned long swapin_nr_pages(unsigned long offset)
{
	static unsigned long prev_offset;
	unsigned int hits, pages, max_pages;
	static atomic_t last_readahead_pages;

	max_pages = 1 << READ_ONCE(page_cluster);
	if (max_pages <= 1)
		return 1;

	hits = atomic_xchg(&swapin_readahead_hits, 0);
	pages = __swapin_nr_pages(READ_ONCE(prev_offset), offset, hits,
				  max_pages,
				  atomic_read(&last_readahead_pages));
	if (!hits)
		WRITE_ONCE(prev_offset, offset);
	atomic_set(&last_readahead_pages, pages);

	return pages;
}

/* InnerOS: is this page read from a disk?  Not one of zeros (si->zeromap), nor one in zram's memory.  The caller holds the device. */
static bool swap_on_disk(struct swap_info_struct *si, swp_entry_t entry)
{
	if (test_bit(swp_offset(entry), si->zeromap))
		return false;
	return !(data_race(si->flags) & SWP_SYNCHRONOUS_IO) || swap_disk_neighbours(entry, NULL);
}

/* InnerOS: reads a page nobody has asked for yet.  The program that waits for another one does not reclaim for it.  Returns whether there was something to read. */
static bool swap_read_along(swp_entry_t entry, gfp_t gfp, struct mempolicy *mpol, pgoff_t ilx)
{
	struct folio *folio;
	bool new;

	folio = __read_swap_cache_async(entry, (gfp & ~__GFP_DIRECT_RECLAIM) | __GFP_NOWARN, mpol, ilx, &new, true);
	if (!folio)
		return false;
	if (new) {
		folio_set_readahead(folio);
		count_vm_event(SWAP_RA);
		swap_read_folio(folio, NULL);

		spin_lock(&swap_ra_lock);
		swap_ra_kept[swap_ra_next % SWAP_RA_KEPT].entry = entry;
		swap_ra_kept[swap_ra_next % SWAP_RA_KEPT].when = jiffies;
		swap_ra_next++;
		if (swap_ra_next - swap_ra_first > SWAP_RA_KEPT)
			swap_ra_first++;
		spin_unlock(&swap_ra_lock);
	}
	folio_put(folio);
	return new;
}

/* Drops the page of this slot if it was read along and nobody has used it. */
static bool swap_drop_unused(swp_entry_t entry)
{
	struct swap_info_struct *si = get_swap_device(entry);
	bool dropped = false;
	struct folio *folio;

	if (!si)
		return false;
	folio = filemap_get_folio(swap_address_space(entry), swap_cache_index(entry));
	if (IS_ERR(folio))
		goto out;
	/* The flag means something else while a page is written. */
	if (folio_test_readahead(folio) && !folio_test_writeback(folio) && folio_trylock(folio)) {
		if (folio_test_swapcache(folio) && folio_test_readahead(folio) && folio_test_uptodate(folio) &&
		    !folio_test_writeback(folio) && !folio_test_dirty(folio) && !folio_mapped(folio))
			dropped = remove_mapping(folio_mapping(folio), folio);
		folio_unlock(folio);
	}
	folio_put(folio);
out:
	put_swap_device(si);
	return dropped;
}

/* Reclaim: drops up to @nr pages that were read along and not used.  Returns how many. */
unsigned long swap_drop_readahead(unsigned long nr)
{
	unsigned long dropped = 0;

	while (dropped < nr && READ_ONCE(swap_ra_first) != READ_ONCE(swap_ra_next)) {
		swp_entry_t entry = { };

		spin_lock(&swap_ra_lock);
		if (swap_ra_first != swap_ra_next && time_after(jiffies, swap_ra_kept[swap_ra_first % SWAP_RA_KEPT].when + HZ))
			entry = swap_ra_kept[swap_ra_first++ % SWAP_RA_KEPT].entry;
		spin_unlock(&swap_ra_lock);
		if (!entry.val)
			break;
		dropped += swap_drop_unused(entry);
		cond_resched();
	}
	return dropped;
}

/* InnerOS: a page of shared memory on a disk, and as many beside it as proved useful of the 64 KiB block it was written in */
static struct folio *swap_block_readahead(struct swap_info_struct *si, swp_entry_t entry, gfp_t gfp_mask,
					  struct mempolicy *mpol, pgoff_t ilx)
{
	static unsigned long last;
	const unsigned long target = swp_offset(entry), before = READ_ONCE(last);
	const unsigned int win = 1U << swap_ra_order(&shmem_readahead_info, target == before + 1 || target == before - 1, ilog2(SWAP_DISK_CHUNK));
	pgoff_t block[SWAP_DISK_CHUNK];
	int nr = swap_disk_neighbours(entry, block), at, i;
	unsigned int along = 0;
	struct folio *folio;
	struct blk_plug plug;
	bool new;

	WRITE_ONCE(last, target);
	if (!nr) {
		for (; nr < SWAP_DISK_CHUNK; nr++)
			block[nr] = round_down(target, SWAP_DISK_CHUNK) + nr;
	}
	for (at = 0; at < nr - 1 && block[at] != target; at++)
		;
	at = round_down(at, win);

	blk_start_plug(&plug);
	folio = __read_swap_cache_async(entry, gfp_mask, mpol, ilx, &new, false);
	if (new)
		swap_read_folio(folio, NULL);
	for (i = at; i < min(nr, at + (int)win); i++) {
		const swp_entry_t other = swp_entry(swp_type(entry), block[i]);

		if (block[i] && block[i] != target && block[i] < si->max && swap_on_disk(si, other))	/* 0 is the swap header */
			along += swap_read_along(other, gfp_mask, mpol, ilx);
	}
	blk_finish_plug(&plug);
	if (along) {
		atomic_long_add(along * SWAP_RA_READ, &shmem_readahead_info);
		lru_add_drain();
	}
	return folio;
}

/**
 * swap_cluster_readahead - swap in pages in hope we need them soon
 * @entry: swap entry of this memory
 * @gfp_mask: memory allocation flags
 * @mpol: NUMA memory allocation policy to be applied
 * @ilx: NUMA interleave index, for use only when MPOL_INTERLEAVE
 *
 * Returns the struct folio for entry and addr, after queueing swapin.
 *
 * Primitive swap readahead code. We simply read an aligned block of
 * (1 << page_cluster) entries in the swap area. This method is chosen
 * because it doesn't cost us any seek time.  We also make sure to queue
 * the 'original' request together with the readahead ones...
 *
 * Note: it is intentional that the same NUMA policy and interleave index
 * are used for every page of the readahead: neighbouring pages on swap
 * are fairly likely to have been swapped out from the same node.
 */
struct folio *swap_cluster_readahead(swp_entry_t entry, gfp_t gfp_mask,
				    struct mempolicy *mpol, pgoff_t ilx)
{
	struct folio *folio;
	unsigned long entry_offset = swp_offset(entry);
	unsigned long offset = entry_offset;
	unsigned long start_offset, end_offset;
	unsigned long mask;
	struct swap_info_struct *si = swp_swap_info(entry);
	struct blk_plug plug;
	bool page_allocated;

	/* InnerOS: a zero page is filled without a read (si->zeromap); its neighbours would be the only I/O. */
	if (test_bit(offset, si->zeromap))
		goto skip;

	if (swap_on_disk(si, entry))
		return swap_block_readahead(si, entry, gfp_mask, mpol, ilx);

	/* InnerOS: a device in memory keeps the stock window, of the stock 8 pages at most. */
	mask = (swapin_nr_pages(offset) - 1) & 7;
	if (!mask)
		goto skip;

	/* Read a page_cluster sized and aligned cluster around offset. */
	start_offset = offset & ~mask;
	end_offset = offset | mask;
	if (!start_offset)	/* First page is swap header. */
		start_offset++;
	if (end_offset >= si->max)
		end_offset = si->max - 1;

	blk_start_plug(&plug);
	for (offset = start_offset; offset <= end_offset ; offset++) {
		/* Ok, do the async read-ahead now */
		if (offset != entry_offset) {
			swap_read_along(swp_entry(swp_type(entry), offset), gfp_mask, mpol, ilx);
			continue;
		}
		folio = __read_swap_cache_async(entry, gfp_mask, mpol, ilx, &page_allocated, false);
		if (!folio)
			continue;
		if (page_allocated)
			swap_read_folio(folio, NULL);
		folio_put(folio);
	}
	blk_finish_plug(&plug);
	lru_add_drain();	/* Push any new pages onto the LRU now */
skip:
	/* The page was likely read above, so no need for plugging here */
	folio = __read_swap_cache_async(entry, gfp_mask, mpol, ilx,
					&page_allocated, false);
	if (unlikely(page_allocated))
		swap_read_folio(folio, NULL);
	return folio;
}

int init_swap_address_space(unsigned int type, unsigned long nr_pages)
{
	struct address_space *spaces, *space;
	unsigned int i, nr;

	nr = DIV_ROUND_UP(nr_pages, SWAP_ADDRESS_SPACE_PAGES);
	spaces = kvcalloc(nr, sizeof(struct address_space), GFP_KERNEL);
	if (!spaces)
		return -ENOMEM;
	for (i = 0; i < nr; i++) {
		space = spaces + i;
		xa_init_flags(&space->i_pages, XA_FLAGS_LOCK_IRQ);
		atomic_set(&space->i_mmap_writable, 0);
		space->a_ops = &swap_aops;
		/* swap cache doesn't use writeback related tags */
		mapping_set_no_writeback_tags(space);
	}
	nr_swapper_spaces[type] = nr;
	swapper_spaces[type] = spaces;

	return 0;
}

void exit_swap_address_space(unsigned int type)
{
	int i;
	struct address_space *spaces = swapper_spaces[type];

	for (i = 0; i < nr_swapper_spaces[type]; i++)
		VM_WARN_ON_ONCE(!mapping_empty(&spaces[i]));
	kvfree(spaces);
	nr_swapper_spaces[type] = 0;
	swapper_spaces[type] = NULL;
}

/* InnerOS: the page table entry of the page @d pages from the one of the fault; none outside the mapping and its page table */
static pte_t swap_ra_pte(struct vm_fault *vmf, long d)
{
	const unsigned long addr = (vmf->address & PAGE_MASK) + d * PAGE_SIZE;
	pte_t *ptep, pte;

	if (addr < max(vmf->vma->vm_start, vmf->address & PMD_MASK) || addr >= vmf->vma->vm_end ||
	    (addr & PMD_MASK) != (vmf->address & PMD_MASK))
		return __pte(0);
	ptep = pte_offset_map(vmf->pmd, addr);
	if (!ptep)
		return __pte(0);
	pte = ptep_get_lockless(ptep);
	pte_unmap(ptep);
	return pte;
}

/*
 * InnerOS: a program's page on a disk, and those its program is likely to need next: a window of addresses, as large as proved useful in this mapping (swap_ra_order()).
 * It lies in the direction the program goes, seen by the two pages beside this one that are in memory already, else around it.  The disk serves several reads in the time
 * of one.  What is beyond a host block comes after everything a program waits for, and only while there is free memory for it.
 */
static struct folio *swap_vma_readahead(struct vm_fault *vmf, swp_entry_t target, gfp_t gfp_mask, struct mempolicy *mpol, pgoff_t ilx)
{
	const bool up = pte_present(swap_ra_pte(vmf, -1)) && pte_present(swap_ra_pte(vmf, -2));
	const bool down = pte_present(swap_ra_pte(vmf, 1)) && pte_present(swap_ra_pte(vmf, 2));
	atomic_long_t *info = &vmf->vma->swap_readahead_info;
	const long win = 1L << swap_ra_order(info, up != down, SWAP_RA_ORDER_MAX);
	struct swap_info_struct *si = swp_swap_info(target);
	unsigned int along = 0;
	struct folio *folio;
	struct blk_plug plug;
	bool new;
	long i;

	blk_start_plug(&plug);
	folio = __read_swap_cache_async(target, gfp_mask, mpol, ilx, &new, false);
	if (new)
		swap_read_folio(folio, NULL);
	for (i = 1; i < win; i++) {
		const long d = up == down ? (i % 2 ? (i + 1) / 2 : -i / 2) : up ? i : -i;
		swp_entry_t entry;
		pte_t pte;

		if (i >= SWAP_DISK_CHUNK) {
			if (!user_pages_above(WMARK_LOW))
				break;
			if (i == SWAP_DISK_CHUNK) {
				blk_flush_plug(&plug, false);
				current->reads_surroundings = 1;
			}
		}
		pte = swap_ra_pte(vmf, d);
		if (!is_swap_pte(pte))
			continue;
		entry = pte_to_swp_entry(pte);
		if (non_swap_entry(entry) || swp_type(entry) != swp_type(target) || !swap_on_disk(si, entry))
			continue;
		along += swap_read_along(entry, gfp_mask, mpol, ilx);
	}
	blk_finish_plug(&plug);
	current->reads_surroundings = 0;
	if (along) {
		atomic_long_add(along * SWAP_RA_READ, info);
		lru_add_drain();
	}
	return folio;
}

/**
 * swapin_readahead - swap in pages in hope we need them soon
 * @entry: swap entry of this memory
 * @gfp_mask: memory allocation flags
 * @vmf: fault information
 *
 * Returns the struct folio for entry and addr, after queueing swapin.
 *
 * InnerOS: what is on a disk is read ahead by address, zram's memory by
 * the stock clusters.
 */
struct folio *swapin_readahead(swp_entry_t entry, gfp_t gfp_mask,
				struct vm_fault *vmf)
{
	struct mempolicy *mpol;
	pgoff_t ilx;
	struct folio *folio;

	mpol = get_vma_policy(vmf->vma, vmf->address, 0, &ilx);
	folio = swap_on_disk(swp_swap_info(entry), entry) ?
		swap_vma_readahead(vmf, entry, gfp_mask, mpol, ilx) :
		swap_cluster_readahead(entry, gfp_mask, mpol, ilx);
	mpol_cond_put(mpol);

	return folio;
}
