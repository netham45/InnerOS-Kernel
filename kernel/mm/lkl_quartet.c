// SPDX-License-Identifier: GPL-2.0-only
/* Linux-side quartet-aligned page-cache ownership and private anon allocation. */
#include <linux/gfp.h>
#include <linux/err.h>
#include <linux/hashtable.h>
#include <linux/highmem.h>
#include <linux/memcontrol.h>
#include <linux/mm_inline.h>
#include <linux/mempolicy.h>
#include <linux/mm.h>
#include <linux/oom.h>
#include <linux/pagemap.h>
#include <linux/spinlock.h>
#include <linux/swap.h>
#include <linux/userfaultfd_k.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include <asm/ext_user.h>
#include <asm/ext_user_mm.h>
#include <asm/lkl_quartet.h>

#include "internal.h"

static atomic_long_t lkl_quartet_shared_mixed;
static atomic_long_t lkl_quartet_cache_orphans;
static atomic_long_t lkl_quartet_cache_fallback;
/* Last unsupported shared or special mapping (read through /proc/lkl_quartet). */
static atomic_long_t lkl_quartet_refusal[6];	/* why, slot, pfn, folio order, folio index, flags */

void lkl_quartet_refusal_get(long out[6])
{
	unsigned int i;

	for (i = 0; i < 6; i++)
		out[i] = atomic_long_read(&lkl_quartet_refusal[i]);
}

/* Last unsupported projection mapping, exposed through /proc/lkl_quartet. */
void lkl_quartet_note_lookup(long why, unsigned int slot,
			     unsigned long pfn, unsigned long vm_flags)
{
	atomic_long_set(&lkl_quartet_refusal[0], why);
	atomic_long_set(&lkl_quartet_refusal[1], slot);
	atomic_long_set(&lkl_quartet_refusal[2], pfn);
	atomic_long_set(&lkl_quartet_refusal[3], -1L);
	atomic_long_set(&lkl_quartet_refusal[4], -1L);
	atomic_long_set(&lkl_quartet_refusal[5], vm_flags);
}


/*
 * A cache slot removed by hole-punch, truncate or clean-page reclaim keeps
 * its physical frame while one of its three siblings is still in the cache.
 * The group owns only removed pages; resident folios retain normal page-cache
 * and memcg accounting. An empty group drops every reservation, so reclaim
 * can recover a whole idle quartet rather than pinning it indefinitely.
 *
 * The page-cache removal callback runs under i_pages.xa_lock, hence the
 * registry is a spinlock and the last folio_put is deferred to process
 * context. No registry lock is held over page-cache insertion or a folio
 * lock, and the pending mask protects an in-flight insertion from removal.
 */
struct lkl_quartet_cache_group {
	struct hlist_node link;
	struct work_struct release;
	struct address_space *mapping;
	pgoff_t first;
	struct folio *reserved[LKL_QUARTET_PAGES];
	unsigned int live;
	unsigned int pending;
	unsigned int lru_enqueued;
	bool building;
};

static DEFINE_HASHTABLE(lkl_quartet_cache_groups, 12);
static DEFINE_SPINLOCK(lkl_quartet_cache_lock);

static unsigned long lkl_quartet_cache_key(struct address_space *mapping,
					  pgoff_t first)
{
	return (unsigned long)mapping ^ (first << 4);
}

static struct lkl_quartet_cache_group *
lkl_quartet_cache_find(struct address_space *mapping, pgoff_t first)
{
	struct lkl_quartet_cache_group *group;

	hash_for_each_possible(lkl_quartet_cache_groups, group, link,
			       lkl_quartet_cache_key(mapping, first))
		if (group->mapping == mapping && group->first == first)
			return group;
	return NULL;
}

static void lkl_quartet_cache_release(struct work_struct *work)
{
	struct lkl_quartet_cache_group *group =
		container_of(work, struct lkl_quartet_cache_group, release);
	unsigned int i;

	for (i = 0; i < LKL_QUARTET_PAGES; i++) {
		if (!group->reserved[i])
			continue;
		ClearPageLklQuartet(&group->reserved[i]->page);
		folio_put(group->reserved[i]);
	}
	kfree(group);
}

/* Called with lkl_quartet_cache_lock held. */
static void lkl_quartet_cache_dispose(struct lkl_quartet_cache_group *group)
{
	if (group->building || group->live || group->pending)
		return;
	hash_del(&group->link);
	schedule_work(&group->release);
}

struct lkl_quartet_cache_group *lkl_quartet_cache_begin(
	struct address_space *mapping, pgoff_t first, gfp_t gfp)
{
	struct lkl_quartet_cache_group *group;

	group = kzalloc(sizeof(*group), gfp & ~(__GFP_HIGHMEM | __GFP_MOVABLE));
	if (!group)
		return ERR_PTR(-ENOMEM);
	INIT_WORK(&group->release, lkl_quartet_cache_release);
	group->mapping = mapping;
	group->first = first;
	group->pending = (1U << LKL_QUARTET_PAGES) - 1;
	group->live = group->pending;
	group->building = true;
	spin_lock(&lkl_quartet_cache_lock);
	if (lkl_quartet_cache_find(mapping, first)) {
		spin_unlock(&lkl_quartet_cache_lock);
		kfree(group);
		return ERR_PTR(-EEXIST);
	}
	hash_add(lkl_quartet_cache_groups, &group->link,
		 lkl_quartet_cache_key(mapping, first));
	spin_unlock(&lkl_quartet_cache_lock);
	return group;
}

void lkl_quartet_cache_added(struct lkl_quartet_cache_group *group,
			    unsigned int slot)
{
	spin_lock(&lkl_quartet_cache_lock);
	group->pending &= ~BIT(slot);
	group->lru_enqueued |= BIT(slot);
	spin_unlock(&lkl_quartet_cache_lock);
}

void lkl_quartet_cache_finish(struct lkl_quartet_cache_group *group)
{
	spin_lock(&lkl_quartet_cache_lock);
	group->live &= ~group->pending;
	group->pending = 0;
	group->building = false;
	lkl_quartet_cache_dispose(group);
	spin_unlock(&lkl_quartet_cache_lock);
}

struct folio *lkl_quartet_cache_take(struct address_space *mapping,
				     pgoff_t index, bool *lru_enqueued)
{
	pgoff_t first = round_down(index, (pgoff_t)LKL_QUARTET_PAGES);
	struct lkl_quartet_cache_group *group;
	struct folio *folio = NULL;
	unsigned int slot = index - first;

	spin_lock(&lkl_quartet_cache_lock);
	group = lkl_quartet_cache_find(mapping, first);
	if (group && group->reserved[slot]) {
		if (lru_enqueued)
			*lru_enqueued = !!(group->lru_enqueued & BIT(slot));
		folio = group->reserved[slot];
		group->reserved[slot] = NULL;
		group->pending |= BIT(slot);
	} else if (group && (group->pending & BIT(slot))) {
		folio = ERR_PTR(-EAGAIN);
	}
	spin_unlock(&lkl_quartet_cache_lock);
	if (folio && !IS_ERR(folio))
		folio_lock(folio);
	return folio;
}

void lkl_quartet_cache_complete(struct address_space *mapping,
				 pgoff_t index, struct folio *folio, bool inserted)
{
	pgoff_t first = round_down(index, (pgoff_t)LKL_QUARTET_PAGES);
	struct lkl_quartet_cache_group *group;
	unsigned int slot = index - first;

	spin_lock(&lkl_quartet_cache_lock);
	group = lkl_quartet_cache_find(mapping, first);
	/* A pending insertion keeps this group alive, including during a
	 * concurrent removal of the last other cached folio. */
	if (WARN_ON_ONCE(!group || !(group->pending & BIT(slot)))) {
		spin_unlock(&lkl_quartet_cache_lock);
		return;
	}
	group->pending &= ~BIT(slot);
	if (inserted) {
		group->live |= BIT(slot);
		group->lru_enqueued |= BIT(slot);
	} else {
		group->live &= ~BIT(slot);
		group->reserved[slot] = folio;
	}
	lkl_quartet_cache_dispose(group);
	spin_unlock(&lkl_quartet_cache_lock);
}

static struct page *lkl_quartet_mark_cache_pages(struct page *pages)
{
	unsigned int i;

	if (!pages)
		return NULL;
	split_page(pages, LKL_QUARTET_ORDER);
	for (i = 0; i < LKL_QUARTET_PAGES; i++) {
		set_page_private(pages + i, 0);
		SetPageLklQuartet(pages + i);
	}
	return pages;
}

struct page *lkl_quartet_cache_alloc(gfp_t gfp)
{
	return lkl_quartet_mark_cache_pages(
		alloc_pages(gfp, LKL_QUARTET_ORDER));
}

struct page *lkl_quartet_cache_alloc_mpol(gfp_t gfp,
	struct mempolicy *mpol, pgoff_t ilx, int nid)
{
	return lkl_quartet_mark_cache_pages(alloc_pages_mpol(gfp,
		LKL_QUARTET_ORDER, mpol, ilx, nid));
}

void lkl_quartet_cache_swapout(struct folio *folio)
{
	struct address_space *mapping = folio->mapping;
	struct lkl_quartet_cache_group *group;
	pgoff_t first;
	unsigned int slot;

	if (folio_test_large(folio) || !PageLklQuartet(&folio->page))
		return;
	first = round_down(folio->index, (pgoff_t)LKL_QUARTET_PAGES);
	slot = folio->index - first;
	spin_lock(&lkl_quartet_cache_lock);
	group = lkl_quartet_cache_find(mapping, first);
	if (group && (group->live & BIT(slot))) {
		group->live &= ~BIT(slot);
		folio_get(folio);
		group->reserved[slot] = folio;
		lkl_quartet_cache_dispose(group);
	} else {
		ClearPageLklQuartet(&folio->page);
	}
	spin_unlock(&lkl_quartet_cache_lock);
}

bool lkl_quartet_cache_is_swap_owner(struct address_space *mapping,
				     pgoff_t index, struct folio *folio)
{
	struct lkl_quartet_cache_group *group;
	pgoff_t first = round_down(index, (pgoff_t)LKL_QUARTET_PAGES);
	bool owner;

	spin_lock(&lkl_quartet_cache_lock);
	group = lkl_quartet_cache_find(mapping, first);
	owner = group && group->reserved[index - first] == folio;
	spin_unlock(&lkl_quartet_cache_lock);
	return owner;
}

bool lkl_quartet_cache_swapin(struct address_space *mapping, pgoff_t index,
			      struct folio *folio)
{
	struct lkl_quartet_cache_group *group;
	pgoff_t first = round_down(index, (pgoff_t)LKL_QUARTET_PAGES);
	unsigned int slot = index - first;
	bool reused = false;

	spin_lock(&lkl_quartet_cache_lock);
	group = lkl_quartet_cache_find(mapping, first);
	if (group && group->reserved[slot] == folio) {
		group->reserved[slot] = NULL;
		group->live |= BIT(slot);
		reused = true;
	}
	spin_unlock(&lkl_quartet_cache_lock);
	if (reused)
		folio_put(folio); /* drop the physical-slot reservation ref */
	return reused;
}

void lkl_quartet_cache_remove(struct folio *folio)
{
	struct address_space *mapping = folio->mapping;
	struct lkl_quartet_cache_group *group = NULL;
	pgoff_t first;
	unsigned int slot;

	if (folio_test_large(folio) || !PageLklQuartet(&folio->page))
		return;
	first = round_down(folio->index, (pgoff_t)LKL_QUARTET_PAGES);
	slot = folio->index - first;
	spin_lock(&lkl_quartet_cache_lock);
	group = lkl_quartet_cache_find(mapping, first);
	if (group && (group->live & BIT(slot))) {
		group->live &= ~BIT(slot);
		/*
		 * Reclaim froze the cache and isolation refs to zero before
		 * calling __filemap_remove_folio(). It must unfreeze a
		 * reservation ref instead of resurrecting this folio here.
		 * Pending prevents another fault from taking it before then.
		 */
		if (folio_ref_count(folio))
			folio_get(folio);
		else
			group->pending |= BIT(slot);
		group->reserved[slot] = folio;
		lkl_quartet_cache_dispose(group);
	} else {
		ClearPageLklQuartet(&folio->page);
		atomic_long_inc(&lkl_quartet_cache_orphans);
	}
	spin_unlock(&lkl_quartet_cache_lock);
}

void lkl_quartet_cache_publish_reclaim(struct address_space *mapping,
				      struct folio *folio)
{
	pgoff_t first = round_down(folio->index, (pgoff_t)LKL_QUARTET_PAGES);
	unsigned int slot = folio->index - first;
	struct lkl_quartet_cache_group *group;

	spin_lock(&lkl_quartet_cache_lock);
	group = lkl_quartet_cache_find(mapping, first);
	if (WARN_ON_ONCE(!group || group->reserved[slot] != folio ||
			 !(group->pending & BIT(slot)))) {
		spin_unlock(&lkl_quartet_cache_lock);
		return;
	}
	group->pending &= ~BIT(slot);
	/* Reclaim isolated this folio from the LRU before removing it. */
	group->lru_enqueued &= ~BIT(slot);
	lkl_quartet_cache_dispose(group);
	spin_unlock(&lkl_quartet_cache_lock);
}


void lkl_quartet_count_cache_fallback(void)
{
	atomic_long_inc(&lkl_quartet_cache_fallback);
}


void lkl_quartet_count_shared_mixed(void)
{
	atomic_long_inc(&lkl_quartet_shared_mixed);
}

long lkl_quartet_shared_mixed_count(void)
{
	return atomic_long_read(&lkl_quartet_shared_mixed);
}

long lkl_quartet_cache_orphans_count(void)
{
	return atomic_long_read(&lkl_quartet_cache_orphans);
}



long lkl_quartet_cache_fallback_count(void)
{
	return atomic_long_read(&lkl_quartet_cache_fallback);
}

static bool lkl_quartet_vma_eligible(struct vm_area_struct *vma)
{
	return vma && !(vma->vm_flags & VM_SHARED) &&
		vma_is_anonymous(vma) && !userfaultfd_armed(vma);
}

/*
 * Populate an entirely empty private-anon granule from one buddy owner.
 * Otherwise Linux faults its page normally, and MAP_SLOTS projects whichever
 * independent frames the PTEs actually hold without moving the live page.
 */
vm_fault_t lkl_quartet_anon_fault(struct vm_fault *vmf, bool *handled)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;
	unsigned long base = ALIGN_DOWN(vmf->address, LKL_QUARTET_SIZE);
	struct page *pages, *page[LKL_QUARTET_PAGES] = {};
	bool install[LKL_QUARTET_PAGES] = {};
	pte_t *ptep;
	spinlock_t *ptl;
	unsigned int i;

	*handled = false;
	if (!lkl_ext_user_mm_managed(mm) || !lkl_quartet_vma_eligible(vma))
		return 0;

	ptep = pte_offset_map_lock(mm, vmf->pmd, base, &ptl);
	if (!ptep)
		return 0;
	for (i = 0; i < LKL_QUARTET_PAGES; i++) {
		if (!pte_none(ptep_get(ptep + i)))
			break;
		install[i] = base + i * PAGE_SIZE >= vma->vm_start &&
			base + i * PAGE_SIZE < vma->vm_end;
	}
	pte_unmap_unlock(ptep, ptl);
	if (i != LKL_QUARTET_PAGES)
		return 0;

	if (vmf->flags & FAULT_FLAG_VMA_LOCK)
		return 0;
	if (anon_vma_prepare(vma)) {
		*handled = true;
		return VM_FAULT_OOM;
	}
	pages = alloc_pages(GFP_HIGHUSER_MOVABLE | __GFP_ZERO,
		LKL_QUARTET_ORDER);
	if (!pages)
		return 0;
	split_page(pages, LKL_QUARTET_ORDER);
	for (i = 0; i < LKL_QUARTET_PAGES; i++)
		page[i] = pages + i;

	for (i = 0; i < LKL_QUARTET_PAGES; i++) {
		struct folio *folio;

		if (!install[i])
			continue;
		folio = page_folio(page[i]);
		if (mem_cgroup_charge(folio, mm, GFP_HIGHUSER_MOVABLE))
			goto release;
		folio_throttle_swaprate(folio, GFP_HIGHUSER_MOVABLE);
		__folio_mark_uptodate(folio);
	}

	ptep = pte_offset_map_lock(mm, vmf->pmd, base, &ptl);
	if (!ptep)
		goto release;
	for (i = 0; i < LKL_QUARTET_PAGES; i++)
		if (!pte_none(ptep_get(ptep + i)))
			break;
	if (i != LKL_QUARTET_PAGES) {
		pte_unmap_unlock(ptep, ptl);
		goto release;
	}
	if (check_stable_address_space(mm)) {
		pte_unmap_unlock(ptep, ptl);
		goto release;
	}

	for (i = 0; i < LKL_QUARTET_PAGES; i++) {
		unsigned long address = base + i * PAGE_SIZE;
		struct folio *folio;
		pte_t entry;

		if (!install[i])
			continue;
		folio = page_folio(page[i]);
		entry = pte_mkyoung(mk_pte(page[i], vma->vm_page_prot));
		if (vma->vm_flags & VM_WRITE)
			entry = pte_mkwrite(pte_mkdirty(entry), vma);
		add_mm_counter(mm, MM_ANONPAGES, 1);
		folio_add_new_anon_rmap(folio, vma, address, RMAP_EXCLUSIVE);
		folio_add_lru_vma(folio, vma);
		set_pte_at(mm, address, ptep + i, entry);
		update_mmu_cache(vma, address, ptep + i);
		page[i] = NULL; /* the installed PTE owns the allocation reference */
	}
	pte_unmap_unlock(ptep, ptl);
	for (i = 0; i < LKL_QUARTET_PAGES; i++)
		if (page[i])
			put_page(page[i]);
	*handled = true;
	return 0;

release:
	for (i = 0; i < LKL_QUARTET_PAGES; i++)
		if (page[i])
			put_page(page[i]);
	return 0;
}

