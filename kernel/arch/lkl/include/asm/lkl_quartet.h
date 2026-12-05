/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_QUARTET_H
#define _ASM_LKL_QUARTET_H

#include <linux/gfp.h>
#include <linux/mm_types.h>
#include <linux/page-flags.h>
struct mm_struct;
struct folio;
struct mempolicy;
struct page;
struct vm_fault;
struct seq_file;


#define LKL_QUARTET_ORDER	2
#define LKL_QUARTET_PAGES	(1U << LKL_QUARTET_ORDER)
#define LKL_QUARTET_SIZE	(PAGE_SIZE << LKL_QUARTET_ORDER)
#ifdef CONFIG_LKL_EXT_USER_QUARTET
#include <linux/errno.h>
#include <linux/list.h>
#include <linux/spinlock_types.h>
#include <linux/wait.h>

struct lkl_quartet_serial {
	spinlock_t lock;
	struct list_head claims;
	wait_queue_head_t claim_wait;
};

struct lkl_quartet_serial *lkl_ext_user_quartet_serial(struct mm_struct *mm);

#define PG_lkl_quartet PG_arch_1

static inline bool PageLklQuartet(const struct page *page)
{
	return test_bit(PG_lkl_quartet, &page->flags);
}

static inline void SetPageLklQuartet(struct page *page)
{
	set_bit(PG_lkl_quartet, &page->flags);
}

static inline void ClearPageLklQuartet(struct page *page)
{
	clear_bit(PG_lkl_quartet, &page->flags);
}

struct page *lkl_quartet_cache_alloc(gfp_t gfp);
struct page *lkl_quartet_cache_alloc_mpol(gfp_t gfp,
	struct mempolicy *mpol, pgoff_t ilx, int nid);
void lkl_quartet_cache_remove(struct folio *folio);
void lkl_quartet_count_shared_unaligned(void);
void lkl_quartet_count_cache_fallback(void);
long lkl_quartet_shared_unaligned_count(void);
long lkl_quartet_shared_mixed_count(void);
long lkl_quartet_cache_orphans_count(void);
long lkl_quartet_cache_fallback_count(void);
long lkl_quartet_recoloured_count(void);
long lkl_quartet_async_eagain_count(void);
#ifdef CONFIG_LKL_EXT_USER_THP
long lkl_quartet_recolour_large_split_ok_count(void);
long lkl_quartet_recolour_large_split_fail_count(void);
#endif
void lkl_quartet_refusal_get(long out[6]);
void lkl_quartet_note_lookup(long why, unsigned int slot, unsigned long pfn, unsigned long vm_flags);

vm_fault_t lkl_quartet_anon_fault(struct vm_fault *vmf, bool *handled);
int lkl_quartet_rehome(struct mm_struct *mm, unsigned long base);
/* The granule has another live rehome owner; wait with mmap_lock dropped. */
#define LKL_QUARTET_REHOME_CLAIMED	(-EALREADY)
int lkl_quartet_wait_claim(struct mm_struct *mm, unsigned long address);
void lkl_quartet_note_lru_drain(void);
void lkl_quartet_note_folio_wait(bool writeback);
void lkl_quartet_trace_show(struct seq_file *m);
void lkl_quartet_trace_reclaim(void);
void lkl_quartet_note_migrate_pinned(struct folio *folio, int expected);
void lkl_quartet_note_migrate_mapped(struct folio *folio);
void lkl_quartet_note_migrate_lock_busy(void);
#endif

#endif /* _ASM_LKL_QUARTET_H */
