/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_QUARTET_H
#define _ASM_LKL_QUARTET_H

#include <linux/gfp.h>
#include <linux/mm_types.h>
#include <linux/page-flags.h>
struct folio;
struct mempolicy;
struct page;
struct vm_fault;


#define LKL_QUARTET_ORDER	2
#define LKL_QUARTET_PAGES	(1U << LKL_QUARTET_ORDER)
#define LKL_QUARTET_SIZE	(PAGE_SIZE << LKL_QUARTET_ORDER)
#ifdef CONFIG_LKL_EXT_USER_QUARTET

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

struct lkl_quartet_cache_group;
/* ERR_PTR(-EEXIST) means another builder owns this index; -ENOMEM means OOM. */
struct lkl_quartet_cache_group *lkl_quartet_cache_begin(
	struct address_space *mapping, pgoff_t first, gfp_t gfp);
void lkl_quartet_cache_added(struct lkl_quartet_cache_group *group,
	unsigned int slot);
void lkl_quartet_cache_finish(struct lkl_quartet_cache_group *group);
struct folio *lkl_quartet_cache_take(struct address_space *mapping,
	pgoff_t index, bool *lru_enqueued);
void lkl_quartet_cache_complete(struct address_space *mapping,
	pgoff_t index, struct folio *folio, bool inserted);

struct page *lkl_quartet_cache_alloc(gfp_t gfp);
struct page *lkl_quartet_cache_alloc_mpol(gfp_t gfp,
	struct mempolicy *mpol, pgoff_t ilx, int nid);
void lkl_quartet_cache_swapout(struct folio *folio);
bool lkl_quartet_cache_swapin(struct address_space *mapping, pgoff_t index,
	struct folio *folio);
bool lkl_quartet_cache_is_swap_owner(struct address_space *mapping,
	pgoff_t index, struct folio *folio);
void lkl_quartet_cache_remove(struct folio *folio);
void lkl_quartet_cache_publish_reclaim(struct address_space *mapping,
	struct folio *folio);
void lkl_quartet_count_cache_fallback(void);
void lkl_quartet_count_shared_mixed(void);
long lkl_quartet_shared_mixed_count(void);
long lkl_quartet_cache_orphans_count(void);
long lkl_quartet_cache_fallback_count(void);
void lkl_quartet_refusal_get(long out[6]);
void lkl_quartet_note_lookup(long why, unsigned int slot, unsigned long pfn, unsigned long vm_flags);

vm_fault_t lkl_quartet_anon_fault(struct vm_fault *vmf, bool *handled);
#endif

#endif /* _ASM_LKL_QUARTET_H */
