// SPDX-License-Identifier: GPL-2.0
#include <linux/mm.h>
#include <linux/pgtable.h>
#include <asm/ext_user.h>
#include <asm/host_ops.h>
#include <asm/page.h>
#include <asm/vmalloc.h>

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
		 * External mms, including bootstrap mms on large-granule hosts,
		 * own their user page tables. Preserve legacy supervisor aliases
		 * only before external activation on PAGE_SIZE-granule hosts.
		 */
		if (lkl_ext_user_active() || lkl_host_page_size() > PAGE_SIZE) {
			memset(pgd, 0, USER_PTRS_PER_PGD * sizeof(*pgd));
			memcpy(pgd + USER_PTRS_PER_PGD,
			       swapper_pg_dir + USER_PTRS_PER_PGD,
			       (PTRS_PER_PGD - USER_PTRS_PER_PGD) * sizeof(*pgd));
		} else
			memcpy(pgd, swapper_pg_dir, sizeof(swapper_pg_dir));
	}

	return pgd;
}

unsigned long lkl_host_page_size(void)
{
	unsigned long size = PAGE_SIZE;

	if (lkl_ops->host_page_size)
		size = lkl_ops->host_page_size();
	BUG_ON(size < PAGE_SIZE || !is_power_of_2(size) ||
	       size % PAGE_SIZE != 0);
	return size;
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
	unsigned long granule = lkl_host_page_size();
	void *res;

	/* Large-granule hosts already expose the physical-memory direct map. */
	if (granule > PAGE_SIZE && va == pa)
		return;
	if (!IS_ALIGNED(va, granule) || !IS_ALIGNED(pg_off, granule) ||
	    !IS_ALIGNED(size, granule)) {
		pr_err("unaligned hosted alias va=%#lx pa=%#lx offset=%#lx size=%#lx granule=%#lx nr=%u\n",
		       va, pa, pg_off, size, granule, nr);
		dump_stack();
		BUG();
	}
	res = lkl_ops->shmem_mmap((void *)va, pg_off, size, prot);
	BUG_ON(res != (void *)va);
}

void munmap_page_for_pte(unsigned long addr, pte_t *xp)
{
	unsigned long granule = lkl_host_page_size();
	unsigned int slot = (addr & (granule - 1)) >> PAGE_SHIFT;
	unsigned int count = granule >> PAGE_SHIFT;
	pte_t *base = xp - slot;

	if (granule > PAGE_SIZE && addr == (xp->pte & PAGE_MASK))
		return;
	/* Keep the alias until the final authoritative slot is removed. */
	for (unsigned int i = 0; i < count; i++)
		if (i != slot && pte_present(base[i]))
			return;
	BUG_ON(lkl_ops->munmap((void *)ALIGN_DOWN(addr, granule), granule) != 0);
}
