/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_TLBBATCH_H
#define _ASM_LKL_TLBBATCH_H

/*
 * Reclaim and migration unmap many pages before any of them is written out, copied or freed (mm/rmap.c try_to_unmap_flush()).  Clearing a PTE queues its native revocation
 * in the mm; what a task still owes is only the list of the mms it did that to.  Each is held by mm_count until its queue was drained.
 */
#define LKL_TLBBATCH_MMS 32

struct mm_struct;

struct arch_tlbflush_unmap_batch {
	unsigned int count;
	struct mm_struct *mm[LKL_TLBBATCH_MMS];
};

#endif
