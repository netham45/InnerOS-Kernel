// SPDX-License-Identifier: GPL-2.0-only
/* Linux-side 16 KiB owner allocation and repair for the LKL PS5 projector. */
#include <linux/gfp.h>
#include <linux/highmem.h>
#include <linux/kmsan.h>
#include <linux/ksm.h>
#include <linux/memcontrol.h>
#include <linux/migrate.h>
#include <linux/mm_inline.h>
#include <linux/mempolicy.h>
#include <linux/mm.h>
#include <linux/mmu_notifier.h>
#include <linux/oom.h>
#include <linux/pagemap.h>
#include <linux/rmap.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/swap.h>
#include <linux/userfaultfd_k.h>

#include <asm/cpu_acct.h>
#include <asm/ext_user.h>
#include <asm/ext_user_mm.h>
#include <asm/lkl_quartet.h>

#include "internal.h"

enum lkl_quartet_stage {
	Q_LOCK_WAIT, Q_LOCK_HOLD, Q_SCAN, Q_ALLOC, Q_ANON_VMA, Q_CHARGE,
	Q_SPLIT, Q_RECOLOUR, Q_COMMIT, Q_CLEANUP, Q_STAGE_COUNT
};

static const char *const lkl_quartet_stage_names[] = {
	[Q_LOCK_WAIT] = "lock_wait", [Q_LOCK_HOLD] = "lock_hold",
	[Q_SCAN] = "scan", [Q_ALLOC] = "alloc", [Q_ANON_VMA] = "anon_vma",
	[Q_CHARGE] = "charge", [Q_SPLIT] = "split", [Q_RECOLOUR] = "recolour",
	[Q_COMMIT] = "commit", [Q_CLEANUP] = "cleanup",
};

static struct lkl_quartet_metric {
	atomic64_t n, tsc, max, locked_tsc, reclaim, locked_reclaim;
} quartet_metrics[Q_STAGE_COUNT];

/* The list is for live diagnostics only. Entries are owned by the faulting
 * thread's stack and cannot leave it until removed under this short lock. */
static LIST_HEAD(quartet_active);
static DEFINE_SPINLOCK(quartet_active_lock);

struct lkl_quartet_trace {
	struct list_head link;
	struct list_head claim;
	enum lkl_quartet_stage stage;
	bool locked;
	pid_t pid;
	unsigned long base;
	u64 mm_id, entered, stamp;
};

static void quartet_trace_record(enum lkl_quartet_stage stage, u64 tsc, bool locked)
{
	struct lkl_quartet_metric *m = &quartet_metrics[stage];
	s64 max = atomic64_read(&m->max);

	atomic64_inc(&m->n);
	atomic64_add(tsc, &m->tsc);
	if (locked)
		atomic64_add(tsc, &m->locked_tsc);
	while (tsc > max && !atomic64_try_cmpxchg_relaxed(&m->max, &max, tsc))
		;
}

static void quartet_trace_stage(struct lkl_quartet_trace *trace,
				enum lkl_quartet_stage stage)
{
	u64 now = lkl_cpu_acct_tsc();

	quartet_trace_record(trace->stage, now - trace->stamp, trace->locked);
	trace->stamp = now;
	WRITE_ONCE(trace->stage, stage);
}

void lkl_quartet_trace_reclaim(void)
{
	struct lkl_quartet_trace *trace = current_thread_info()->quartet_trace;
	struct lkl_quartet_metric *m;

	if (!trace)
		return;
	m = &quartet_metrics[trace->stage];
	atomic64_inc(&m->reclaim);
	if (trace->locked)
		atomic64_inc(&m->locked_reclaim);
}

/* serial->lock held. A claim excludes only another repair of the same
 * granule, not ordinary faults, reclaim or a different granule. */
static bool quartet_claimed(struct lkl_quartet_serial *serial, unsigned long base)
{
	struct lkl_quartet_trace *entry;

	list_for_each_entry(entry, &serial->claims, claim)
		if (entry->base == base)
			return true;
	return false;
}

struct quartet_claim_waiter {
	wait_queue_entry_t entry;
	unsigned long base;
};

static int quartet_claim_wake(wait_queue_entry_t *entry, unsigned int mode,
			      int flags, void *key)
{
	struct quartet_claim_waiter *waiter =
		container_of(entry, struct quartet_claim_waiter, entry);

	if (waiter->base != (unsigned long)key)
		return 0;
	return autoremove_wake_function(entry, mode, flags, key);
}

static atomic_long_t lkl_quartet_claim_waits;

int lkl_quartet_wait_claim(struct mm_struct *mm, unsigned long address)
{
	struct lkl_quartet_serial *serial = lkl_ext_user_quartet_serial(mm);
	struct quartet_claim_waiter waiter = {
		.base = ALIGN_DOWN(address, LKL_QUARTET_SIZE),
	};
	int error;

	init_wait_entry(&waiter.entry, 0);
	waiter.entry.func = quartet_claim_wake;
	atomic_long_inc(&lkl_quartet_claim_waits);
	for (;;) {
		bool claimed;

		error = prepare_to_wait_event(&serial->claim_wait, &waiter.entry,
					      TASK_KILLABLE);
		/* Check after publishing the waiter; if the owner already left,
		 * there is nothing to sleep for even if its wake missed us. */
		spin_lock(&serial->lock);
		claimed = quartet_claimed(serial, waiter.base);
		spin_unlock(&serial->lock);
		if (!claimed || error)
			break;
		schedule();
	}
	finish_wait(&serial->claim_wait, &waiter.entry);
	return error;
}

static bool quartet_claim(struct lkl_quartet_serial *serial,
			  struct lkl_quartet_trace *trace, bool add)
{
	bool wake = false;
	bool ok = true;
	u64 start = lkl_cpu_acct_tsc(), acquired, held;

	spin_lock(&serial->lock);
	acquired = lkl_cpu_acct_tsc();
	WRITE_ONCE(trace->locked, true);
	if (add) {
		ok = !quartet_claimed(serial, trace->base);
		if (ok)
			list_add(&trace->claim, &serial->claims);
	} else {
		list_del(&trace->claim);
		/* Waiters enqueue before checking under this same lock. Either we
		 * observe the waiter, or its condition sees the removed claim. */
		wake = waitqueue_active(&serial->claim_wait);
	}
	held = lkl_cpu_acct_tsc() - acquired;
	WRITE_ONCE(trace->locked, false);
	spin_unlock(&serial->lock);

	quartet_trace_record(Q_LOCK_WAIT, acquired - start, false);
	quartet_trace_record(Q_LOCK_HOLD, held, true);
	if (wake)
		__wake_up(&serial->claim_wait, TASK_NORMAL, 0, (void *)trace->base);
	return ok;
}

static atomic_long_t lkl_quartet_async_eagain;
static atomic_long_t lkl_quartet_async_locked;
static atomic_long_t lkl_quartet_async_writeback;
static atomic_long_t lkl_quartet_async_pte_changed;
static atomic_long_t lkl_quartet_async_lru_busy;
static atomic_long_t lkl_quartet_async_lru_offlist;
static atomic_long_t lkl_quartet_async_migrate_left;
static atomic_long_t lkl_quartet_migrate_last_ref;
static atomic_long_t lkl_quartet_migrate_last_expected;
static atomic_long_t lkl_quartet_migrate_last_dirty;
static atomic_long_t lkl_quartet_migrate_last_private;
static atomic_long_t lkl_quartet_migrate_last_callback;
static atomic_long_t lkl_quartet_migrate_ref_mismatch;
static atomic_long_t lkl_quartet_migrate_last_unmapped_ref;
static atomic_long_t lkl_quartet_migrate_last_unmapped_expected;
static atomic_long_t lkl_quartet_migrate_last_unmapped_pfn;
static atomic_long_t lkl_quartet_migrate_last_unmapped_index;
static atomic_long_t lkl_quartet_migrate_still_mapped;
static atomic_long_t lkl_quartet_migrate_last_mapcount;
static atomic_long_t lkl_quartet_migrate_source_lock_busy;
static atomic_long_t lkl_quartet_async_lru_drain_all;
static atomic_long_t lkl_quartet_async_wait_locked;
static atomic_long_t lkl_quartet_async_wait_writeback;

void lkl_quartet_note_lru_drain(void)
{
	atomic_long_inc(&lkl_quartet_async_lru_drain_all);
}

void lkl_quartet_note_folio_wait(bool writeback)
{
	atomic_long_inc(writeback ? &lkl_quartet_async_wait_writeback :
			&lkl_quartet_async_wait_locked);
}

static void lkl_quartet_wait_on_folio(struct folio *folio, bool writeback)
{
	if (current->thread.quartet_wait_folio)
		return;
	folio_get(folio);
	current->thread.quartet_wait_folio = folio;
	current->thread.quartet_wait_writeback = writeback;
}
void lkl_quartet_note_migrate_pinned(struct folio *folio, int expected)
{
	atomic_long_inc(&lkl_quartet_migrate_ref_mismatch);
	atomic_long_set(&lkl_quartet_migrate_last_unmapped_ref, folio_ref_count(folio));
	atomic_long_set(&lkl_quartet_migrate_last_unmapped_expected, expected);
	atomic_long_set(&lkl_quartet_migrate_last_unmapped_pfn, page_to_pfn(&folio->page));
	atomic_long_set(&lkl_quartet_migrate_last_unmapped_index, folio->index);
}

void lkl_quartet_note_migrate_mapped(struct folio *folio)
{
	atomic_long_inc(&lkl_quartet_migrate_still_mapped);
	atomic_long_set(&lkl_quartet_migrate_last_mapcount, folio_mapcount(folio));
}

void lkl_quartet_note_migrate_lock_busy(void)
{
	atomic_long_inc(&lkl_quartet_migrate_source_lock_busy);
}


void lkl_quartet_trace_show(struct seq_file *m)
{
	struct lkl_quartet_trace oldest = {};
	struct lkl_quartet_trace *trace;
	unsigned int i;

	for (i = 0; i < Q_STAGE_COUNT; i++) {
		struct lkl_quartet_metric *s = &quartet_metrics[i];

		seq_printf(m, "qstage_%s n=%lld tsc=%lld max=%lld locked=%lld reclaim=%lld locked_reclaim=%lld\n",
			   lkl_quartet_stage_names[i], atomic64_read(&s->n),
			   atomic64_read(&s->tsc), atomic64_read(&s->max),
			   atomic64_read(&s->locked_tsc), atomic64_read(&s->reclaim),
			   atomic64_read(&s->locked_reclaim));
	}
	spin_lock(&quartet_active_lock);
	trace = list_first_entry_or_null(&quartet_active, struct lkl_quartet_trace, link);
	if (trace) {
		oldest.pid = trace->pid;
		oldest.mm_id = trace->mm_id;
		oldest.base = trace->base;
		oldest.entered = trace->entered;
		oldest.stage = READ_ONCE(trace->stage);
		oldest.locked = READ_ONCE(trace->locked);
	}
	spin_unlock(&quartet_active_lock);
	if (oldest.pid)
		seq_printf(m, "qstage_active stage=%s pid=%d mm=%llu va=%lx age_tsc=%llu locked=%u\n",
			   lkl_quartet_stage_names[oldest.stage], oldest.pid, oldest.mm_id,
			   oldest.base, lkl_cpu_acct_tsc() - oldest.entered, oldest.locked);
	seq_printf(m, "qrehome_async locked=%ld writeback=%ld pte_changed=%ld lru_busy=%ld migrate_left=%ld last_ref=%ld last_expected=%ld last_dirty=%ld last_private=%ld last_callback=%ld drain_all=%ld wait_locked=%ld wait_writeback=%ld claim_wait=%ld lru_offlist=%ld ref_mismatch=%ld last_unmapped_ref=%ld last_unmapped_expected=%ld last_unmapped_pfn=%ld last_unmapped_index=%ld still_mapped=%ld last_mapcount=%ld source_lock_busy=%ld\n",
		   atomic_long_read(&lkl_quartet_async_locked),
		   atomic_long_read(&lkl_quartet_async_writeback),
		   atomic_long_read(&lkl_quartet_async_pte_changed),
		   atomic_long_read(&lkl_quartet_async_lru_busy),
		   atomic_long_read(&lkl_quartet_async_migrate_left),
		   atomic_long_read(&lkl_quartet_migrate_last_ref),
		   atomic_long_read(&lkl_quartet_migrate_last_expected),
		   atomic_long_read(&lkl_quartet_migrate_last_dirty),
		   atomic_long_read(&lkl_quartet_migrate_last_private),
		   atomic_long_read(&lkl_quartet_migrate_last_callback),
		   atomic_long_read(&lkl_quartet_async_lru_drain_all),
		   atomic_long_read(&lkl_quartet_async_wait_locked),
		   atomic_long_read(&lkl_quartet_async_wait_writeback),
		   atomic_long_read(&lkl_quartet_claim_waits),
		   atomic_long_read(&lkl_quartet_async_lru_offlist),
		   atomic_long_read(&lkl_quartet_migrate_ref_mismatch),
		   atomic_long_read(&lkl_quartet_migrate_last_unmapped_ref),
		   atomic_long_read(&lkl_quartet_migrate_last_unmapped_expected),
		   atomic_long_read(&lkl_quartet_migrate_last_unmapped_pfn),
		   atomic_long_read(&lkl_quartet_migrate_last_unmapped_index),
		   atomic_long_read(&lkl_quartet_migrate_still_mapped),
		   atomic_long_read(&lkl_quartet_migrate_last_mapcount),
		   atomic_long_read(&lkl_quartet_migrate_source_lock_busy));
}

static atomic_long_t lkl_quartet_shared_unaligned;
static atomic_long_t lkl_quartet_shared_mixed;
static atomic_long_t lkl_quartet_cache_orphans;
static atomic_long_t lkl_quartet_cache_fallback;
static atomic_long_t lkl_quartet_recoloured;
#ifdef CONFIG_LKL_EXT_USER_THP
static atomic_long_t lkl_quartet_recolour_large_split_ok;
static atomic_long_t lkl_quartet_recolour_large_split_fail;
#endif
/* why the last shared-granule recolour was refused (read out through /proc/lkl_quartet; no printing from the fault path) */
static atomic_long_t lkl_quartet_refusal[6];	/* why, slot, pfn, folio order, folio index, folio flags */

void lkl_quartet_refusal_get(long out[6])
{
	unsigned int i;

	for (i = 0; i < 6; i++)
		out[i] = atomic_long_read(&lkl_quartet_refusal[i]);
}

/* A rehome refused while scanning the granule (before any copy or migration):
 * 6 = PFNMAP/IO/HUGETLB/uffd, or a non-direct MIXEDMAP (its pages belong
 * to the mapping owner and cannot be rehomed); 7 = a present PTE without a
 * normal page (including a special MIXEDMAP PFN); 8 = DMA-pinned page.
 * Read out as `recolour_refused why N slot S pfn P ... flags F`. */
static void lkl_quartet_note_scan(long why, unsigned int slot, unsigned long pfn, unsigned long vm_flags)
{
	atomic_long_set(&lkl_quartet_refusal[0], why);
	atomic_long_set(&lkl_quartet_refusal[1], slot);
	atomic_long_set(&lkl_quartet_refusal[2], pfn);
	atomic_long_set(&lkl_quartet_refusal[3], -1L);
	atomic_long_set(&lkl_quartet_refusal[4], -1L);
	atomic_long_set(&lkl_quartet_refusal[5], vm_flags);
}

/* The ERANGE branches of the projection lookup (mm_fault.inc lkl_kernel_lookup_quartet): 9 = a granule mixing hostshm window pages and RAM pages, 10 = a present page that is neither RAM nor a live
 * window page (pfn outside guest RAM / not pfn_valid), 11 = the granule owner is not 16 KiB-congruent / outside RAM; flags = vm_flags of the slot's vma (0 when unknown). */
void lkl_quartet_note_lookup(long why, unsigned int slot, unsigned long pfn, unsigned long vm_flags)
{
	lkl_quartet_note_scan(why, slot, pfn, vm_flags);
}

static void lkl_quartet_note_refusal(long why, unsigned int slot, struct folio *folio, struct page *page)
{
	atomic_long_set(&lkl_quartet_refusal[0], why);
	atomic_long_set(&lkl_quartet_refusal[1], slot);
	atomic_long_set(&lkl_quartet_refusal[2], page ? page_to_pfn(page) : -1L);
	atomic_long_set(&lkl_quartet_refusal[3], folio ? folio_order(folio) : -1L);
	atomic_long_set(&lkl_quartet_refusal[4], folio ? (long)folio->index : -1L);
	atomic_long_set(&lkl_quartet_refusal[5], folio ? (long)folio->flags : 0);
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

void lkl_quartet_cache_remove(struct folio *folio)
{
	if (!folio_test_large(folio) && PageLklQuartet(&folio->page)) {
		ClearPageLklQuartet(&folio->page);
		atomic_long_inc(&lkl_quartet_cache_orphans);
	}
}

void lkl_quartet_count_shared_unaligned(void)
{
	atomic_long_inc(&lkl_quartet_shared_unaligned);
}

void lkl_quartet_count_cache_fallback(void)
{
	atomic_long_inc(&lkl_quartet_cache_fallback);
}

long lkl_quartet_shared_unaligned_count(void)
{
	return atomic_long_read(&lkl_quartet_shared_unaligned);
}

long lkl_quartet_shared_mixed_count(void)
{
	return atomic_long_read(&lkl_quartet_shared_mixed);
}

long lkl_quartet_cache_orphans_count(void)
{
	return atomic_long_read(&lkl_quartet_cache_orphans);
}

long lkl_quartet_recoloured_count(void)
{
	return atomic_long_read(&lkl_quartet_recoloured);
}

#ifdef CONFIG_LKL_EXT_USER_THP
long lkl_quartet_recolour_large_split_ok_count(void)
{
	return atomic_long_read(&lkl_quartet_recolour_large_split_ok);
}

long lkl_quartet_recolour_large_split_fail_count(void)
{
	return atomic_long_read(&lkl_quartet_recolour_large_split_fail);
}
#endif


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
 * Populate an entirely empty granule from one buddy owner.  Returning with
 * handled=false deliberately falls back to the ordinary one-page fault path:
 * projection-time repair handles allocation failure or a racing neighbour.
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

struct lkl_quartet_slot {
	struct vm_area_struct *vma;
	struct page *old_page;
	struct page *new_page;
	pte_t old_pte;
	bool present;
	bool installed;
	bool shared;	/* slot of a MAP_SHARED vma: its page belongs to the file/object and can only be MIGRATED */
	bool moved;	/* its page was migrated onto the new owner block: nothing left to copy */
};

static int lkl_quartet_get_pmd(struct mm_struct *mm, unsigned long base,
	pmd_t **out)
{
	pgd_t *pgd = pgd_offset(mm, base);
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;

	if (pgd_none(*pgd) || pgd_bad(*pgd))
		return -ENOENT;
	p4d = p4d_offset(pgd, base);
	if (p4d_none(*p4d) || p4d_bad(*p4d))
		return -ENOENT;
	pud = pud_offset(p4d, base);
	if (pud_none(*pud) || pud_bad(*pud) || !pud_present(*pud))
		return -ENOENT;
	pmd = pmd_offset(pud, base);
	if (pmd_none(*pmd) || pmd_bad(*pmd) || !pmd_present(*pmd))
		return -ENOENT;
	*out = pmd;
	return 0;
}

/*
 * A SHARED granule cannot be re-homed by copying (the pages belong to the file/object), so its page-cache pages are MIGRATED onto one fresh 16 KiB owner,
 * each into the slot of its own file colour (folio->index & 3).  This is what a cache page needs when it was not allocated from a quartet owner (an order-2
 * allocation fallback, or the later pages of a file that was written page by page: lkl_filemap_alloc_quartet cannot take a block whose earlier slots already
 * exist) and is later mapped MAP_SHARED.  Everything else (rmap, other mappers' PTEs, dirty/writeback state, the page cache entries) is Linux's own migration.
 */
struct lkl_quartet_recolour {
	struct page *block;
	unsigned int used;
};

static struct folio *lkl_quartet_recolour_alloc(struct folio *src,
	unsigned long private)
{
	struct lkl_quartet_recolour *rc = (struct lkl_quartet_recolour *)private;
	unsigned int i = src->index & (LKL_QUARTET_PAGES - 1);

	if (rc->used & BIT(i))
		return NULL;
	rc->used |= BIT(i);
	return page_folio(rc->block + i);
}

static void lkl_quartet_recolour_put(struct folio *dst, unsigned long private)
{
	struct lkl_quartet_recolour *rc = (struct lkl_quartet_recolour *)private;

	rc->used &= ~BIT(&dst->page - rc->block);	/* kept for the retry: the block page is not freed */
}

/*
 * The SHARED slots of a granule are migrated onto a fresh aligned owner block (*blockp); the other present slots (private or anonymous: copied by the
 * caller into the same block) keep their block pages.  A granule may mix both: a MAP_SHARED file mapping ends inside a granule whose other slots belong to
 * an anonymous neighbour (P3-9: a 2-page file mapping next to an anonymous page).  Moved slots are left with moved = true, present = false.
 */
static int lkl_quartet_recolour_shared(struct mm_struct *mm, unsigned long base,
	struct lkl_quartet_slot *slots, struct page **blockp, struct lkl_quartet_trace *trace)
{
	struct lkl_quartet_recolour rc = {};
	pmd_t *pmd;
	pte_t *ptep;
	spinlock_t *ptl;
	LIST_HEAD(list);
	unsigned int i, succeeded = 0, moved = 0;
	int error = 0;

	for (i = 0; i < LKL_QUARTET_PAGES; i++) {
		struct folio *folio;
		bool locked, writeback;

		if (!slots[i].present || !slots[i].shared)
			continue;
		if (!slots[i].old_page) {
			lkl_quartet_note_refusal(1, i, NULL, NULL);
			return -EOPNOTSUPP;
		}
		folio = page_folio(slots[i].old_page);
		if (folio_test_anon(folio) || folio_test_large(folio) ||
		    !folio->mapping ||
		    (folio->index & (LKL_QUARTET_PAGES - 1)) != i) {
			lkl_quartet_note_refusal(folio_test_anon(folio) ? 2 :
				folio_test_large(folio) ? 3 : !folio->mapping ? 4 : 5,
				i, folio, slots[i].old_page);
			return -EOPNOTSUPP;
		}
		/* Carry a page reference out of the mmap lock and CPU lease;
		 * the writer cannot run while this fault still owns its lease.
		 */
		locked = folio_test_locked(folio);
		writeback = folio_test_writeback(folio);
		if (locked || writeback) {
			atomic_long_inc(locked ? &lkl_quartet_async_locked :
					&lkl_quartet_async_writeback);
			lkl_quartet_wait_on_folio(folio, !locked);
			atomic_long_inc(&lkl_quartet_async_eagain);
			return -EAGAIN;
		}
	}
	quartet_trace_stage(trace, Q_ALLOC);
	rc.block = lkl_quartet_cache_alloc(GFP_HIGHUSER_MOVABLE);
	quartet_trace_stage(trace, Q_RECOLOUR);
	if (!rc.block)
		return -ENOMEM;

	/* Allocation can reclaim this mm's mappings. Do not migrate a source
	 * picked by an obsolete PTE scan. Linux's migration still validates
	 * folios and mappings independently after the PTL is dropped. */
	error = -EAGAIN;
	if (lkl_quartet_get_pmd(mm, base, &pmd))
		goto free_unused;
#ifdef CONFIG_LKL_EXT_USER_THP
	if (pmd_leaf(pmdp_get_lockless(pmd)))
		goto free_unused;
#endif
	ptep = pte_offset_map_lock(mm, pmd, base, &ptl);
	if (!ptep)
		goto free_unused;
	for (i = 0; i < LKL_QUARTET_PAGES; i++)
		if (!pte_same(ptep_get(ptep + i), slots[i].old_pte))
			break;
	pte_unmap_unlock(ptep, ptl);
	if (i != LKL_QUARTET_PAGES) {
		atomic_long_inc(&lkl_quartet_async_pte_changed);
		goto free_unused;
	}
	error = 0;

	lru_add_drain();			/* a freshly added cache page may still sit in this CPU's LRU batch: folio_isolate_lru would refuse it */

	for (i = 0; i < LKL_QUARTET_PAGES; i++) {
		struct folio *folio;

		if (!slots[i].present || !slots[i].shared)
			continue;
		folio = page_folio(slots[i].old_page);
		if (!folio_isolate_lru(folio)) {
			error = -EAGAIN;
			atomic_long_inc(&lkl_quartet_async_lru_busy);
			if (!folio_test_lru(folio))
				atomic_long_inc(&lkl_quartet_async_lru_offlist);
			if (!current->thread.quartet_lru_drain_done)
				current->thread.quartet_lru_drain_pending = true;
			break;
		}
		list_add_tail(&folio->lru, &list);
		node_stat_mod_folio(folio, NR_ISOLATED_ANON + folio_is_file_lru(folio),
				    folio_nr_pages(folio));
		/* isolation holds its own reference; ours would make every migration attempt see an elevated count */
		folio_put(folio);
		slots[i].old_page = NULL;
		moved |= BIT(i);
	}
	if (!error && !list_empty(&list)) {
		int left = migrate_pages(&list, lkl_quartet_recolour_alloc,
			lkl_quartet_recolour_put, (unsigned long)&rc, MIGRATE_ASYNC,
			MR_SYSCALL, &succeeded);

		if (left < 0)
			error = left == -ENOMEM ? -ENOMEM : -EAGAIN;
		else if (left)
			error = -EAGAIN;
		if (left > 0) {
			struct folio *failed = list_first_entry_or_null(&list, struct folio, lru);

			atomic_long_inc(&lkl_quartet_async_migrate_left);
			if (failed) {
				struct address_space *mapping = folio_mapping(failed);

				atomic_long_set(&lkl_quartet_migrate_last_ref, folio_ref_count(failed));
				atomic_long_set(&lkl_quartet_migrate_last_expected,
					1 + (mapping ? folio_nr_pages(failed) +
					     folio_test_private(failed) : 0));
				atomic_long_set(&lkl_quartet_migrate_last_dirty, folio_test_dirty(failed));
				atomic_long_set(&lkl_quartet_migrate_last_private, folio_test_private(failed));
				atomic_long_set(&lkl_quartet_migrate_last_callback,
					mapping && !!mapping->a_ops->migrate_folio);
			}
		}
	}
	if (!list_empty(&list))
		putback_movable_pages(&list);
free_unused:
	if (error == -EAGAIN)
		atomic_long_inc(&lkl_quartet_async_eagain);
	if (error) {
		for (i = 0; i < LKL_QUARTET_PAGES; i++) {
			if (rc.used & BIT(i))
				continue;
			ClearPageLklQuartet(rc.block + i);
			put_page(rc.block + i);
		}
		return error;
	}
	for (i = 0; i < LKL_QUARTET_PAGES; i++) {
		if (moved & BIT(i)) {
			slots[i].moved = true;
			slots[i].present = false;
		} else {
			ClearPageLklQuartet(rc.block + i);	/* an anonymous page of the new owner, not a cache page */
		}
	}
	atomic_long_inc(&lkl_quartet_recoloured);
	*blockp = rc.block;
	return 0;
}

#ifdef CONFIG_LKL_EXT_USER_THP
/*
 * A split PMD can still reference one large shmem or file-cache folio from
 * its PTEs.  If other mappings now occupy the same native granule, split
 * that folio before migrating its shared base pages into a quartet.
 * Caller holds mmap_lock for read and a logical granule claim, but no
 * quartet lock, projection_lock or PTL.
 *
 * Return 1 to rescan (all scan references were dropped), 0 if no large
 * shared folio exists, -EAGAIN for a locked/writeback folio or a transient
 * split race, and -EOPNOTSUPP when a pinned or unsupported folio cannot
 * split.  The CPU lease is held: never wait for the folio lock.  Keep
 * exactly one pin while split_folio() unmaps its PTEs.
 */
static int lkl_quartet_split_large_shared(struct lkl_quartet_slot *slots)
{
	unsigned int i, j;
	struct folio *folio;
	int error;

	for (i = 0; i < LKL_QUARTET_PAGES; i++) {
		if (!slots[i].shared || !slots[i].old_page)
			continue;
		folio = page_folio(slots[i].old_page);
		if (!folio_test_large(folio))
			continue;

		folio_get(folio);
		for (j = 0; j < LKL_QUARTET_PAGES; j++) {
			if (!slots[j].old_page)
				continue;
			put_page(slots[j].old_page);
			slots[j].old_page = NULL;
		}
		if (!folio_trylock(folio)) {
			atomic_long_inc(&lkl_quartet_async_eagain);
			atomic_long_inc(&lkl_quartet_async_locked);
			lkl_quartet_wait_on_folio(folio, false);
			folio_put(folio);
			return -EAGAIN;
		}
		if (folio_test_writeback(folio)) {
			atomic_long_inc(&lkl_quartet_async_eagain);
			atomic_long_inc(&lkl_quartet_async_writeback);
			lkl_quartet_wait_on_folio(folio, true);
			folio_unlock(folio);
			folio_put(folio);
			return -EAGAIN;
		}
		if (!folio_test_large(folio)) {
			folio_unlock(folio);
			folio_put(folio);
			return 1;
		}
		error = split_folio(folio);
		folio_unlock(folio);
		folio_put(folio);
		if (error) {
			atomic_long_inc(&lkl_quartet_recolour_large_split_fail);
			if (error == -EAGAIN) {
				atomic_long_inc(&lkl_quartet_async_eagain);
				return -EAGAIN;
			}
			return -EOPNOTSUPP;
		}
		atomic_long_inc(&lkl_quartet_recolour_large_split_ok);
		return 1;
	}
	return 0;
}
#endif

/* mmap_lock is held for read; projection_lock is not held. */
int lkl_quartet_rehome(struct mm_struct *mm, unsigned long address)
{
	struct lkl_quartet_slot slots[LKL_QUARTET_PAGES] = {};
	unsigned long base = ALIGN_DOWN(address, LKL_QUARTET_SIZE);
	struct mmu_notifier_range range;
	struct lkl_quartet_trace trace = { .base = base };
	struct lkl_quartet_trace *prior_trace;
	struct lkl_quartet_serial *serial;
	struct page *block = NULL;
	pmd_t *pmd;
	pte_t *ptep;
	spinlock_t *ptl;
	unsigned long owner = 0;
	unsigned int i, present = 0;
	bool direct = true, invalidating = false, shared = false, mixed = false;
	int error;

	if (!lkl_ext_user_mm_managed(mm))
		return -EINVAL;
	/* A second repair attempt supersedes the first attempt's wait target. */
	if (current->thread.quartet_wait_folio) {
		folio_put(current->thread.quartet_wait_folio);
		current->thread.quartet_wait_folio = NULL;
	}
	trace.pid = task_pid_nr(current);
	trace.mm_id = lkl_ext_user_mm_identity_cpu_held(mm);
	trace.entered = trace.stamp = lkl_cpu_acct_tsc();
	trace.stage = Q_LOCK_WAIT;
	spin_lock(&quartet_active_lock);
	list_add_tail(&trace.link, &quartet_active);
	spin_unlock(&quartet_active_lock);
	prior_trace = current_thread_info()->quartet_trace;
	current_thread_info()->quartet_trace = &trace;
	serial = lkl_ext_user_quartet_serial(mm);
	if (!quartet_claim(serial, &trace, true)) {
		error = LKL_QUARTET_REHOME_CLAIMED;
		goto out_trace;
	}
	trace.stamp = lkl_cpu_acct_tsc();
	WRITE_ONCE(trace.stage, Q_SCAN);
#ifdef CONFIG_LKL_EXT_USER_THP
rescan:
	;
#endif
	error = lkl_quartet_get_pmd(mm, base, &pmd);
	if (error == -ENOENT) {
		error = 0;
		goto out_unlock;
	}
	if (error)
		goto out_unlock;
#ifdef CONFIG_LKL_EXT_USER_THP
	{
		pmd_t entry = pmdp_get_lockless(pmd);

		/* A transient invalid leaf owns its folio but cannot be mapped.
		 * Never descend any PMD leaf as though it were a PTE table.
		 */
		if (pmd_leaf(entry)) {
			error = (pmd_val(entry) & _PAGE_PRESENT) ? 0 : -EAGAIN;
			goto out_unlock;
		}
	}
#endif
	ptep = pte_offset_map_lock(mm, pmd, base, &ptl);
	if (!ptep) {
		error = -EAGAIN;
		goto out_unlock;
	}
	for (i = 0; i < LKL_QUARTET_PAGES; i++) {
		unsigned long slot = base + i * PAGE_SIZE;
		unsigned long pfn, candidate;
		pte_t entry = ptep_get(ptep + i);
		struct vm_area_struct *vma;
		struct page *page;

		slots[i].old_pte = entry;
		if (!pte_present(entry))
			continue;
		slots[i].present = true;
		present++;
		pfn = pte_pfn(entry);
		candidate = pfn >= i ? pfn - i : ~0UL;
		if (present == 1)
			owner = candidate;
		if ((candidate & (LKL_QUARTET_PAGES - 1)) || candidate != owner)
			direct = false;

		vma = vma_lookup(mm, slot);
		if (!vma || (vma->vm_flags & (VM_PFNMAP | VM_IO |
			VM_HUGETLB)) || userfaultfd_armed(vma)) {
			lkl_quartet_note_scan(6, i, pfn, vma ? vma->vm_flags : 0);
			error = -EOPNOTSUPP;
			goto scan_fail;
		}
		mixed |= !!(vma->vm_flags & VM_MIXEDMAP);
		slots[i].vma = vma;
		if (vma->vm_flags & (VM_SHARED | VM_MAYSHARE)) {
			shared = true;
			slots[i].shared = true;
		}
		page = vm_normal_page(vma, slot, entry);
		if (!page && ((vma->vm_flags & VM_MIXEDMAP) ||
			      !is_zero_pfn(pfn))) {
			lkl_quartet_note_scan(7, i, pfn, vma->vm_flags);
			error = -EOPNOTSUPP;
			goto scan_fail;
		}
		if (page && folio_maybe_dma_pinned(page_folio(page))) {
			lkl_quartet_note_scan(8, i, pfn, vma->vm_flags);
			error = -EOPNOTSUPP;
			goto scan_fail;
		}
		if (page) {
			get_page(page);
			slots[i].old_page = page;
		}
	}
	pte_unmap_unlock(ptep, ptl);
	if (!present || direct) {
		error = 0;
		goto release_sources;
	}
	/* A refcounted MIXEDMAP page is safe to project if the entire
	 * granule is already direct, but must never be migrated or copied:
	 * its owning subsystem, not the VMA, controls its lifetime. */
	if (mixed) {
		lkl_quartet_note_scan(6, 0, owner, VM_MIXEDMAP);
		error = -EOPNOTSUPP;
		goto release_sources;
	}
#ifdef CONFIG_LKL_EXT_USER_THP
	if (shared) {
		quartet_trace_stage(&trace, Q_SPLIT);
		error = lkl_quartet_split_large_shared(slots);
		if (error < 0)
			goto out_unlock;
		if (error) {
			memset(slots, 0, sizeof(slots));
			quartet_trace_stage(&trace, Q_SCAN);
			owner = 0;
			present = 0;
			direct = true;
			shared = false;
			goto rescan;
		}
	}
#endif
	quartet_trace_stage(&trace, Q_ANON_VMA);
	for (i = 0; i < LKL_QUARTET_PAGES; i++) {
		if (slots[i].present && !slots[i].shared &&
		    anon_vma_prepare(slots[i].vma)) {
			error = -ENOMEM;
			goto release_sources;
		}
	}

	if (shared) {
		unsigned int rest = 0;

		quartet_trace_stage(&trace, Q_RECOLOUR);
		error = lkl_quartet_recolour_shared(mm, base, slots, &block, &trace);
		if (error) {
			if (error == -EOPNOTSUPP)
				atomic_long_inc(&lkl_quartet_shared_mixed);
			goto release_sources;
		}
		for (i = 0; i < LKL_QUARTET_PAGES; i++)
			rest += slots[i].present;
		if (!rest) {			/* only shared slots: moved, the other block pages go back */
			for (i = 0; i < LKL_QUARTET_PAGES; i++)
				if (!slots[i].moved)
					put_page(block + i);
			goto release_sources;
		}
	}

	if (!block) {
		quartet_trace_stage(&trace, Q_ALLOC);
		block = alloc_pages(GFP_HIGHUSER_MOVABLE, LKL_QUARTET_ORDER);
		if (!block) {
			error = -ENOMEM;
			goto release_sources;
		}
		split_page(block, LKL_QUARTET_ORDER);
	}
	quartet_trace_stage(&trace, Q_CHARGE);
	/* Own every unused destination before the first charge can fail. */
	for (i = 0; i < LKL_QUARTET_PAGES; i++)
		if (!slots[i].moved)
			slots[i].new_page = block + i;
	for (i = 0; i < LKL_QUARTET_PAGES; i++) {
		struct folio *folio;

		if (!slots[i].present)
			continue;
		folio = page_folio(slots[i].new_page);
		error = mem_cgroup_charge(folio, mm, GFP_HIGHUSER_MOVABLE);
		if (error) {
			error = -ENOMEM;
			goto release_new;
		}
		folio_throttle_swaprate(folio, GFP_HIGHUSER_MOVABLE);
	}

	quartet_trace_stage(&trace, Q_COMMIT);
	mmu_notifier_range_init(&range, MMU_NOTIFY_CLEAR, 0, mm, base,
		base + LKL_QUARTET_SIZE);
	mmu_notifier_invalidate_range_start(&range);
	invalidating = true;

	for (i = 0; i < LKL_QUARTET_PAGES; i++) {
		unsigned long slot = base + i * PAGE_SIZE;
		struct folio *folio;

		if (!slots[i].present)
			continue;
		folio = page_folio(slots[i].new_page);
		if (slots[i].old_page) {
			if (copy_mc_user_highpage(slots[i].new_page,
					slots[i].old_page, slot, slots[i].vma)) {
				error = -EHWPOISON;
				goto invalidate_end;
			}
			kmsan_copy_page_meta(slots[i].new_page, slots[i].old_page);
		} else {
			clear_user_highpage(slots[i].new_page, slot);
		}
		__folio_mark_uptodate(folio);
	}

	error = lkl_quartet_get_pmd(mm, base, &pmd);
	if (error) {
		error = -EAGAIN;
		goto invalidate_end;
	}
	ptep = pte_offset_map_lock(mm, pmd, base, &ptl);
	if (!ptep) {
		error = -EAGAIN;
		goto invalidate_end;
	}
	for (i = 0; i < LKL_QUARTET_PAGES; i++) {
		if (slots[i].moved)	/* its PTE was rewritten by the migration itself */
			continue;
		if (!pte_same(ptep_get(ptep + i), slots[i].old_pte)) {
			error = -EAGAIN;
			goto commit_fail;
		}
		if (slots[i].old_page &&
		    folio_maybe_dma_pinned(page_folio(slots[i].old_page))) {
			error = -EOPNOTSUPP;
			goto commit_fail;
		}
	}

	for (i = 0; i < LKL_QUARTET_PAGES; i++) {
		struct vm_area_struct *vma = slots[i].vma;
		struct page *old = slots[i].old_page;
		struct page *page = slots[i].new_page;
		struct folio *folio, *old_folio;
		unsigned long slot = base + i * PAGE_SIZE;
		pte_t entry;

		if (!slots[i].present)
			continue;
		folio = page_folio(page);
		flush_cache_page(vma, slot, pte_pfn(slots[i].old_pte));
		ptep_clear_flush(vma, slot, ptep + i);
		if (old) {
			old_folio = page_folio(old);
			folio_remove_rmap_pte(old_folio, old, vma);
			if (!folio_test_anon(old_folio)) {
				dec_mm_counter(mm, mm_counter_file(old_folio));
				inc_mm_counter(mm, MM_ANONPAGES);
			}
		} else {
			ksm_might_unmap_zero_page(mm, slots[i].old_pte);
			inc_mm_counter(mm, MM_ANONPAGES);
		}
		folio_add_new_anon_rmap(folio, vma, slot, RMAP_EXCLUSIVE);
		folio_add_lru_vma(folio, vma);
		entry = mk_pte(page, vma->vm_page_prot);
		if (pte_young(slots[i].old_pte))
			entry = pte_mkyoung(entry);
		if (pte_dirty(slots[i].old_pte))
			entry = pte_mkdirty(entry);
		if (pte_write(slots[i].old_pte) ||
		    ((vma->vm_flags & (VM_WRITE | VM_SHARED)) == VM_WRITE))
			entry = pte_mkwrite(pte_mkdirty(entry), vma);
		if (pte_soft_dirty(slots[i].old_pte))
			entry = pte_mksoft_dirty(entry);
		if (pte_uffd_wp(slots[i].old_pte))
			entry = pte_mkuffd_wp(entry);
		set_pte_at(mm, slot, ptep + i, entry);
		slots[i].installed = true;
	}
	error = 0;
commit_fail:
	pte_unmap_unlock(ptep, ptl);

invalidate_end:
	mmu_notifier_invalidate_range_end(&range);
	invalidating = false;
release_new:
	for (i = 0; i < LKL_QUARTET_PAGES; i++)
		if (slots[i].new_page && !slots[i].installed)
			put_page(slots[i].new_page);
release_sources:
	quartet_trace_stage(&trace, Q_CLEANUP);
	for (i = 0; i < LKL_QUARTET_PAGES; i++) {
		if (!slots[i].old_page)
			continue;
		if (slots[i].installed) {
			free_swap_cache(page_folio(slots[i].old_page));
			folio_put(page_folio(slots[i].old_page));
		}
		folio_put(page_folio(slots[i].old_page));
	}
out_unlock:
	if (invalidating)
		mmu_notifier_invalidate_range_end(&range);
	quartet_trace_record(trace.stage, lkl_cpu_acct_tsc() - trace.stamp, trace.locked);
	quartet_claim(serial, &trace, false);
out_trace:
	current_thread_info()->quartet_trace = prior_trace;
	spin_lock(&quartet_active_lock);
	list_del(&trace.link);
	spin_unlock(&quartet_active_lock);
	return error;

scan_fail:
	pte_unmap_unlock(ptep, ptl);
	goto release_sources;
}
long lkl_quartet_async_eagain_count(void)
{
	return atomic_long_read(&lkl_quartet_async_eagain);
}
