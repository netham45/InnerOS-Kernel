/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_SHMEM_STATS_H
#define _ASM_LKL_SHMEM_STATS_H

/*
 * Why shmem returned (or is about to return) an allocation-class error, read out of /proc/lkl_shmem.  Cheap atomic counters plus the caller of the
 * most recent event per cause (printed with %pS), for the guest-side "fbdev-shmem: Failed to setup emulation (ret=-12)" investigation.  Built with CONFIG_LKL_EXT_USER_QUARTET:
 * the counters cost one atomic increment on an error path.
 */
enum lkl_shmem_cause {
	LKL_SHMEM_ALLOC_FOLIO,		/* shmem_alloc_and_add_folio: the page allocator returned no folio -> -ENOMEM */
	LKL_SHMEM_MEMCG_CHARGE,		/* mem_cgroup_charge refused the new folio */
	LKL_SHMEM_ACCT_SIZE,		/* shmem_file_setup: shmem_acct_size (vm_enough_memory) refused -> -ENOMEM */
	LKL_SHMEM_ACCT_BLOCKS,		/* shmem_inode_acct_blocks refused (reported as -ENOSPC) */
	LKL_SHMEM_GET_FOLIO_NOMEM,	/* shmem_get_folio_gfp returns -ENOMEM to its caller (any cause above, swapin included) */
	LKL_SHMEM_GET_FOLIO_NOSPC,	/* ... returns -ENOSPC */
	LKL_SHMEM_NCAUSES
};

void lkl_shmem_note(enum lkl_shmem_cause cause, unsigned long ip);

#endif
