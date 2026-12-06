/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_QUARTET_H
#define _ASM_LKL_QUARTET_H

#include <linux/mm_types.h>
struct vm_fault;


#define LKL_QUARTET_ORDER	2
#define LKL_QUARTET_PAGES	(1U << LKL_QUARTET_ORDER)
#define LKL_QUARTET_SIZE	(PAGE_SIZE << LKL_QUARTET_ORDER)
#ifdef CONFIG_LKL_EXT_USER_QUARTET

void lkl_quartet_count_shared_mixed(void);
long lkl_quartet_shared_mixed_count(void);
void lkl_quartet_refusal_get(long out[6]);
void lkl_quartet_note_lookup(long why, unsigned int slot, unsigned long pfn, unsigned long vm_flags);

vm_fault_t lkl_quartet_anon_fault(struct vm_fault *vmf, bool *handled);
#endif

#endif /* _ASM_LKL_QUARTET_H */
