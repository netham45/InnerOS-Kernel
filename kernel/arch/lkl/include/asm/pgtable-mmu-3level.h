/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Derived from arch/um/include/asm/pgtable.h
 */
#ifndef _LKL_PGTABLE_MMU_3_LEVEL_H
#define _LKL_PGTABLE_MMU_3_LEVEL_H

#include <asm/page.h>
#define __HAVE_ARCH_PTEP_MODIFY_PROT_TRANSACTION
#include <asm-generic/pgtable-nop4d.h>
#include <linux/mm_types.h>
#include <asm/ext_user_mm.h>

#ifndef CONFIG_64BIT
#error Not supported bittness for LKL MMU.
#endif

#define _PAGE_PRESENT	0x001
#define _PAGE_NEWPAGE	0x002
#define _PAGE_NEWPROT	0x004
#define _PAGE_RW	0x020
#define _PAGE_USER	0x040
#define _PAGE_ACCESSED	0x080
#define _PAGE_DIRTY	0x100
#ifdef CONFIG_LKL_EXT_USER_THP
/* Software PMDs retain the x86 layout's unused PS bit; no table carries it. */
#define _PAGE_PSE	0x200
/* A temporarily invalid leaf still owns its folio until split completes. */
#define _PAGE_PMD_INVALID	0x008
#define _PAGE_NX	0x800	/* software-only: present user entry cannot execute */
#endif
/* If _PAGE_PRESENT is clear, we use these: */
#define _PAGE_PROTNONE	0x010	/* if the user mapped it with PROT_NONE; pte_present gives true */
#define _PAGE_SWP_EXCLUSIVE	0x400

/*
 * External users expose the native x86-64 47-bit user address range.  Four
 * levels prevent addresses above 512 GiB from aliasing low PGD entries.
 */
#define USER_PTRS_PER_PGD 256
#define FIRST_USER_ADDRESS	0UL

#define PGDIR_SHIFT	39
#define PGDIR_SIZE	(1UL << PGDIR_SHIFT)
#define PGDIR_MASK	(~(PGDIR_SIZE-1))

#define PUD_SHIFT	30
#define PUD_SIZE	(1UL << PUD_SHIFT)
#define PUD_MASK	(~(PUD_SIZE-1))

#define PMD_SHIFT	21
#define PMD_SIZE	(1UL << PMD_SHIFT)
#define PMD_MASK	(~(PMD_SIZE-1))
#ifdef CONFIG_LKL_EXT_USER_THP
/* fs/proc/task_mmu.c (pagemap_scan_thp_entry) and friends name the PMD-sized page HPAGE_SIZE; x86 defines it in its asm/page.h, the LKL arch had no hugetlb. */
#define HPAGE_SHIFT	PMD_SHIFT
#define HPAGE_SIZE	(1UL << HPAGE_SHIFT)
#define HPAGE_MASK	(~(HPAGE_SIZE - 1))
#endif

/*
 * entries per page directory level
 */
#define PTRS_PER_PTE 512
#define PTRS_PER_PMD 512
#define PTRS_PER_PUD 512
#define PTRS_PER_PGD 512

#define pte_ERROR(e) \
		pr_err("%s:%d: bad pte %p(%016lx).\n", __FILE__, __LINE__, &(e), \
			pte_val(e))
#define pmd_ERROR(e) \
		pr_err("%s:%d: bad pmd %p(%016lx).\n", __FILE__, __LINE__, &(e), \
			pmd_val(e))
#define pud_ERROR(e) \
		pr_err("%s:%d: bad pud %p(%016lx).\n", __FILE__, __LINE__, &(e), \
			pud_val(e))
#define pgd_ERROR(e) \
		pr_err("%s:%d: bad pgd %p(%016lx).\n", __FILE__, __LINE__, &(e), \
			pgd_val(e))
#define p4d_none(x)	(!(p4d_val(x) & ~_PAGE_NEWPAGE))
#define p4d_bad(x)	((p4d_val(x) & (~PAGE_MASK & ~_PAGE_USER)) != _KERNPG_TABLE)
#define p4d_present(x)	(p4d_val(x) & _PAGE_PRESENT)
#define p4d_populate(mm, p4d, pud) \
	set_p4d(p4d, __p4d(_PAGE_TABLE + __pa(pud)))

#define set_p4d(p4dptr, p4dval) (*(p4dptr) = (p4dval))

static inline void p4d_clear(p4d_t *p4d)
{
	set_p4d(p4d, __p4d(_PAGE_NEWPAGE));
}

#define p4d_page(p4d) phys_to_page(p4d_val(p4d) & PAGE_MASK)
#define p4d_pgtable(p4d) ((pud_t *) __va(p4d_val(p4d) & PAGE_MASK))

#define pud_none(x)	(!(pud_val(x) & ~_PAGE_NEWPAGE))
#define	pud_bad(x)	((pud_val(x) & (~PAGE_MASK & ~_PAGE_USER)) != _KERNPG_TABLE)
#define pud_present(x)	(pud_val(x) & _PAGE_PRESENT)
#define pud_populate(mm, pud, pmd) \
	set_pud(pud, __pud(_PAGE_TABLE + __pa(pmd)))

#define set_pud(pudptr, pudval) (*(pudptr) = (pudval))

static inline void pud_clear(pud_t *pud)
{
	set_pud(pud, __pud(_PAGE_NEWPAGE));
}

#define pud_page(pud) phys_to_page(pud_val(pud) & PAGE_MASK)
#define pud_pgtable(pud) ((pmd_t *) __va(pud_val(pud) & PAGE_MASK))

static inline unsigned long pte_pfn(pte_t pte)
{
	return phys_to_pfn(pte_val(pte));
}

typedef unsigned long phys_t;

static inline pte_t pfn_pte(unsigned long page_nr, pgprot_t pgprot)
{
	pte_t pte;
	phys_t phys = pfn_to_phys(page_nr);

	pte_set_val(pte, phys, pgprot);
	return pte;
}

static inline pmd_t pfn_pmd(unsigned long page_nr, pgprot_t pgprot)
{
	return __pmd((page_nr << PAGE_SHIFT) | pgprot_val(pgprot));
}

#define set_pmd(pmdptr, pmdval) (*(pmdptr) = (pmdval))
#ifndef CONFIG_LKL_EXT_USER_THP
/* Preserve the original PTE/PMD constructor macros in non-THP kernels. */
#define pte_pfn(x) phys_to_pfn(pte_val(x))
#define pfn_pte(pfn, prot) __pte(pfn_to_phys(pfn) | pgprot_val(prot))
#define pfn_pmd(pfn, prot) __pmd(pfn_to_phys(pfn) | pgprot_val(prot))
#endif
#define pmd_pfn(pmd) (pmd_val(pmd) >> PAGE_SHIFT)

extern pgd_t swapper_pg_dir[PTRS_PER_PGD];

/* zero page used for uninitialized stuff */
extern void *empty_zero_page;

/* Just any arbitrary offset to the start of the vmalloc VM area: the
 * current 8MB value just means that there will be a 8MB "hole" after the
 * physical memory until the kernel virtual memory starts.  That means that
 * any out-of-bounds memory accesses will hopefully be caught.
 * The vmalloc() routines leaves a hole of 4kB between each vmalloced
 * area for the same reason. ;)
 */

extern unsigned long memory_end;

#define __va_space (8*1024*1024)

#define VMALLOC_OFFSET	(__va_space)
extern unsigned long lkl_vmalloc_start;		/* bootmem.c: memory_end + 8 MiB unless the host places the window (host_ops.vmalloc_base) */
#define VMALLOC_START (lkl_vmalloc_start)
// TODO:
#define PKMAP_BASE (((TASK_SIZE - 2 * PAGE_SIZE) - LAST_PKMAP * PAGE_SIZE) & PMD_MASK)
/*
 * Hosted kernel aliases (vmalloc, init_mm) must fit in the KVA that the
 * target's host_mem reserves (CONFIG_LKL_VMALLOC_WINDOW_MB: 4 GiB on FreeBSD,
 * 576 MiB on the PS5: 2,500 task stacks and 256 MiB for the rest).
 */
#define LKL_VMALLOC_WINDOW	((unsigned long)CONFIG_LKL_VMALLOC_WINDOW_MB << 20)
#define VMALLOC_END	(VMALLOC_START + LKL_VMALLOC_WINDOW)
#define MODULES_VADDR	VMALLOC_START
#define MODULES_END	VMALLOC_END
#define MODULES_LEN	(MODULES_VADDR - MODULES_END)

#define _PAGE_TABLE	(_PAGE_PRESENT | _PAGE_RW | _PAGE_USER | _PAGE_ACCESSED | _PAGE_DIRTY)
#define _KERNPG_TABLE	(_PAGE_PRESENT | _PAGE_RW | _PAGE_ACCESSED | _PAGE_DIRTY)
#define _PAGE_CHG_MASK	(PAGE_MASK | _PAGE_ACCESSED | _PAGE_DIRTY)
#define __PAGE_KERNEL_EXEC                                              \
	 (_PAGE_PRESENT | _PAGE_RW | _PAGE_DIRTY | _PAGE_ACCESSED)
#define PAGE_NONE	__pgprot(_PAGE_PROTNONE | _PAGE_ACCESSED)
#ifdef CONFIG_LKL_EXT_USER_THP
#define PAGE_SHARED	__pgprot(_PAGE_PRESENT | _PAGE_RW | _PAGE_USER | _PAGE_ACCESSED | _PAGE_NX)
#define PAGE_COPY	__pgprot(_PAGE_PRESENT | _PAGE_USER | _PAGE_ACCESSED | _PAGE_NX)
#define PAGE_READONLY	__pgprot(_PAGE_PRESENT | _PAGE_USER | _PAGE_ACCESSED | _PAGE_NX)
#define PAGE_SHARED_EXEC	__pgprot(_PAGE_PRESENT | _PAGE_RW | _PAGE_USER | _PAGE_ACCESSED)
#define PAGE_COPY_EXEC	__pgprot(_PAGE_PRESENT | _PAGE_USER | _PAGE_ACCESSED)
#define PAGE_READONLY_EXEC PAGE_COPY_EXEC
#else
#define PAGE_SHARED	__pgprot(_PAGE_PRESENT | _PAGE_RW | _PAGE_USER | _PAGE_ACCESSED)
#define PAGE_COPY	__pgprot(_PAGE_PRESENT | _PAGE_USER | _PAGE_ACCESSED)
#define PAGE_READONLY	__pgprot(_PAGE_PRESENT | _PAGE_USER | _PAGE_ACCESSED)
#define PAGE_SHARED_EXEC PAGE_SHARED
#define PAGE_COPY_EXEC PAGE_COPY
#define PAGE_READONLY_EXEC PAGE_READONLY
#endif
#define PAGE_KERNEL	__pgprot(_PAGE_PRESENT | _PAGE_RW | _PAGE_DIRTY | _PAGE_ACCESSED)
#define PAGE_KERNEL_EXEC	__pgprot(__PAGE_KERNEL_EXEC)

/*
 * ZERO_PAGE is a global shared page that is always zero: used
 * for zero-mapped memory areas etc..
 */
#define ZERO_PAGE(vaddr) virt_to_page(empty_zero_page)


#define pmd_none(x)	(!((unsigned long)pmd_val(x) & ~_PAGE_NEWPAGE))
#ifdef CONFIG_LKL_EXT_USER_THP
#define pmd_leaf(x)	(!!(pmd_val(x) & _PAGE_PSE))
#define pmd_trans_huge(x)	pmd_leaf(x)
#define pmd_bad(x)	(!pmd_leaf(x) && \
	((pmd_val(x) & (~PAGE_MASK & ~_PAGE_USER)) != _KERNPG_TABLE))
#define pmd_present(x)	(!!(pmd_val(x) & \
	(_PAGE_PRESENT | _PAGE_PROTNONE | _PAGE_PMD_INVALID)))
#else
#define pmd_bad(x)	((pmd_val(x) & (~PAGE_MASK & ~_PAGE_USER)) != _KERNPG_TABLE)
#define pmd_present(x)	(pmd_val(x) & _PAGE_PRESENT)
#endif
#define pmd_clear(xp)	do { pmd_val(*(xp)) = _PAGE_NEWPAGE; } while (0)

#define pmd_newpage(x)  (pmd_val(x) & _PAGE_NEWPAGE)
#define pmd_mkuptodate(x) (pmd_val(x) &= ~_PAGE_NEWPAGE)

#define pud_newpage(x)  (pud_val(x) & _PAGE_NEWPAGE)
#define pud_mkuptodate(x) (pud_val(x) &= ~_PAGE_NEWPAGE)

#define p4d_newpage(x)  (p4d_val(x) & _PAGE_NEWPAGE)
#define p4d_mkuptodate(x) (p4d_val(x) &= ~_PAGE_NEWPAGE)

#define pmd_page(pmd) phys_to_page(pmd_val(pmd) & PAGE_MASK)

#ifdef CONFIG_LKL_EXT_USER_THP
static inline int pmd_read(pmd_t pmd)
{
	return (pmd_val(pmd) & (_PAGE_PRESENT | _PAGE_USER | _PAGE_PROTNONE)) ==
	       (_PAGE_PRESENT | _PAGE_USER);
}

static inline int pmd_exec(pmd_t pmd)
{
	return pmd_read(pmd) && !(pmd_val(pmd) & _PAGE_NX);
}

#define pmd_write pmd_write
static inline int pmd_write(pmd_t pmd)
{
	return (pmd_val(pmd) & (_PAGE_PRESENT | _PAGE_RW)) ==
	       (_PAGE_PRESENT | _PAGE_RW) &&
	       !(pmd_val(pmd) & _PAGE_PROTNONE);
}

#define pmd_young pmd_young
static inline int pmd_young(pmd_t pmd)
{
	return !!(pmd_val(pmd) & _PAGE_ACCESSED);
}

#define pmd_dirty pmd_dirty
static inline int pmd_dirty(pmd_t pmd)
{
	return !!(pmd_val(pmd) & _PAGE_DIRTY);
}

static inline pmd_t pmd_mkhuge(pmd_t pmd)
{
	return __pmd(pmd_val(pmd) | _PAGE_PSE);
}

static inline pmd_t pmd_mkdirty(pmd_t pmd)
{
	return __pmd(pmd_val(pmd) | _PAGE_DIRTY);
}

static inline pmd_t pmd_mkclean(pmd_t pmd)
{
	return __pmd(pmd_val(pmd) & ~_PAGE_DIRTY);
}

static inline pmd_t pmd_mkyoung(pmd_t pmd)
{
	return __pmd(pmd_val(pmd) | _PAGE_ACCESSED);
}

static inline pmd_t pmd_mkold(pmd_t pmd)
{
	return __pmd(pmd_val(pmd) & ~_PAGE_ACCESSED);
}

static inline pmd_t pmd_mkwrite_novma(pmd_t pmd)
{
	return __pmd(pmd_val(pmd) | _PAGE_RW);
}

static inline pmd_t pmd_mkwrite(pmd_t pmd, struct vm_area_struct *vma)
{
	return pmd_mkwrite_novma(pmd);
}
#define pmd_mkwrite pmd_mkwrite

static inline pmd_t pmd_wrprotect(pmd_t pmd)
{
	return __pmd(pmd_val(pmd) & ~_PAGE_RW);
}

static inline pmd_t pmd_modify(pmd_t pmd, pgprot_t newprot)
{
	return __pmd((pmd_val(pmd) & (_PAGE_CHG_MASK | _PAGE_PSE)) |
		     pgprot_val(newprot));
}

static inline pmd_t pmd_mkinvalid(pmd_t pmd)
{
	return __pmd((pmd_val(pmd) & ~_PAGE_PRESENT) | _PAGE_PMD_INVALID);
}

static inline int pmd_same(pmd_t a, pmd_t b)
{
	return !((pmd_val(a) ^ pmd_val(b)) & ~_PAGE_NEWPAGE);
}
#define __HAVE_ARCH_PMD_SAME

/* The deposited PTE page is owned by the PMD's ptdesc until withdraw. */
#define arch_needs_pgtable_deposit() (true)

#define mk_pmd(page, prot) pfn_pmd(page_to_pfn(page), prot)

/* set_pmd() is for table installation; every user leaf goes through here. */
static inline void set_pmd_at(struct mm_struct *mm, unsigned long address,
			      pmd_t *pmdp, pmd_t pmd)
{
	lkl_ext_user_pmd_update(mm, address, READ_ONCE(*pmdp), pmd);
	WRITE_ONCE(*pmdp, pmd);
}

#define __HAVE_ARCH_PMDP_HUGE_GET_AND_CLEAR
static inline pmd_t pmdp_huge_get_and_clear(struct mm_struct *mm,
					    unsigned long address, pmd_t *pmdp)
{
	pmd_t old = READ_ONCE(*pmdp);

	lkl_ext_user_pmd_clear(mm, address, old);
	pmd_clear(pmdp);
	return old;
}

#define pmdp_establish generic_pmdp_establish

/* Accessed bit of a PMD leaf: software OR native, both cleared, no flush (lkl_ext_user_native_young; the generic pair would go through set_pmd_at and a range flush). */
#define __HAVE_ARCH_PMDP_TEST_AND_CLEAR_YOUNG
int lkl_ext_user_pmdp_test_and_clear_young(struct vm_area_struct *vma,
					   unsigned long address, pmd_t *pmdp);
static inline int pmdp_test_and_clear_young(struct vm_area_struct *vma,
					    unsigned long address, pmd_t *pmdp)
{
	return lkl_ext_user_pmdp_test_and_clear_young(vma, address, pmdp);
}

#define __HAVE_ARCH_PMDP_CLEAR_YOUNG_FLUSH
static inline int pmdp_clear_flush_young(struct vm_area_struct *vma,
					 unsigned long address, pmd_t *pmdp)
{
	return lkl_ext_user_pmdp_test_and_clear_young(vma, address, pmdp);
}

static inline void update_mmu_cache_pmd(struct vm_area_struct *vma,
					unsigned long address, pmd_t *pmdp)
{
	/* No guest hardware TLB; the host projects after the fault returns. */
}
#endif

#define pte_page(x) pfn_to_page(pte_pfn(x))

#define pte_present(x)	pte_get_bits(x, (_PAGE_PRESENT | _PAGE_PROTNONE))

void mmap_pages_for_ptes(unsigned long va, unsigned int nr, pte_t pte);
void munmap_page_for_pte(unsigned long addr, pte_t *xp);
void munmap_kernel_page_for_pte(unsigned long addr, pte_t *xp);

struct mm_struct;
extern struct mm_struct init_mm;

/*
 * lazy: the PTE belongs to a kernel mapping (init_mm: vmalloc, vm_map_ram, per-CPU aliases).  The hosted alias is then removed at once but other CPUs may keep
 * a cached translation of it until flush_tlb_kernel_range (tlbflush.h), which Linux's vunmap path makes before it hands the address out again.  Every other
 * mapping is unmapped synchronously.
 */
static inline void lkl_pte_clear(struct mm_struct *mm, unsigned long addr,
				 pte_t *xp, bool lazy)
{
	if (lkl_ext_user_pte_clear(mm, addr, *xp))
		goto clear;
	if (pte_present(*xp)) {
		if (lazy)
			munmap_kernel_page_for_pte(addr, xp);
		else
			munmap_page_for_pte(addr, xp);
	}
clear:
	pte_set_val(*(xp), 0, __pgprot(_PAGE_NEWPAGE));
}

static inline void pte_clear(struct mm_struct *mm, unsigned long addr, pte_t *xp)
{
	lkl_pte_clear(mm, addr, xp, mm == &init_mm);
}

/*
 * =================================
 * Flags checking section.
 * =================================
 */

static inline int pte_none(pte_t pte)
{
	return pte_is_zero(pte);
}

/*
 * The following only work if pte_present() is true.
 * Undefined behaviour if not..
 */
static inline int pte_read(pte_t pte)
{
	return ((pte_get_bits(pte, _PAGE_USER)) &&
	       !(pte_get_bits(pte, _PAGE_PROTNONE)));
}

static inline int pte_exec(pte_t pte)
{
#ifdef CONFIG_LKL_EXT_USER_THP
	return pte_read(pte) && !(pte_get_bits(pte, _PAGE_NX));
#else
	return ((pte_get_bits(pte, _PAGE_USER)) &&
	       !(pte_get_bits(pte, _PAGE_PROTNONE)));
#endif
}

static inline int pte_write(pte_t pte)
{
	return ((pte_get_bits(pte, _PAGE_RW)) &&
	       !(pte_get_bits(pte, _PAGE_PROTNONE)));
}

static inline int pte_dirty(pte_t pte)
{
	return pte_get_bits(pte, _PAGE_DIRTY);
}

static inline int pte_young(pte_t pte)
{
	return pte_get_bits(pte, _PAGE_ACCESSED);
}

static inline int pte_newpage(pte_t pte)
{
	return pte_get_bits(pte, _PAGE_NEWPAGE);
}

static inline int pte_newprot(pte_t pte)
{
	return(pte_present(pte) && (pte_get_bits(pte, _PAGE_NEWPROT)));
}

/*
 * =================================
 * Flags setting section.
 * =================================
 */

static inline pte_t pte_mknewprot(pte_t pte)
{
	pte_set_bits(pte, _PAGE_NEWPROT);
	return pte;
}

static inline pte_t pte_mkclean(pte_t pte)
{
	pte_clear_bits(pte, _PAGE_DIRTY);
	return pte;
}

static inline pte_t pte_mkold(pte_t pte)
{
	pte_clear_bits(pte, _PAGE_ACCESSED);
	return pte;
}

static inline pte_t pte_wrprotect(pte_t pte)
{
	if (likely(pte_get_bits(pte, _PAGE_RW)))
		pte_clear_bits(pte, _PAGE_RW);
	else
		return pte;
	return pte_mknewprot(pte);
}

static inline pte_t pte_mkread(pte_t pte)
{
	if (unlikely(pte_get_bits(pte, _PAGE_USER)))
		return pte;
	pte_set_bits(pte, _PAGE_USER);
	return pte_mknewprot(pte);
}

static inline pte_t pte_mkdirty(pte_t pte)
{
	pte_set_bits(pte, _PAGE_DIRTY);
	return pte;
}

static inline pte_t pte_mkyoung(pte_t pte)
{
	pte_set_bits(pte, _PAGE_ACCESSED);
	return pte;
}

static inline pte_t pte_mkwrited(pte_t pte, struct vm_area_struct *vma)
{
	if (unlikely(pte_get_bits(pte,  _PAGE_RW)))
		return pte;
	pte_set_bits(pte, _PAGE_RW);
	return pte_mknewprot(pte);
}

static inline pte_t pte_mkwrite_novma(pte_t pte)
{
	if (unlikely(pte_get_bits(pte,  _PAGE_RW)))
		return pte;
	pte_set_bits(pte, _PAGE_RW);
	return pte_mknewprot(pte);
}

static inline int pte_swp_exclusive(pte_t pte)
{
	return pte_get_bits(pte, _PAGE_SWP_EXCLUSIVE);
}

static inline pte_t pte_swp_mkexclusive(pte_t pte)
{
	pte_set_bits(pte, _PAGE_SWP_EXCLUSIVE);
	return pte;
}

static inline pte_t pte_swp_clear_exclusive(pte_t pte)
{
	pte_clear_bits(pte, _PAGE_SWP_EXCLUSIVE);
	return pte;
}

/* A newly installed Linux PTE does not revoke an existing native grant.
 * Removal/downgrade is queued by the PTE hooks instead.
 */
#define update_mmu_cache_range(vmf, vma, address, ptep, nr) do { } while (0)

static inline pte_t pte_mkuptodate(pte_t pte)
{
	pte_clear_bits(pte, _PAGE_NEWPAGE);
	if (pte_present(pte))
		pte_clear_bits(pte, _PAGE_NEWPROT);
	return pte;
}

static inline pte_t pte_mknewpage(pte_t pte)
{
	pte_set_bits(pte, _PAGE_NEWPAGE);
	return pte;
}

static inline void __set_pte(pte_t *pteptr, pte_t pteval)
{
	pte_copy(*pteptr, pteval);

	/* If it's a swap entry, it needs to be marked _PAGE_NEWPAGE so
	 * fix_range knows to unmap it.  _PAGE_NEWPROT is specific to
	 * mapped pages.
	 */

	*pteptr = pte_mknewpage(*pteptr);
	if (pte_present(*pteptr))
		*pteptr = pte_mknewprot(*pteptr);
}

static inline pte_t __pte_next_pfn(pte_t pte)
{
	return __pte(pte_val(pte) + (1UL << PFN_PTE_SHIFT));
}

static inline void __set_ptes(struct mm_struct *mm, unsigned long addr,
		pte_t *ptep, pte_t pte, unsigned int nr)
{
	unsigned int i;
	bool external, mapping_changed = false;

	external = lkl_ext_user_pte_update(mm, addr, ptep, pte, nr);
	/*
	 * Legacy LKL aliases only init/ordinary hosted mms. External-user PTEs
	 * are projected into their worker and must never occupy this supervisor
	 * virtual address.
	 */
	if (!external) {
		for (i = 0; i < nr; i++) {
			if (!!pte_present(ptep[i]) != !!pte_present(pte) ||
			    (pte_present(pte) &&
			     pte_pfn(ptep[i]) != pte_pfn(pte) + i)) {
				mapping_changed = true;
				break;
			}
		}
		if (mapping_changed) {
			for (i = 0; i < nr; i++) {
				if (pte_present(ptep[i]))
					lkl_pte_clear(mm, addr + i * PAGE_SIZE, &ptep[i], false);
			}
			if (pte_present(pte))
				mmap_pages_for_ptes(addr, nr, pte);
		}
	}

	for (;;) {
		__set_pte(ptep, pte);
		if (--nr == 0)
			break;
		ptep++;
		pte = __pte_next_pfn(pte);
	}
}
#define set_ptes(mm, addr, ptep, pte, nr) __set_ptes(mm, addr, ptep, pte, nr)

/*
 * Accessed bit (memory-design 3.6.1): a native mapping's loads and stores set the accessed bit of the NATIVE entry, never this one.  Young = software OR native, and
 * both are cleared.  The software bit is cleared in place, not through set_ptes: the translation did not change, so nothing is queued and cached user-access
 * translations stay valid.  No flush, like x86 Linux (a translation another CPU still caches only delays the next mark).
 */
#define __HAVE_ARCH_PTEP_TEST_AND_CLEAR_YOUNG
static inline int ptep_test_and_clear_young(struct vm_area_struct *vma,
					    unsigned long address, pte_t *ptep)
{
	pte_t pte = READ_ONCE(*ptep);
	int young = pte_young(pte);

	if (young)
		WRITE_ONCE(*ptep, pte_mkold(pte));
	if (pte_get_bits(pte, _PAGE_PRESENT) &&
	    lkl_ext_user_native_young(vma->vm_mm, address, PAGE_SIZE))
		young = 1;
	return young;
}

#define __HAVE_ARCH_PTEP_CLEAR_YOUNG_FLUSH
static inline int ptep_clear_flush_young(struct vm_area_struct *vma,
					 unsigned long address, pte_t *ptep)
{
	return ptep_test_and_clear_young(vma, address, ptep);
}

/* A file page leaving the table keeps the native accessed bit in the returned entry (zap marks the folio accessed from it). */
#define __HAVE_ARCH_PTEP_GET_AND_CLEAR
pte_t lkl_ext_user_ptep_get_and_clear(struct mm_struct *mm, unsigned long address, pte_t *ptep);
static inline pte_t ptep_get_and_clear(struct mm_struct *mm,
				       unsigned long address, pte_t *ptep)
{
	return lkl_ext_user_ptep_get_and_clear(mm, address, ptep);
}
static inline pte_t ptep_modify_prot_start(struct vm_area_struct *vma,
		unsigned long addr, pte_t *ptep)
{
	(void)vma;
	(void)addr;
	/*
	 * LKL PTEs have no asynchronous hardware updater.  Keeping the old PTE
	 * present also lets the external-user projection observe an atomic
	 * present-to-present permission change instead of a transient unmap.
	 */
	return READ_ONCE(*ptep);
}

static inline void ptep_modify_prot_commit(struct vm_area_struct *vma,
		unsigned long addr, pte_t *ptep, pte_t old_pte, pte_t pte)
{
	(void)old_pte;
	__set_ptes(vma->vm_mm, addr, ptep, pte, 1);
}

#define __HAVE_ARCH_PTE_SAME
static inline int pte_same(pte_t pte_a, pte_t pte_b)
{
	return !((pte_val(pte_a) ^ pte_val(pte_b)) & ~_PAGE_NEWPAGE);
}

/*
 * Conversion functions: convert a page and protection to a page entry,
 * and a page entry and page directory to the page they refer to.
 */

#define phys_to_page(phys) pfn_to_page(phys_to_pfn(phys))
#define __virt_to_page(virt) phys_to_page(__pa(virt))
#define page_to_phys(page) pfn_to_phys(page_to_pfn(page))
#define virt_to_page(addr) __virt_to_page((const unsigned long) addr)

#define mk_pte(page, pgprot) \
	({ pte_t pte;					\
							\
	pte_set_val(pte, page_to_phys(page), (pgprot));	\
	if (pte_present(pte))				\
		pte_mknewprot(pte_mknewpage(pte));	\
	pte; })

static inline pte_t pte_modify(pte_t pte, pgprot_t newprot)
{
	pte_set_val(pte, (pte_val(pte) & _PAGE_CHG_MASK), newprot);
	return pte;
}

/*
 * the pmd page can be thought of an array like this: pmd_t[PTRS_PER_PMD]
 *
 * this macro returns the index of the entry in the pmd page which would
 * control the given virtual address
 */
#ifdef CONFIG_LKL_EXT_USER_THP
#define pmd_page_vaddr(pmd) ({ BUG_ON(pmd_leaf(pmd)); \
	(unsigned long)__va(pmd_val(pmd) & PAGE_MASK); })
#else
#define pmd_page_vaddr(pmd) ((unsigned long) __va(pmd_val(pmd) & PAGE_MASK))
#endif

#define update_mmu_cache(vma, address, ptep) do { } while (0)

/* Encode and de-code a swap entry */
#define __swp_type(x)			(((x).val >> 5) & 0x1f)
#define __swp_offset(x)			((x).val >> 11)

#define __swp_entry(type, offset) \
	((swp_entry_t) { ((type) << 5) | ((offset) << 11) })
#define __pte_to_swp_entry(pte) \
	((swp_entry_t) { pte_val(pte_mkuptodate(pte)) })
#define __swp_entry_to_pte(x)		((pte_t) { (x).val })

#endif // _LKL_PGTABLE_MMU_3_LEVEL_H
