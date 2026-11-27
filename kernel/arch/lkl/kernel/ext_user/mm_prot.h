/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The native protection a fault service may project for a present PTE.  Pure (no kernel types) so tests/core_mm_host.c can run it.
 *
 * x86 has no write-only or execute-only mapping: a present, accessible page is readable.  Linux agrees: a PROT_WRITE-only VMA has no VM_READ
 * but its PTE is built readable (PAGE_COPY) and a read fault on it is allowed (access_error() tests vma_is_accessible(), i.e. R|W|X).  The
 * native side (core/mm/mm_proj.c one_op) therefore refuses a MAP without READ.  READ is thus granted whenever the VMA is accessible at all,
 * never derived from VM_READ alone: stripping it for a write-only VMA produced a WRITE-only MAP, one_op answered -EINVAL and the kernel
 * panicked ("LKL synchronous projection failed: -22") on a user-controlled state.
 *
 * pte_prot: what the PTE grants (READ present, WRITE only when dirty+writable, EXEC), vma_r/w/x: VM_READ/WRITE/EXEC, write_fault: the access.
 * Returns 0 when nothing may be mapped (PROT_NONE VMA, or a PTE that grants nothing).
 */
#ifndef LKL_EXT_USER_MM_PROT_H
#define LKL_EXT_USER_MM_PROT_H

static inline u32 lkl_kernel_fault_prot(u32 pte_prot, bool vma_r, bool vma_w, bool vma_x, bool write_fault)
{
	u32 prot = pte_prot;

#ifdef LKL_TEST_REFUSED_MAP
	/* Test kernels only (KCFLAGS=-DLKL_TEST_REFUSED_MAP=1): the old, wrong rule, so a MAP the core must refuse can be produced on purpose. */
	if (!vma_r)
		prot &= ~LKL_EXT_USER_PROT_READ;
#else
	if (!(vma_r || vma_w || vma_x))
		prot &= ~LKL_EXT_USER_PROT_READ;
#endif
	if (!vma_w || !write_fault)
		prot &= ~LKL_EXT_USER_PROT_WRITE;
	if (!vma_x)
		prot &= ~LKL_EXT_USER_PROT_EXEC;
	return prot;
}

#endif
