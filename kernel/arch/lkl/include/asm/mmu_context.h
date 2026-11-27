/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_MMU_CONTEXT_H
#define _ASM_LKL_MMU_CONTEXT_H

#ifdef CONFIG_MMU
static inline void switch_mm(struct mm_struct *prev, struct mm_struct *next,
		      struct task_struct *tsk) {
	// No-op for LKL as it doesn't support multiple user-mode address spaces.
}

struct mm_struct;
struct task_struct;
int lkl_ext_user_mm_init(struct task_struct *task, struct mm_struct *mm);
void lkl_ext_user_mm_destroy(struct mm_struct *mm);
static inline int lkl_init_new_context(struct task_struct *task,
				       struct mm_struct *mm)
{
	return lkl_ext_user_mm_init(task, mm);
}
#define init_new_context lkl_init_new_context

static inline void lkl_destroy_context(struct mm_struct *mm)
{
	lkl_ext_user_mm_destroy(mm);
}
#define destroy_context lkl_destroy_context

/* The LDT is copied with the mm (fork, CLONE_VM sharing keeps the one mm); see ext_user/ldt.c. */
int lkl_ldt_dup(struct mm_struct *oldmm, struct mm_struct *mm);
static inline int arch_dup_mmap(struct mm_struct *oldmm, struct mm_struct *mm)
{
	return lkl_ldt_dup(oldmm, mm);
}
#define arch_dup_mmap arch_dup_mmap
/* asm-generic/mm_hooks.h defines arch_dup_mmap unconditionally, so its other two no-op hooks are repeated here. */
static inline void arch_exit_mmap(struct mm_struct *mm)
{
}

static inline bool arch_vma_access_permitted(struct vm_area_struct *vma,
		bool write, bool execute, bool foreign)
{
	return true;
}
#include <asm-generic/mmu_context.h>

#else
#include <asm-generic/nommu_context.h>
#endif

#endif /* _ASM_LKL_MMU_CONTEXT_H */
