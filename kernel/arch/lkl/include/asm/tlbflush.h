/* SPDX-License-Identifier: GPL-2.0 */

#ifndef __UM_TLBFLUSH_H
#define __UM_TLBFLUSH_H

#include <linux/mm.h>
#include <asm/ext_user.h>
#include <asm/ext_user_mm.h>

static inline void flush_tlb_mm(struct mm_struct *mm)
{
	/* The mm can belong to another ABI, or still hold exec's high staging VMA. */
	lkl_ext_user_tlb_flush(mm, 0, LKL_EXT_USER_TASK_SIZE);
}
static inline void flush_tlb_range(struct vm_area_struct *vma,
				   unsigned long start, unsigned long end)
{
	lkl_ext_user_tlb_flush(vma->vm_mm, start, end);
}
static inline void flush_tlb_page(struct vm_area_struct *vma,
				  unsigned long address)
{
	lkl_ext_user_tlb_flush(vma->vm_mm, address, address + PAGE_SIZE);
}

#ifdef CONFIG_ARCH_WANT_BATCHED_UNMAP_TLB_FLUSH
static inline bool arch_tlbbatch_should_defer(struct mm_struct *mm)
{
	return lkl_ext_user_batch_prepare(mm);
}

/* PTL held: the PTE hook has queued the revocation of this address. */
static inline void arch_tlbbatch_add_pending(struct arch_tlbflush_unmap_batch *batch,
					     struct mm_struct *mm, unsigned long uaddr)
{
	lkl_ext_user_batch_add(batch, mm);
}

static inline void arch_tlbbatch_flush(struct arch_tlbflush_unmap_batch *batch)
{
	lkl_ext_user_batch_flush(batch);
}

/* PTL held, so nothing can be revoked here.  Every caller ends with a notifier END or a gather flush, which drains the mm's queue, this batch's part included. */
static inline void arch_flush_tlb_batched_pending(struct mm_struct *mm)
{
}
#endif

void lkl_kernel_tlb_flush(unsigned long start, unsigned long end);

/*
 * Kernel mappings (init_mm) are unmapped lazily (pte_clear -> munmap_kernel_page_for_pte): the hosted alias is gone at once, other CPUs may still hold a cached
 * translation until this call, which Linux's vunmap path (vunmap_range, __purge_vmap_area_lazy, vm_unmap_aliases, percpu depopulate) makes before the address is
 * handed out again.  The host waits for every CPU to drop the translations, so the caller must run with interrupts enabled (every caller on Linux does: the
 * IPI based flushes of other architectures need it too).
 */
static inline void flush_tlb_kernel_range(unsigned long start,
					  unsigned long end)
{
	lkl_kernel_tlb_flush(start, end);
}

#endif
