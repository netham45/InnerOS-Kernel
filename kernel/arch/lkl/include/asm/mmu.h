/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_MMU_H
#define _ASM_LKL_MMU_H

#ifndef __ASSEMBLY__
struct lkl_ext_mm;
struct lkl_ldt;
typedef struct {
	unsigned long end_brk;
	void *vdso;
	struct lkl_ext_mm *ext_user;
	struct lkl_ldt *ldt;		/* modify_ldt state (ext_user/ldt.c); written under mmap_write_lock */
	unsigned long long ldt_serial;	/* 0 = no LDT; changes with every write (lock-free peek at entry) */
#ifdef CONFIG_BINFMT_ELF_FDPIC
	unsigned long exec_fdpic_loadmap;
	unsigned long interp_fdpic_loadmap;
#endif
} mm_context_t;
#endif

#endif /* _ASM_LKL_MMU_H */
