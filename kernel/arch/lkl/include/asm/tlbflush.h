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
static inline void flush_tlb_kernel_range(unsigned long start,
					  unsigned long end)
{
}

#endif
