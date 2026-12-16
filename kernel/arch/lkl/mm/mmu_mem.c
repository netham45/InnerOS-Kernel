// SPDX-License-Identifier: GPL-2.0
#include <linux/mm.h>
#include <linux/pgtable.h>
#include <asm/ext_user.h>
#include <asm/host_ops.h>
#include <asm/page.h>


pgd_t swapper_pg_dir[PTRS_PER_PGD];

static const pgprot_t protection_map[16] = {
	[VM_NONE]						= PAGE_NONE,
	[VM_READ]						= PAGE_READONLY,
	[VM_WRITE]						= PAGE_COPY,
	[VM_WRITE | VM_READ]			= PAGE_COPY,
	[VM_EXEC]						= PAGE_READONLY_EXEC,
	[VM_EXEC | VM_READ]				= PAGE_READONLY_EXEC,
	[VM_EXEC | VM_WRITE]			= PAGE_COPY_EXEC,
	[VM_EXEC | VM_WRITE | VM_READ]	= PAGE_COPY_EXEC,
	[VM_SHARED]						= PAGE_NONE,
	[VM_SHARED | VM_READ]			= PAGE_READONLY,
	[VM_SHARED | VM_WRITE]			= PAGE_SHARED,
	[VM_SHARED | VM_WRITE | VM_READ] = PAGE_SHARED,
	[VM_SHARED | VM_EXEC]			= PAGE_READONLY_EXEC,
	[VM_SHARED | VM_EXEC | VM_READ]	 = PAGE_READONLY_EXEC,
	[VM_SHARED | VM_EXEC | VM_WRITE] = PAGE_SHARED_EXEC,
	[VM_SHARED | VM_EXEC | VM_WRITE | VM_READ] = PAGE_SHARED_EXEC
};
DECLARE_VM_GET_PAGE_PROT


pgd_t *pgd_alloc(struct mm_struct *mm)
{
	pgd_t *pgd = (pgd_t *)__get_free_page(GFP_KERNEL);

	if (pgd) {
		/*
		 * External mms own their user page tables.  Preserve legacy
		 * supervisor aliases only before external activation.
		 */
		if (lkl_ext_user_active()) {
			memset(pgd, 0, USER_PTRS_PER_PGD * sizeof(*pgd));
			memcpy(pgd + USER_PTRS_PER_PGD,
			       swapper_pg_dir + USER_PTRS_PER_PGD,
			       (PTRS_PER_PGD - USER_PTRS_PER_PGD) * sizeof(*pgd));
		} else
			memcpy(pgd, swapper_pg_dir, sizeof(swapper_pg_dir));
	}

	return pgd;
}


void mmap_pages_for_ptes(unsigned long va, unsigned int nr, pte_t pte)
{
	/*
	 * Hosted kernel aliases (init_mm/vmalloc data) are never executed: this
	 * build has no modules, BPF JIT, kprobes or ftrace trampolines, and user
	 * projections never use this path.  Prospero refuses RWX here.
	 */
	enum lkl_prot prot = LKL_PROT_READ | LKL_PROT_WRITE;
	unsigned long pa = pte.pte & PAGE_MASK;
	unsigned long pg_off = pa - (ARCH_PFN_OFFSET << PAGE_SHIFT);
	unsigned long size = PAGE_SIZE * nr;
	void *res;

	res = lkl_ops->shmem_mmap((void *)va, pg_off, size, prot);
	BUG_ON(res != (void *)va);
}

void munmap_page_for_pte(unsigned long addr, pte_t *xp)
{
	BUG_ON(lkl_ops->munmap((void *)ALIGN_DOWN(addr, PAGE_SIZE), PAGE_SIZE) != 0);
}

/*
 * Unmap the hosted alias of a PTE of init_mm.  With a host that has the lazy pair the other CPUs may keep a cached translation until lkl_kernel_tlb_flush covers the
 * address; Linux's vunmap path guarantees that call before it hands the address out again (flush_tlb_kernel_range, mm/vmalloc.c), and the host maps no address again
 * before it has been flushed.  Without the pair the plain munmap is synchronous.
 */
void munmap_kernel_page_for_pte(unsigned long addr, pte_t *xp)
{
	if (!lkl_ops->munmap_lazy || !lkl_ops->tlb_flush_kernel) {
		munmap_page_for_pte(addr, xp);
		return;
	}
	BUG_ON(lkl_ops->munmap_lazy((void *)ALIGN_DOWN(addr, PAGE_SIZE), PAGE_SIZE) != 0);
}

/* flush_tlb_kernel_range: every CPU drops what munmap_kernel_page_for_pte left cached in [start, end). */
void lkl_kernel_tlb_flush(unsigned long start, unsigned long end)
{
	if (lkl_ops->munmap_lazy && lkl_ops->tlb_flush_kernel)
		lkl_ops->tlb_flush_kernel(start, end);
}
