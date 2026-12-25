/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_EXT_USER_MM_H
#define _ASM_LKL_EXT_USER_MM_H

#include <linux/errno.h>
#include <linux/list.h>
#include <linux/types.h>

struct address_space;
struct file;
struct mm_struct;
struct mmu_gather_batch;
struct page;
struct folio;
struct lkl_external_task;
struct task_struct;
struct vm_area_struct;

#define LKL_EXT_USER_PROJECT_GRANULE (4UL * 1024)
#define LKL_EXT_USER_LAYOUT_GRANULE (4UL * 1024)
#define LKL_EXT_USER_GROUP_PAGES 1U
#define LKL_EXT_USER_MIGRATION_INVALIDATION	(1U << 1)
/* Genuine try_to_unmap_one() CLEAR: the rmap walker does not own mmap_lock. */
#define LKL_EXT_USER_RMAP_CLEAR_INVALIDATION	(1U << 2)
/* Drain-only notifications require a site-specific safety proof. */
#define LKL_EXT_USER_RELAXED_INVALIDATION	(1U << 4)
/* The caller defers the revocation to try_to_unmap_flush(): the PTE hooks queue it, START and END do nothing. */
#define LKL_EXT_USER_BATCHED_INVALIDATION	(1U << 5)

/* A copy_page_range() notification, distinct from other protection changes. */
#if defined(LKL_MM_DIAG) && LKL_MM_DIAG
#define LKL_EXT_USER_FORK_INVALIDATION	(1U << 3)
#else
#define LKL_EXT_USER_FORK_INVALIDATION	0
#endif
#define LKL_EXT_USER_DIAG_PRINTK 0

int lkl_ext_user_mm_init(struct task_struct *task, struct mm_struct *mm);
void lkl_ext_user_mm_destroy(struct mm_struct *mm);
void lkl_ext_user_exit_mmap(struct mm_struct *mm);
int lkl_ext_user_mm_profile_snapshot(u64 *notifiers_live, u64 *init_failures);
#ifdef LKL_MM_INIT_FAIL_TEST
bool lkl_ext_user_mm_init_fail_test(void);
#endif
bool lkl_ext_user_mm_managed(struct mm_struct *mm);
int lkl_ext_user_mm_projection_lock_info(struct mm_struct *mm, s32 *owner_pid, u32 *owner_state, u32 *waiters, u64 *id);

bool lkl_ext_user_mm_native_projected(struct mm_struct *mm);
/* Include in-progress failed release: vmspace can be NULL before native death. */
bool lkl_ext_user_rmap_reclaim_requires_ack(struct mm_struct *mm);
bool lkl_ext_user_rmap_lazy_native4k(struct mm_struct *mm);
bool lkl_ext_user_mm_native_attached(struct mm_struct *mm);

struct vm_area_struct;


int lkl_ext_user_flush_mm(struct mm_struct *mm, bool defer_on_eagain);

#ifdef CONFIG_ARCH_WANT_BATCHED_UNMAP_TLB_FLUSH
struct arch_tlbflush_unmap_batch;
/* Before the PTL is taken; may sleep.  True: the task's batch has room for mm, and mm's queue has room for more revocations. */
bool lkl_ext_user_batch_prepare(struct mm_struct *mm);
void lkl_ext_user_batch_add(struct arch_tlbflush_unmap_batch *batch, struct mm_struct *mm);
/* On return no program reaches a page unmapped since the last flush.  Sleeps. */
void lkl_ext_user_batch_flush(struct arch_tlbflush_unmap_batch *batch);
#endif

/* May be queried immediately after dropping a PTE lock; never under it. */
bool lkl_ext_user_projection_near_full(struct mm_struct *mm);
bool lkl_ext_user_tlb_revoke_ready(struct mm_struct *mm);
/* A failed native shootdown retains pages until the last projector dies. */
void lkl_ext_user_free_deferred_gather_batches(struct mmu_gather_batch *batches);
void lkl_ext_user_defer_gather_batches(struct mm_struct *mm,
				      struct mmu_gather_batch *batches);

bool lkl_ext_user_pte_update(struct mm_struct *mm, unsigned long address,
			     pte_t *old, pte_t first, unsigned int count);
bool lkl_ext_user_pte_clear(struct mm_struct *mm, unsigned long address,
			    pte_t old);
#ifdef CONFIG_LKL_EXT_USER_THP
bool lkl_ext_user_pmd_update(struct mm_struct *mm, unsigned long address,
			    pmd_t old, pmd_t new);
bool lkl_ext_user_pmd_clear(struct mm_struct *mm, unsigned long address,
			   pmd_t old);
#endif
void lkl_ext_user_tlb_flush(struct mm_struct *mm, unsigned long start,
			    unsigned long end);
/* Read and clear the native accessed bit of [address, address + length) in every projector of mm (PTE lock held; never sleeps).  True when one was set. */
bool lkl_ext_user_native_young(struct mm_struct *mm, unsigned long address,
			       unsigned long length);

int lkl_ext_user_prepare_unmap(struct mm_struct *mm, unsigned long start,
			       unsigned long end);

int lkl_ext_user_write_task(struct task_struct *task, unsigned long address,
			    const void *from, unsigned long size);

#endif /* _ASM_LKL_EXT_USER_MM_H */
