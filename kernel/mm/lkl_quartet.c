// SPDX-License-Identifier: GPL-2.0-only
/* Private anonymous granule placement and shared projection diagnostics. */
#include <linux/gfp.h>
#include <linux/highmem.h>
#include <linux/memcontrol.h>
#include <linux/mm.h>
#include <linux/oom.h>
#include <linux/pagemap.h>
#include <linux/swap.h>
#include <linux/userfaultfd_k.h>

#include <asm/ext_user.h>
#include <asm/ext_user_mm.h>
#include <asm/lkl_quartet.h>

#include "internal.h"

static atomic_long_t lkl_quartet_shared_mixed;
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


void lkl_quartet_count_shared_mixed(void)
{
	atomic_long_inc(&lkl_quartet_shared_mixed);
}

long lkl_quartet_shared_mixed_count(void)
{
	return atomic_long_read(&lkl_quartet_shared_mixed);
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

