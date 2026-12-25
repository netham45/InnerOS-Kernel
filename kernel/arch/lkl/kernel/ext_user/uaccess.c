// SPDX-License-Identifier: GPL-2.0
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/mutex.h>
#include <linux/futex.h>
#include <linux/highmem.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/pagemap.h>
#include <linux/pgtable.h>
#include <linux/printk.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/oom.h>
#include <linux/swap.h>
#include <asm/cpu.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include <asm/ext_user.h>
#include <asm/ext_user_cpu_held.h>
#include <asm/futex.h>
#include <asm/hostshm.h>
#include <asm/virtgpu_export.h>

#include "uaccess_policy.h"
#include "uaccess_knobs.h"

/* Count only accesses which ultimately succeeded after a fault the former
 * one-shot walker would have reported as EFAULT. */
static atomic_long_t lkl_ext_user_recovered_nopte = ATOMIC_LONG_INIT(0);
static atomic_long_t lkl_ext_user_recovered_oom = ATOMIC_LONG_INIT(0);

struct lkl_ext_user_page {
	struct mm_struct *mm;
	struct page *page;
	void *address;
	struct lkl_hostshm_pin pin; /* PFNMAP memfd: no struct page, cache or dirty accounting */
	unsigned long window_pfn;	/* pin.owner == LKL_WINDOW_PIN: the PTE's PFN until lkl_ext_user_window_resolve() turns it into address */
	bool atomic;
	bool locked;	/* mmap_lock is read-held by this mapping (an atomic access may map lockless: uaccess_fair.h) */
	unsigned long switches;	/* lockless window: nvcsw+nivcsw at the start (canary) */
#ifdef CONFIG_LKL_SMP
	spinlock_t *ptl;
	pte_t *ptep;	/* NULL when ptl protects a PMD leaf. */
	bool cached;	/* no page reference: the PTE keeps the page while its lock is held */
#endif
};

/*
 * pin.owner value of a virtio-gpu host-visible-region (blob) page: VM_IO|VM_PFNMAP|VM_MIXEDMAP, the PFN is a window address and not a RAM page, so a copy goes through the page's
 * kernel address that the core resolves (lkl_hostshm_window_kaddr).  There is nothing to unpin: the caller holds the VMA's mmap_lock, the VMA holds the GEM object and the GEM
 * object holds the blob's window slot (the driver unmaps it only after the last VMA is gone).  An atomic access cannot hold the lock, so it never gets one: it may only
 * use a kernel address the same task's sleepable access resolved earlier under the same mm generation (lkl_ext_user_window_cache_*); without one -EFAULT, and the
 * caller's sleepable retry resolves it, so the atomic retry after it succeeds exactly as Linux expects for a page that was not present.
 */
#define LKL_WINDOW_PIN ((struct lkl_hostshm *)1UL)

#include "uaccess_fair.h"

/*
 * External entry state is deliberately not inherited by native io_uring
 * workers. Only Linux's explicit io_thread clone marker binds their managed
 * mm for uaccess; host syscall service stubs also have fn but use host pointers.
 */
static enum lkl_uaccess_route lkl_ext_user_uaccess_route(void)
{
	struct mm_struct *mm = current->mm;

	return lkl_uaccess_route_of(lkl_ext_user_active(), current->thread.ext_user_uaccess, current->thread.lkl_hostcall,
				    mm && mm != &init_mm,
				    lkl_ext_user_mm_managed(mm));
}

/* True: user pointers of the current task are reached through the Linux MM (see uaccess_policy.h). */
bool lkl_ext_user_uaccess(void)
{
	return lkl_ext_user_uaccess_route() == LKL_UA_MM;
}

/* No printk in mm/fork/fault paths: the host periodically logs this count. */
/* u64 + __atomic_*: read by SNAPSHOT ext-user without the CPU lease; atomic64_t is the generic UP version (irq save/restore of the global irqs_enabled; KPI 'Host-called Linux helpers'). */
static u64 lkl_raw_pointer_rejections;

/* True (and counted): the current task has a user mm that can be reached neither through the MM route nor raw.  Unreachable today (every mm has the ext_user
 * context); the counter in the snapshot stays 0 as the runtime proof. */
bool lkl_ext_user_raw_pointer_forbidden(void)
{
	if (lkl_ext_user_uaccess_route() != LKL_UA_DENY)
		return false;
	__atomic_add_fetch(&lkl_raw_pointer_rejections, 1, __ATOMIC_RELAXED);
	return true;
}

u64 lkl_ext_user_uaccess_guard_rejections(void)
{
	return __atomic_load_n(&lkl_raw_pointer_rejections, __ATOMIC_RELAXED);
}

/* Only the diagnostic kernel counts user-copy chunks. */
#if defined(PS5_HOTPATH) && PS5_HOTPATH
static u64 lkl_uaccess_bytes, lkl_uaccess_pages;
#endif

static inline void lkl_ext_user_count_copy(unsigned long bytes)
{
#if defined(PS5_HOTPATH) && PS5_HOTPATH
#ifdef CONFIG_LKL_SMP
	__atomic_fetch_add(&lkl_uaccess_bytes, bytes, __ATOMIC_RELAXED);
	__atomic_fetch_add(&lkl_uaccess_pages, 1, __ATOMIC_RELAXED);
#else
	lkl_uaccess_bytes += bytes;
	lkl_uaccess_pages++;
#endif
#else
	(void)bytes;
#endif
}

int lkl_ext_user_uaccess_profile_snapshot(u64 *bytes, u64 *pages)
{
	if (!bytes || !pages)
		return -EINVAL;
#if defined(PS5_HOTPATH) && PS5_HOTPATH
#ifdef CONFIG_LKL_SMP
	*bytes = __atomic_load_n(&lkl_uaccess_bytes, __ATOMIC_RELAXED);
	*pages = __atomic_load_n(&lkl_uaccess_pages, __ATOMIC_RELAXED);
#else
	*bytes = READ_ONCE(lkl_uaccess_bytes);
	*pages = READ_ONCE(lkl_uaccess_pages);
#endif
	return 0;
#else
	*bytes = *pages = 0;
	return -EOPNOTSUPP;
#endif
}

int lkl_ext_user_lockless_profile_snapshot(u64 *maps, u64 *violations)
{
	if (!maps || !violations)
		return -EINVAL;
	*maps = READ_ONCE(lkl_ext_user_lockless_maps);
	*violations = READ_ONCE(lkl_ext_user_lockless_violations);
	return 0;
}

int lkl_ext_user_uaccess_selftest(void)
{
	return lkl_ext_user_rwsem_selftest(&init_mm);
}

static bool lkl_ext_user_range_ok(struct mm_struct *mm,
				 unsigned long address, unsigned long size)
{
	unsigned long limit;

	if (!mm)
		return false;
	/* setup_new_exec() records the ABI limit in the mm; fork inherits it.
	 * A zero limit is exec's temporary, architecture-wide argument window.
	 * Never use current's ABI for a page walk or a foreign child-TID write.
	 */
	limit = READ_ONCE(mm->task_size);
	if (!limit || limit > LKL_EXT_USER_TASK_SIZE)
		limit = LKL_EXT_USER_TASK_SIZE;
	return size <= limit && address <= limit - size;
}

/*
 * LKL's asm-generic cmpxchg is UP-local (IRQ exclusion only).  External
 * workers access these MAP_SHARED physical pages concurrently, so use a host
 * compiler atomic which emits a real inter-thread/inter-process operation.
 */
static __always_inline u32 lkl_phys_cmpxchg(u32 *word, u32 oldval, u32 newval)
{
	BUILD_BUG_ON(!__atomic_always_lock_free(sizeof(*word), 0));
	__atomic_compare_exchange_n(word, &oldval, newval, false,
				    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
	return oldval;
}

static bool lkl_ext_user_vma_allows(const struct vm_area_struct *vma,
				    bool write, bool execute)
{
	if (execute)
		return vma->vm_flags & VM_EXEC;
	return write ? vma->vm_flags & VM_WRITE :
		       vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC);	/* x86: any accessible page is readable */
}

/*
 * The page of guest RAM behind a present PTE, held for the copy; NULL for an invalid, window or host-physical PFN.  Also behind a driver's VM_PFNMAP mapping: GPU buffers
 * are guest pages (drivers/gpu/drm/virtio/virtgpu_gtt.c), which the DRM shmem helper maps by PFN, and a system call reads and writes them like any memory of the program
 * (a game reads its files straight into mapped Vulkan memory).  A page that nobody holds a reference on (part of an allocation that is not compound) cannot be held here.
 */
static struct page *lkl_ext_user_ram_page(pte_t pte)
{
	unsigned long pfn = pte_pfn(pte);
	struct page *page;

	if (!pfn_valid(pfn) || lkl_hostshm_pfn_window(pfn) || lkl_host_phys_pfn(pfn))
		return NULL;
	page = pte_page(pte);
	return folio_try_get(page_folio(page)) ? page : NULL;
}

#ifdef CONFIG_LKL_SMP
static pmd_t *lkl_ext_user_find_pmd(struct mm_struct *mm, unsigned long address)
{
	pgd_t *pgd = pgd_offset(mm, address);
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	pmd_t entry;

	if (pgd_none(*pgd) || pgd_bad(*pgd))
		return NULL;
	p4d = p4d_offset(pgd, address);
	if (p4d_none(*p4d) || p4d_bad(*p4d))
		return NULL;
	pud = pud_offset(p4d, address);
	if (pud_none(*pud) || pud_bad(*pud) || !pud_present(*pud))
		return NULL;
	pmd = pmd_offset(pud, address);
	entry = READ_ONCE(*pmd);
	return pmd_none(entry) || pmd_bad(entry) || !pmd_present(entry) ?
		NULL : pmd;
}

/* SMP keeps the PTL only over the non-sleeping byte access, not over
 * faulting, host window lookup, or dirty accounting. mmap_read_lock alone
 * would not exclude reclaim or fault-driven PTE changes. */
static void lkl_ext_user_walk_unlock(struct lkl_ext_user_page *mapped,
				    pte_t *ptep, spinlock_t *ptl, bool retain)
{
	if (retain) {
		mapped->ptl = ptl;
		mapped->ptep = ptep;
		return;
	}
	if (ptep)
		pte_unmap_unlock(ptep, ptl);
	else
		spin_unlock(ptl);
}

static void lkl_ext_user_unlock_ptl(struct lkl_ext_user_page *mapped)
{
	lkl_ext_user_walk_unlock(mapped, mapped->ptep, mapped->ptl, false);
}

/* Called with mmap_lock read-held. On success, leave PTL held through the
 * access. A zero generation means a freshly resolved PFN window, not a
 * cache hit. Recheck the PFN and permissions even with a matching stamp; a
 * cache hit writes only to a dirty PTE, so the page needs no accounting. */
static bool lkl_ext_user_revalidate(struct mm_struct *mm, unsigned long address,
				    bool write, unsigned long pfn, u64 generation,
				    struct lkl_ext_user_page *mapped)
{
	pmd_t *pmd = lkl_ext_user_find_pmd(mm, address);
	spinlock_t *ptl;
	pte_t *ptep;
	pte_t pte;
	bool valid;

	if (!pmd)
		return false;
#ifdef CONFIG_LKL_EXT_USER_THP
	if (pmd_trans_huge(READ_ONCE(*pmd))) {
		pmd_t entry;

		ptl = pmd_lock(mm, pmd);
		entry = *pmd;
		valid = generation && pmd_trans_huge(entry) &&
			(pmd_val(entry) & _PAGE_PRESENT) &&
			!(pmd_val(entry) & _PAGE_PMD_INVALID) &&
			pmd_read(entry) && (!write || (pmd_write(entry) && pmd_dirty(entry))) &&
			pmd_pfn(entry) + ((address & ~PMD_MASK) >> PAGE_SHIFT) == pfn &&
			lkl_ext_user_uaccess_generation(mm) == generation;
		lkl_ext_user_walk_unlock(mapped, NULL, ptl, valid);
		return valid;
	}
	if (pmd_leaf(READ_ONCE(*pmd)))
		return false;
#endif
	ptep = pte_offset_map_lock(mm, pmd, address, &ptl);
	if (!ptep)
		return false;
	pte = ptep_get(ptep);
	valid = pte_present(pte) && pte_read(pte) && (!write || (pte_write(pte) && (!generation || pte_dirty(pte)))) &&
		pte_pfn(pte) == pfn &&
		(!generation || lkl_ext_user_uaccess_generation(mm) == generation);
	lkl_ext_user_walk_unlock(mapped, ptep, ptl, valid);
	return valid;
}

/*
 * A present, ordinary RAM page of the task's own address space needs neither mmap_lock nor its VMA: this is what a native access to it costs (nothing).  Every user copy of the
 * guest used to take mmap_read_lock, so ONE thread holding mmap_lock for write (fork's dup_mmap allocates under it and can sleep in direct reclaim, a stuck swap disk made
 * that seconds) stopped every other thread of the process at its next syscall that touches user memory, a nanosleep included (docs/PS5_DISK_STALL.md).  The page table lookup is
 * the existing one (pte_offset_map_lock is safe against a concurrent table free), the PTL is retained through the transfer exactly as the mmap_lock path does, a write needs the
 * dirty bit already set (the VMA-aware path sets it) and the accessed bit is set here.  Anything unusual falls back to that path: a leaf PMD (THP), a swap / none PTE, a read-only PTE for a write,
 * an invalid or window / host-physical PFN (hostshm, virtio-gpu blob, /proc/host/phys have their own pin protocol, which needs the VMA).
 */
static bool lkl_ext_user_map_lockless(struct mm_struct *mm, unsigned long address, bool write,
				      struct lkl_ext_user_page *mapped)
{
	pmd_t *pmd = lkl_ext_user_find_pmd(mm, address);
	spinlock_t *ptl;
	struct page *page;
	pte_t *ptep;
	pte_t pte;

	if (!pmd || pmd_leaf(READ_ONCE(*pmd)))
		return false;
	ptep = pte_offset_map_lock(mm, pmd, address, &ptl);
	if (!ptep)
		return false;
	pte = ptep_get(ptep);
	page = NULL;
	if (pte_present(pte) && pte_read(pte) &&
	    (!write || (pte_write(pte) && pte_dirty(pte))))
		page = lkl_ext_user_ram_page(pte);
	if (!page) {
		pte_unmap_unlock(ptep, ptl);
		return false;
	}
	/* The copy uses the page: mark it like the VMA-aware path does.  Only the accessed bit changes, in place under the PTL (the scan clears it the same way,
	 * pgtable-mmu-3level.h), so nothing is queued and no cached translation goes stale. */
	if (!pte_young(pte))
		WRITE_ONCE(*ptep, pte_mkyoung(pte));
	lkl_ext_user_walk_unlock(mapped, ptep, ptl, true);
	mapped->mm = mm;
	mapped->page = page;
	mapped->pin.owner = NULL;
	mapped->address = kmap_local_page(page);
	mapped->atomic = false;
	mapped->locked = false;
	mapped->switches = 0;
	return true;
}
#endif

static struct page *lkl_ext_user_walk_page(struct mm_struct *mm,
					   struct vm_area_struct *vma,
					   unsigned long address,
					   bool write, bool execute, bool copy,
					   struct lkl_ext_user_page *mapped,
					   bool *blocked)
{
	spinlock_t *ptl;
	struct page *page = NULL;
#ifdef CONFIG_LKL_SMP
	pmd_t *pmd = lkl_ext_user_find_pmd(mm, address);
#else
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
#endif
	pte_t *ptep;
	pte_t pte;

#ifdef CONFIG_LKL_SMP
	if (!pmd)
		return NULL;
#else
	pgd = pgd_offset(mm, address);
	if (pgd_none(*pgd) || pgd_bad(*pgd))
		return NULL;
	p4d = p4d_offset(pgd, address);
	if (p4d_none(*p4d) || p4d_bad(*p4d))
		return NULL;
	pud = pud_offset(p4d, address);
	if (pud_none(*pud) || pud_bad(*pud) || !pud_present(*pud))
		return NULL;
	pmd = pmd_offset(pud, address);
	if (pmd_none(*pmd) || pmd_bad(*pmd) || !pmd_present(*pmd))
		return NULL;
#endif

#ifdef CONFIG_LKL_EXT_USER_THP
#ifdef CONFIG_LKL_SMP
	if (pmd_trans_huge(READ_ONCE(*pmd))) {
#else
	if (pmd_trans_huge(*pmd)) {
#endif
		ptl = pmd_lock(mm, pmd);
		if (pmd_trans_huge(*pmd) &&
		    (pmd_val(*pmd) & _PAGE_PRESENT) &&
		    !(pmd_val(*pmd) & _PAGE_PMD_INVALID) &&
		    (execute ? pmd_exec(*pmd) : pmd_read(*pmd)) &&
		    (!write || pmd_write(*pmd)) &&
		    !(vma->vm_flags & (VM_PFNMAP | VM_MIXEDMAP))) {
			unsigned long pfn = pmd_pfn(*pmd) +
				((address & ~PMD_MASK) >> PAGE_SHIFT);

			if (pfn_valid(pfn)) {
				pmd_t entry = pmd_mkyoung(*pmd);

				if (write)
					entry = pmd_mkdirty(entry);
				if (pmdp_set_access_flags(vma, address, pmd,
							  entry, write))
					update_mmu_cache_pmd(vma, address, pmd);
				page = pfn_to_page(pfn);
				get_page(page);
			}
		}
#ifdef CONFIG_LKL_SMP
		lkl_ext_user_walk_unlock(mapped, NULL, ptl, page != NULL);
#else
		spin_unlock(ptl);
#endif
		return page;
	}
	/* A non-THP leaf must never become a PTE-table pointer. */
#ifdef CONFIG_LKL_SMP
	if (pmd_leaf(READ_ONCE(*pmd)))
#else
	if (pmd_leaf(*pmd))
#endif
		return NULL;
#endif

	ptep = pte_offset_map_lock(mm, pmd, address, &ptl);
	if (!ptep)
		return NULL;
	pte = ptep_get(ptep);
	if (pte_present(pte) &&
	    (execute ? pte_exec(pte) : pte_read(pte)) &&
	    (!write || pte_write(pte))) {
		if (!(vma->vm_flags & (VM_PFNMAP | VM_MIXEDMAP)) &&
		    pfn_valid(pte_pfn(pte))) {
			page = pte_page(pte);
			get_page(page);
		} else if (copy && !execute && (vma->vm_flags & VM_PFNMAP) &&
			   (page = lkl_ext_user_ram_page(pte))) {
			/* an ordinary page from here on */
		} else if (copy && !execute && (vma->vm_flags & VM_PFNMAP) &&
			   !(vma->vm_flags & VM_MIXEDMAP)) {
			/* PTL protects the exact PFN until the non-sleeping pin is taken. */
			int ret = lkl_hostshm_user_pin(vma, address, pte_pfn(pte),
						       write, &mapped->address, &mapped->pin);

			*blocked = ret == -EAGAIN;
		} else if (copy && !execute && (vma->vm_flags & VM_PFNMAP) &&
			   lkl_virtgpu_blob_vma(vma)) {
			/* PTL is held: the core call (window lock) happens after it is dropped. */
			mapped->window_pfn = pte_pfn(pte);
			mapped->pin.owner = LKL_WINDOW_PIN;
		}
		if (page || mapped->pin.owner) {
			pte = pte_mkyoung(pte);
			if (write)
				pte = pte_mkdirty(pte);
			if (ptep_set_access_flags(vma, address, ptep, pte, write))
				update_mmu_cache(vma, address, ptep);
		}
	}
#ifdef CONFIG_LKL_SMP
	lkl_ext_user_walk_unlock(mapped, ptep, ptl,
				 page || (mapped->pin.owner &&
					  mapped->pin.owner != LKL_WINDOW_PIN));
#else
	pte_unmap_unlock(ptep, ptl);
#endif
	return page;
}

/*
 * The kernel address of a window page comes from the core, a host call that sleeps, so an ATOMIC access (pagefault_disable: futex, generic_perform_write,
 * pipe_write, iov_iter) cannot ask for it.  Linux retries such an access atomically after a sleepable fault-in succeeded, so an atomic access that always failed
 * would never finish (livelock).  The sleepable resolve therefore records pfn -> kaddr in a small per-task table; an atomic access of the same task uses an entry
 * only while the mm's uaccess generation is the one the entry was resolved under.  Every PTE clear/update and invalidation of a managed mm bumps that generation
 * (mm_pte_notifier.inc) before the VMA can go away and give its window slot back, so a zapped or replaced mapping never reaches a stale kernel address.  The
 * generation is read BEFORE the core call: a zap during the call leaves the entry unusable.  A generation-less (unmanaged) mm is never cached.
 */
static void lkl_ext_user_window_cache_store(struct mm_struct *mm, u64 generation,
					    unsigned long pfn, bool write, void *kaddr)
{
	struct lkl_window_kaddr *table = current->thread.ext_user_window;
	unsigned int i, slot = current->thread.ext_user_window_next++ % LKL_WINDOW_KADDR_SLOTS;
	u64 mm_id = lkl_ext_user_mm_identity_cpu_held(mm);

	for (i = 0; i < LKL_WINDOW_KADDR_SLOTS; i++) {
		if (table[i].mm == mm && table[i].mm_id == mm_id && table[i].pfn == pfn) {
			write |= table[i].writable && table[i].generation == generation;
			slot = i;
			break;
		}
	}
	table[slot] = (struct lkl_window_kaddr){ .mm = mm, .mm_id = mm_id, .generation = generation,
						 .pfn = pfn, .kaddr = kaddr, .writable = write };
}

static void *lkl_ext_user_window_cache_load(struct mm_struct *mm, u64 generation,
					    unsigned long pfn, bool write)
{
	struct lkl_window_kaddr *table = current->thread.ext_user_window;
	u64 mm_id = lkl_ext_user_mm_identity_cpu_held(mm);
	unsigned int i;

	for (i = 0; i < LKL_WINDOW_KADDR_SLOTS; i++) {
		if (table[i].kaddr && table[i].mm == mm && table[i].mm_id == mm_id &&
		    table[i].generation == generation && table[i].pfn == pfn &&
		    (!write || table[i].writable))
			return table[i].kaddr;
	}
	return NULL;
}

/* After the PTE walk, outside the page-table lock: a blob page gets its kernel address from the core (sleepable access) or from the per-task table of
 * addresses the core resolved earlier (atomic access).  False: the access fails with -EFAULT and nothing is held. */
static bool lkl_ext_user_window_resolve(struct mm_struct *mm,
					unsigned long address,
					struct lkl_ext_user_page *mapped,
					bool write, bool atomic)
{
	u64 generation;

	if (mapped->pin.owner != LKL_WINDOW_PIN)
		return true;
	mapped->pin.owner = NULL;
	mapped->address = NULL;
	generation = lkl_ext_user_uaccess_generation(mm);
	if (atomic) {
		if (!generation)
			return false;
		mapped->address = lkl_ext_user_window_cache_load(mm, generation, mapped->window_pfn, write);
		if (!mapped->address)
			return false;
	} else if (lkl_hostshm_window_kaddr(mapped->window_pfn, write, &mapped->address)) {
		mapped->address = NULL;
		return false;
	}
#ifdef CONFIG_LKL_SMP
	/* The host lookup can sleep. A concurrent zap may have replaced the
	 * PTE despite mmap_read_lock, so validate again before using its PFN
	 * (an atomic hit also against the generation it was resolved under). */
	if (!lkl_ext_user_revalidate(mm, address, write, mapped->window_pfn,
				     atomic ? generation : 0, mapped)) {
		mapped->address = NULL;
		return false;
	}
#endif
	if (!atomic && generation && generation == lkl_ext_user_uaccess_generation(mm))
		lkl_ext_user_window_cache_store(mm, generation, mapped->window_pfn, write, mapped->address);
	mapped->pin.owner = LKL_WINDOW_PIN;
	return true;
}

/* A successful map keeps mmap_lock (except for the UP atomic workaround).
 * SMP also retains the final PTL until the bytes have been transferred. */
static int __lkl_ext_user_map_page(struct mm_struct *mm, unsigned long address,
				 bool write, bool execute, bool fault, bool atomic,
				 bool copy, struct lkl_ext_user_page *mapped)
{
	unsigned int fault_flags = FAULT_FLAG_DEFAULT | FAULT_FLAG_USER;
	struct vm_area_struct *vma;
	vm_fault_t result;
	struct page *page;
	bool locked = true;
	unsigned long switches = 0;
	bool blocked = false;
	bool refault = false;
	bool postfault_missed = false;
	bool oom_retried = false;

	if (!lkl_ext_user_range_ok(mm, address, 1))
		return -EFAULT;

#ifdef CONFIG_LKL_SMP
	mapped->cached = false;
	if (!atomic && !execute && lkl_ext_user_map_lockless(mm, address, write, mapped))
		return 0;
#endif
	if (atomic) {
		if (lkl_ext_user_atomic_lock(mm, &locked, &switches))
			return -EFAULT;
	} else {
		mmap_read_lock(mm);
	}

	vma = vma_lookup(mm, address);
	if (!vma && fault) {
		vma = expand_stack(mm, address);
		if (!vma)
			return -EFAULT; /* expand_stack() dropped mmap_lock. */
	}
	if (!vma || !lkl_ext_user_vma_allows(vma, write, execute))
		goto error;

retry_pin:
	mapped->pin.owner = NULL;
	page = lkl_ext_user_walk_page(mm, vma, address, write, execute, copy,
				      mapped, &blocked);
	if (blocked) {
		if (atomic)
			goto error;
		/* Shrink drains its pins before unmapping/zeroing. Never wait under PTL. */
		lkl_hostshm_user_wait(vma);
		blocked = false;
		goto retry_pin;
	}
	if (!lkl_ext_user_window_resolve(mm, address, mapped, write, atomic))
		goto error;
	if (!page && !mapped->pin.owner && fault) {
		if (write)
			fault_flags |= FAULT_FLAG_WRITE;
		if (execute)
			fault_flags |= FAULT_FLAG_INSTRUCTION;
retry_fault:
		/*
		 * A successful handle_mm_fault() need not leave a PTE: another
		 * fault may have changed the swap entry, or reclaim may have
		 * removed the PTE before our walk.  Keep faulting until the walk
		 * actually pins the page (or a real fault error occurs).
		 */
		if (refault) {
			if (fatal_signal_pending(current))
				goto error;
			mmap_read_unlock(mm);
			cond_resched();
			mmap_read_lock(mm);
			vma = vma_lookup(mm, address);
			if (!vma ||
			    !lkl_ext_user_vma_allows(vma, write, execute))
				goto error;
			/* This is a new fault, not the continuation of an I/O retry. */
			fault_flags &= ~FAULT_FLAG_TRIED;
		}
		refault = true;
		result = handle_mm_fault(vma, address & PAGE_MASK,
					 fault_flags, NULL);
		if (result & VM_FAULT_COMPLETED) {
			mmap_read_lock(mm);
		} else if (result & VM_FAULT_RETRY) {
			/* ALLOW_RETRY drops mmap_lock; TRIED keeps subsequent
			 * attempts from repeatedly dropping it for the same I/O. */
			if (fatal_signal_pending(current))
				return -EFAULT;
			mmap_read_lock(mm);
			fault_flags |= FAULT_FLAG_TRIED;
			vma = vma_lookup(mm, address);
			if (!vma ||
			    !lkl_ext_user_vma_allows(vma, write, execute))
				goto error;
			refault = false;
			goto retry_fault;
		} else if (result & VM_FAULT_ERROR) {
			if (!(result & VM_FAULT_OOM))
				goto error;
			oom_retried = true;
			mmap_read_unlock(mm);
			pagefault_out_of_memory();
			cond_resched();
			if (fatal_signal_pending(current))
				return -EFAULT;
			mmap_read_lock(mm);
			vma = vma_lookup(mm, address);
			if (!vma ||
			    !lkl_ext_user_vma_allows(vma, write, execute))
				goto error;
			refault = false;
			goto retry_fault;
		}

		vma = vma_lookup(mm, address);
		if (!vma || !lkl_ext_user_vma_allows(vma, write, execute))
			goto error;
		mapped->pin.owner = NULL;
		page = lkl_ext_user_walk_page(mm, vma, address, write, execute,
					      copy, mapped, &blocked);
		if (blocked) {
			lkl_hostshm_user_wait(vma);
			blocked = false;
			goto retry_pin;
		}
		if (!lkl_ext_user_window_resolve(mm, address, mapped, write, atomic))
			goto error;
		/* A PFNMAP/MIXEDMAP page without a pinnable backing is not a
		 * transient anonymous PTE; repeating its fault cannot help. */
		if (!page && !mapped->pin.owner &&
		    !(vma->vm_flags & (VM_PFNMAP | VM_MIXEDMAP))) {
			postfault_missed = true;
			goto retry_fault;
		}
	}
	if (!page && !mapped->pin.owner)
		goto error;

	mapped->mm = mm;
	mapped->page = page;
	if (page)
		mapped->address = kmap_local_page(page);
	mapped->atomic = atomic;
	mapped->locked = locked;
	mapped->switches = switches;
	if (!mapped->address) {
#ifdef CONFIG_LKL_SMP
		lkl_ext_user_unlock_ptl(mapped);
#endif
		if (page)
			put_page(page);
		else
			lkl_hostshm_user_unpin(&mapped->pin);
		goto error;
	}
	if (unlikely(postfault_missed)) {
		long count = atomic_long_inc_return(&lkl_ext_user_recovered_nopte);

		pr_info_ratelimited("lkl-uaccess: recovered no-PTE postfault count=%ld\n",
				    count);
	}
	if (unlikely(oom_retried)) {
		long count = atomic_long_inc_return(&lkl_ext_user_recovered_oom);

		pr_info_ratelimited("lkl-uaccess: recovered OOM fault count=%ld\n",
				    count);
	}
	return 0;

error:
	lkl_ext_user_atomic_unlock(mm, locked, switches);
	return -EFAULT;
}

/*
 * Linux's atomic user access (pagefault_disable) is always followed by a
 * sleeping get_user()/fault_in_*() when it fails, and the sleeping access is
 * expected to take mmap_lock (blocking behind a writer) before the retry.
 * Our sleeping accesses are served from lkl_uaccess_cache without the lock,
 * so an atomic miss would be retried forever by callers such as
 * futex_wait_setup() while holding the single LKL CPU lease.  Two causes, both
 * handled in uaccess_fair.h: (1) a merely QUEUED writer made the trylock fail
 * (RWSEM_READ_FAILED_MASK has FLAG_WAITERS) and could never run (the slot3
 * Chrome wedge): the atomic access now proceeds lockless when no writer is
 * inside its critical section (UP, no sleeping); (2) a writer HOLDS the lock:
 * the atomic access fails and the task's next sleeping access on that mm
 * (remembered per task, keyed by mm) takes a blocking read lock, which sleeps
 * behind the holder and hands the lease on.
 */
static int lkl_ext_user_map_page(struct mm_struct *mm, unsigned long address,
				 bool write, bool execute, bool fault, bool atomic,
				 bool copy, struct lkl_ext_user_page *mapped)
{
	int ret = __lkl_ext_user_map_page(mm, address, write, execute, fault,
					  atomic, copy, mapped);

#ifndef CONFIG_LKL_SMP
	if (ret && atomic && mm)
		lkl_ext_user_note_atomic_miss(&current->thread.ext_user_atomic_miss_mm, mm);
#endif
	return ret;
}

static void lkl_ext_user_atomic_miss_barrier(struct mm_struct *mm)
{
	lkl_ext_user_atomic_miss_barrier_task(mm, &current->thread.ext_user_atomic_miss_mm);
}

static void lkl_ext_user_unmap_page(struct lkl_ext_user_page *mapped,
				    bool wrote)
{
#ifdef CONFIG_LKL_SMP
	if (!mapped->pin.owner)
		kunmap_local(mapped->address);
	lkl_ext_user_unlock_ptl(mapped);
	if (mapped->cached)
		goto unlock_mmap;
#endif
	if (mapped->pin.owner) {
		/* Window pages have no struct page and must never enter the cache. */
		if (mapped->pin.owner == LKL_WINDOW_PIN)
			mapped->pin.owner = NULL;	/* nothing pinned: see LKL_WINDOW_PIN */
		else
			lkl_hostshm_user_unpin(&mapped->pin);
	} else {
#ifndef CONFIG_LKL_SMP
		kunmap_local(mapped->address);
#endif
		/*
		 * Inatomic callers hold futex locks and cannot call filesystem/LRU
		 * callbacks.  Their writable PTE is already dirty, like native CPUs.
		 */
		if (!mapped->atomic) {
			if (wrote)
				set_page_dirty_lock(mapped->page);
			else
				mark_page_accessed(mapped->page);
		}
		put_page(mapped->page);
	}
#ifdef CONFIG_LKL_SMP
unlock_mmap:
#endif
	lkl_ext_user_atomic_unlock(mapped->mm, mapped->locked, mapped->switches);
}

#ifdef CONFIG_LKL_SMP
/*
 * The cache holds no reference on its page: a hit is checked against the PTE and used under its lock, which keeps the page. A thread that sleeps in a
 * system call has touched some page last; with a reference on it that page could be neither moved nor swapped out, and with a thousand such threads a
 * GPU buffer found no 2 MiB without one.
 */
void lkl_ext_user_uaccess_reset(void)
{
	current->thread.ext_user_uaccess_cache.page = NULL;
}

static void *lkl_ext_user_cached_address(struct mm_struct *mm,
					unsigned long address, bool write,
					struct lkl_ext_user_page *mapped)
{
	struct lkl_uaccess_cache *cache = &current->thread.ext_user_uaccess_cache;
	bool enabled = lkl_uaccess_cache_enabled();
	u64 generation;

	mapped->pin.owner = NULL;
	mapped->page = NULL;
	/* A retry loop around a failing access must not outlive a DEAD core. */
	lkl_cpu_dead_check();
	lkl_ext_user_atomic_miss_barrier(mm);
	if (enabled && cache->page && cache->mm == mm &&
	    cache->mm_id == lkl_ext_user_mm_identity_cpu_held(mm) &&
	    cache->base == (address & PAGE_MASK) &&
	    (!write || cache->writable)) {
		/* The revalidation is the PTL and the generation, not mmap_lock: never queue behind a writer for it (see lkl_ext_user_map_lockless). */
		bool locked = mmap_read_trylock(mm);

		generation = lkl_ext_user_uaccess_generation(mm);
		if (cache->generation == generation &&
		    lkl_ext_user_revalidate(mm, address, write,
					     page_to_pfn(cache->page), generation,
					     mapped)) {
			/* the scan for idle pages cleared it; in place, as in lkl_ext_user_map_lockless */
			if (mapped->ptep && !pte_young(ptep_get(mapped->ptep)))
				WRITE_ONCE(*mapped->ptep, pte_mkyoung(ptep_get(mapped->ptep)));
			mapped->mm = mm;
			mapped->page = cache->page;
			mapped->address = kmap_local_page(cache->page);
			mapped->atomic = false;
			mapped->locked = locked;
			mapped->switches = 0;
			mapped->cached = true;
			return (char *)mapped->address + offset_in_page(address);
		}
		if (locked)
			mmap_read_unlock(mm);
	}
	lkl_ext_user_uaccess_reset();
	if (lkl_ext_user_map_page(mm, address, write, false, true, false,
				  true, mapped))
		return NULL;
	/* Pin lifetime is this one copy chunk; never put a PFN window in the cache. */
	if (mapped->pin.owner)
		return (char *)mapped->address + offset_in_page(address);
	if (!enabled)
		return (char *)mapped->address + offset_in_page(address);
	generation = lkl_ext_user_uaccess_generation(mm);
	cache->mm_id = lkl_ext_user_mm_identity_cpu_held(mm);
	cache->mm = mm;
	cache->page = mapped->page;
	cache->base = address & PAGE_MASK;
	cache->generation = generation;
	cache->writable = write;
	return (char *)mapped->address + offset_in_page(address);
}
#else
/* The UP lease serializes each copy chunk. The task key prevents using
 * another task's entry if the lease was passed while this task slept. */
static struct {
	struct task_struct *task;
	struct mm_struct *mm;
	struct page *page;
	void *address;
	unsigned long base;
	u64 generation;
	bool writable;
	bool dirty;
} lkl_uaccess_cache;

void lkl_ext_user_uaccess_reset(void)
{
	struct page *page = lkl_uaccess_cache.page;
	bool dirty = lkl_uaccess_cache.dirty;

	if (!page)
		return;
	/* Dirty accounting and release may sleep. Never expose stale state to
	 * another task that acquires the CPU while this caller is suspended. */
	memset(&lkl_uaccess_cache, 0, sizeof(lkl_uaccess_cache));
	if (dirty)
		set_page_dirty_lock(page);
	else
		mark_page_accessed(page);
	kunmap(page);
	put_page(page);
}

static void *lkl_ext_user_cached_address(struct mm_struct *mm,
					unsigned long address, bool write,
					struct lkl_ext_user_page *mapped)
{
	u64 generation;
	void *kaddr;

	mapped->pin.owner = NULL;
	mapped->page = NULL;
	lkl_cpu_dead_check();	/* a futex retry loop must not outlive a DEAD core */
	lkl_ext_user_atomic_miss_barrier(mm);
	generation = lkl_ext_user_uaccess_generation(mm);
	if (lkl_uaccess_cache_enabled() && lkl_uaccess_cache.page &&
	    lkl_uaccess_cache.task == current && lkl_uaccess_cache.mm == mm &&
	    lkl_uaccess_cache.base == (address & PAGE_MASK) &&
	    lkl_uaccess_cache.generation == generation &&
	    (!write || lkl_uaccess_cache.writable)) {
		lkl_uaccess_cache.dirty |= write;
		return (char *)lkl_uaccess_cache.address + offset_in_page(address);
	}
	lkl_ext_user_uaccess_reset();
retry:
	if (lkl_ext_user_map_page(mm, address, write, false, true, false,
				  true, mapped))
		return NULL;
	/* Pin lifetime is this one copy chunk; never cache a PFN window. */
	if (mapped->pin.owner)
		return (char *)mapped->address + offset_in_page(address);
	generation = lkl_ext_user_uaccess_generation(mm);
	kunmap_local(mapped->address);
	mmap_read_unlock(mm);
	kaddr = kmap(mapped->page);
	/* map_page and kmap may sleep, letting another task replace the cache. */
	lkl_ext_user_uaccess_reset();
	if (generation != lkl_ext_user_uaccess_generation(mm)) {
		kunmap(mapped->page);
		put_page(mapped->page);
		goto retry;
	}
	lkl_uaccess_cache.task = current;
	lkl_uaccess_cache.mm = mm;
	lkl_uaccess_cache.page = mapped->page;
	lkl_uaccess_cache.address = kaddr;
	lkl_uaccess_cache.base = address & PAGE_MASK;
	lkl_uaccess_cache.generation = generation;
	lkl_uaccess_cache.writable = write;
	lkl_uaccess_cache.dirty = write;
	mapped->page = NULL;	/* cache now owns this struct page */
	return (char *)kaddr + offset_in_page(address);
}
#endif

#ifdef CONFIG_LKL_SMP
static void lkl_ext_user_unmap_cached(struct lkl_ext_user_page *mapped, bool wrote)
{
	lkl_ext_user_unmap_page(mapped, wrote);
}
#endif

/* Returns a mapped contiguous prefix ending at a page boundary. */
static void *lkl_ext_user_cached_chunk(struct mm_struct *mm,
				      unsigned long address, bool write,
				      unsigned long *length,
				      struct lkl_ext_user_page *mapped)
{
	void *ptr;

	if (!lkl_ext_user_range_ok(mm, address, 1))
		return NULL;
	ptr = lkl_ext_user_cached_address(mm, address, write, mapped);
	if (ptr)
		*length = min(*length, PAGE_SIZE - offset_in_page(address));
	return ptr;
}

long lkl_ext_user_strncpy_from_user(char *dst, const char __user *src,
				   long count)
{
	unsigned long cursor = (unsigned long)src;
	unsigned long done = 0;
	const unsigned long limit = lkl_ext_user_task_size();

	while (done < count) {
		unsigned long chunk;
		struct lkl_ext_user_page page;
		const char *mapped, *end;

		if (cursor >= limit)
			return -EFAULT;
		chunk = min_t(unsigned long, count - done,
			      limit - cursor);
		mapped = lkl_ext_user_cached_chunk(current->mm, cursor, false,
						  &chunk, &page);
		if (!mapped)
			return -EFAULT;
		end = memchr(mapped, 0, chunk);
		if (end) {
			unsigned long length = end - mapped;

			memcpy(dst + done, mapped, length + 1);
#ifdef CONFIG_LKL_SMP
			lkl_ext_user_unmap_cached(&page, false);
			lkl_ext_user_count_copy(length + 1);
#else
			lkl_ext_user_count_copy(length + 1);
			if (page.pin.owner)
				lkl_ext_user_unmap_page(&page, false);
#endif
			return done + length;
		}
		memcpy(dst + done, mapped, chunk);
#ifdef CONFIG_LKL_SMP
		lkl_ext_user_unmap_cached(&page, false);
#else
		if (page.pin.owner)
			lkl_ext_user_unmap_page(&page, false);
#endif
		lkl_ext_user_count_copy(chunk);
		cursor += chunk;
		done += chunk;
	}
	return done;
}

long lkl_ext_user_strnlen_user(const char __user *src, long count)
{
	unsigned long cursor = (unsigned long)src;
	unsigned long done = 0;
	const unsigned long limit = lkl_ext_user_task_size();

	while (done < count) {
		unsigned long chunk;
		struct lkl_ext_user_page page;
		const char *mapped, *end;

		if (cursor >= limit)
			return 0;
		chunk = min_t(unsigned long, count - done,
			      limit - cursor);
		mapped = lkl_ext_user_cached_chunk(current->mm, cursor, false,
						  &chunk, &page);
		if (!mapped)
			return 0;
		end = memchr(mapped, 0, chunk);
		if (end) {
			unsigned long length = end - mapped + 1;

#ifdef CONFIG_LKL_SMP
			lkl_ext_user_unmap_cached(&page, false);
#else
			if (page.pin.owner)
				lkl_ext_user_unmap_page(&page, false);
#endif
			lkl_ext_user_count_copy(length);
			return done + length;
		}
#ifdef CONFIG_LKL_SMP
		lkl_ext_user_unmap_cached(&page, false);
#else
		if (page.pin.owner)
			lkl_ext_user_unmap_page(&page, false);
#endif
		lkl_ext_user_count_copy(chunk);
		cursor += chunk;
		done += chunk;
	}
	return count + 1;
}

static unsigned long
lkl_ext_user_copy_from_mm(struct mm_struct *mm, void *to,
			  unsigned long from, unsigned long n)
{
	unsigned long left = n;

	if (!lkl_ext_user_range_ok(mm, from, n))
		return n;

	while (left) {
		struct lkl_ext_user_page mapped;
		bool atomic = pagefault_disabled();
		unsigned long offset = offset_in_page(from);
		unsigned long chunk = min(left, PAGE_SIZE - offset);

		if (lkl_ext_user_active() && !atomic) {
			void *source = lkl_ext_user_cached_address(mm, from, false, &mapped);

			if (!source)
				break;
			memcpy(to, source, chunk);
#ifdef CONFIG_LKL_SMP
			lkl_ext_user_unmap_cached(&mapped, false);
#else
			if (mapped.pin.owner)
				lkl_ext_user_unmap_page(&mapped, false);
#endif
		} else {
			if (lkl_ext_user_map_page(mm, from, false, false,
						  !atomic, atomic, true, &mapped))
				break;
			memcpy(to, (char *)mapped.address + offset, chunk);
			lkl_ext_user_unmap_page(&mapped, false);
		}
		lkl_ext_user_count_copy(chunk);
		to = (char *)to + chunk;
		from += chunk;
		left -= chunk;
	}
	return left;
}

static int
lkl_ext_user_copy_from_task_mm(struct lkl_external_task *handle, u64 address,
			       void *to, u64 size, u64 *copied,
			       bool require_execute, bool cpu_held)
{
	struct task_struct *task;
	unsigned long cursor, left;
	int error;

	if (!handle || (!to && size) || !copied || address > ULONG_MAX ||
	    size > ULONG_MAX)
		return -EINVAL;
	*copied = 0;
	if (!size)
		return 0;

	error = cpu_held ? lkl_ext_user_begin_cpu_held(handle) :
			   lkl_ext_user_begin(handle);
	if (error)
		return error;
	task = lkl_ext_user_task_struct(handle);
	if (!task || task != current || !current->mm) {
		error = -EPERM;
		goto out;
	}
	if (!lkl_ext_user_range_ok(task->mm, (unsigned long)address,
				    (unsigned long)size)) {
		error = -EFAULT;
		goto out;
	}

	cursor = (unsigned long)address;
	left = (unsigned long)size;
	while (left) {
		struct lkl_ext_user_page mapped;
		unsigned long offset = offset_in_page(cursor);
		unsigned long chunk = min(left, PAGE_SIZE - offset);

		if (lkl_ext_user_map_page(current->mm, cursor, false,
					  require_execute, true, false, true, &mapped))
			break;
		memcpy(to, (char *)mapped.address + offset, chunk);
		lkl_ext_user_unmap_page(&mapped, false);
		to = (char *)to + chunk;
		cursor += chunk;
		left -= chunk;
	}
	*copied = size - left;
	error = *copied ? 0 : -EFAULT;
out:
	if (cpu_held)
		lkl_ext_user_end_cpu_held(handle);
	else
		lkl_ext_user_end(handle);
	return error;
}

int lkl_ext_user_copy_from_task(struct lkl_external_task *handle, u64 address,
				void *to, u64 size, u64 *copied)
{
	return lkl_ext_user_copy_from_task_mm(handle, address, to, size, copied,
					      false, false);
}


/* Signal frames and exec metadata come from the authoritative Linux mm,
 * not the native address projection. */
int lkl_ext_user_copy_from_task_cpu_held(struct lkl_external_task *handle,
					u64 address, void *to, u64 size,
					u64 *copied)
{
	return lkl_ext_user_copy_from_task_mm(handle, address, to, size, copied,
					      false, true);
}


static unsigned long
lkl_ext_user_copy_to_mm(struct mm_struct *mm, unsigned long to,
			const void *from, unsigned long n)
{
	unsigned long left = n;

	if (!lkl_ext_user_range_ok(mm, to, n))
		return n;

	while (left) {
		struct lkl_ext_user_page mapped;
		bool atomic = pagefault_disabled();
		unsigned long offset = offset_in_page(to);
		unsigned long chunk = min(left, PAGE_SIZE - offset);

#ifdef CONFIG_LKL_SMP
		if (lkl_ext_user_active() && !atomic &&
		    (!IS_ENABLED(CONFIG_LKL_SMP) || mm == current->mm)) {
#else
		if (lkl_ext_user_active() && !atomic) {
#endif
			void *destination =
				lkl_ext_user_cached_address(mm, to, true, &mapped);

			if (!destination)
				break;
			memcpy(destination, from, chunk);
#ifdef CONFIG_LKL_SMP
			lkl_ext_user_unmap_cached(&mapped, true);
#else
			if (mapped.pin.owner)
				lkl_ext_user_unmap_page(&mapped, true);
#endif
		} else {
			if (lkl_ext_user_map_page(mm, to, true, false, !atomic,
						  atomic, true, &mapped))
				break;
			memcpy((char *)mapped.address + offset, from, chunk);
			lkl_ext_user_unmap_page(&mapped, true);
		}
		lkl_ext_user_count_copy(chunk);
		from = (const char *)from + chunk;
		to += chunk;
		left -= chunk;
	}
	return left;
}

int lkl_ext_user_write_task(struct task_struct *task, unsigned long address,
			    const void *from, unsigned long size)
{
	struct mm_struct *mm;
#ifdef CONFIG_LKL_SMP
	int ret;
#endif

	if (!task || (!from && size))
		return -EFAULT;
#ifdef CONFIG_LKL_SMP
	mm = get_task_mm(task);
	if (!mm)
		return -EFAULT;
	if (!lkl_ext_user_range_ok(mm, address, size))
		ret = -EFAULT;
	else if (!size)
		ret = 0;
	else if (!lkl_ext_user_mm_managed(mm))
		ret = -EOPNOTSUPP;
	else
		ret = lkl_ext_user_copy_to_mm(mm, address, from, size) ? -EFAULT : 0;
	mmput(mm);
	return ret;
#else
	mm = task->mm;
	if (!lkl_ext_user_range_ok(mm, address, size))
		return -EFAULT;
	if (!size)
		return 0;
	if (!lkl_ext_user_mm_managed(mm))
		return -EOPNOTSUPP;
	return lkl_ext_user_copy_to_mm(mm, address, from, size) ?
		-EFAULT : 0;
#endif
}

unsigned long raw_copy_from_user(void *to, const void __user *from,
				 unsigned long n)
{
	if (!lkl_ext_user_uaccess()) {
		if (lkl_ext_user_raw_pointer_forbidden())
			return n;
		memcpy(to, (const void __force *)from, n);
		return 0;
	}
	return lkl_ext_user_copy_from_mm(current->mm, to,
					 (unsigned long)from, n);
}
EXPORT_SYMBOL(raw_copy_from_user);

unsigned long raw_copy_to_user(void __user *to, const void *from,
			       unsigned long n)
{
	if (!lkl_ext_user_uaccess()) {
		if (lkl_ext_user_raw_pointer_forbidden())
			return n;
		memcpy((void __force *)to, from, n);
		return 0;
	}
	return lkl_ext_user_copy_to_mm(current->mm, (unsigned long)to, from, n);
}
EXPORT_SYMBOL(raw_copy_to_user);

static unsigned long lkl_ext_user_clear_mm(struct mm_struct *mm,
					   unsigned long address,
					   unsigned long n)
{
	unsigned long left = n;

	if (!lkl_ext_user_range_ok(mm, address, n))
		return n;

	while (left) {
		struct lkl_ext_user_page mapped;
		bool atomic = pagefault_disabled();
		unsigned long offset = offset_in_page(address);
		unsigned long chunk = min(left, PAGE_SIZE - offset);

		if (lkl_ext_user_active() && !atomic) {
			void *destination =
				lkl_ext_user_cached_address(mm, address, true, &mapped);

			if (!destination)
				break;
			memset(destination, 0, chunk);
#ifdef CONFIG_LKL_SMP
			lkl_ext_user_unmap_cached(&mapped, true);
#else
			if (mapped.pin.owner)
				lkl_ext_user_unmap_page(&mapped, true);
#endif
		} else {
			if (lkl_ext_user_map_page(mm, address, true, false,
						  !atomic, atomic, true, &mapped))
				break;
			memset((char *)mapped.address + offset, 0, chunk);
			lkl_ext_user_unmap_page(&mapped, true);
		}
		address += chunk;
		left -= chunk;
	}
	return left;
}

unsigned long __clear_user(void __user *to, unsigned long n)
{
	if (!lkl_ext_user_uaccess()) {
		if (lkl_ext_user_raw_pointer_forbidden())
			return n;
		memset((void __force *)to, 0, n);
		return 0;
	}
	return lkl_ext_user_clear_mm(current->mm, (unsigned long)to, n);
}
EXPORT_SYMBOL(__clear_user);

#ifdef LKL_FUTEX_WORD_PROBE
/* Later independent read through the authoritative Linux PTE, never the
 * per-task cache or native projection. Concurrent writers may change it. */
int lkl_ext_user_probe_word(unsigned long address, u32 *word,
			    unsigned long *pfn)
{
	struct lkl_ext_user_page mapped;
	int error;

	if (!word || !pfn || !current->mm ||
	    (address & (sizeof(*word) - 1)) ||
	    !lkl_ext_user_range_ok(current->mm, address, sizeof(*word)))
		return -EINVAL;
	error = lkl_ext_user_map_page(current->mm, address, false, false,
				      true, false, true, &mapped);
	if (error)
		return error;
	*word = READ_ONCE(*(u32 *)((char *)mapped.address +
				   offset_in_page(address)));
	*pfn = mapped.page ? page_to_pfn(mapped.page) : 0;
	lkl_ext_user_unmap_page(&mapped, false);
	return 0;
}
#endif

int lkl_get_user_fn(size_t size, const void __user *from, void *to)
{
	if (size != 1 && size != 2 && size != 4 && size != 8)
		return -EFAULT;
	if (raw_copy_from_user(to, from, size)) {
		memset(to, 0, size);
		return -EFAULT;
	}
#ifdef LKL_FUTEX_WORD_PROBE
	if (unlikely(size == sizeof(u32) && pagefault_disabled() &&
		     current->thread.futex_probe_active)) {
		current->thread.futex_probe_addr = (unsigned long)from;
		current->thread.futex_probe_word = *(u32 *)to;
		current->thread.futex_probe_seen = true;
	}
#endif
	return 0;
}
EXPORT_SYMBOL(lkl_get_user_fn);

int lkl_put_user_fn(size_t size, void __user *to, const void *from)
{
	if (size != 1 && size != 2 && size != 4 && size != 8)
		return -EFAULT;
	return raw_copy_to_user(to, from, size) ? -EFAULT : 0;
}
EXPORT_SYMBOL(lkl_put_user_fn);

static int lkl_futex_map_word(struct mm_struct *mm, u32 __user *uaddr,
			      struct lkl_ext_user_page *mapped,
			      u32 **word)
{
	unsigned long address = (unsigned long)uaddr;

	if (!IS_ALIGNED(address, sizeof(*uaddr)) ||
	    !lkl_ext_user_range_ok(mm, address, sizeof(*uaddr)))
		return -EFAULT;
	if (lkl_ext_user_map_page(mm, address, true, false, false, true,
				  false, mapped))
		return -EFAULT;
	*word = (u32 *)((char *)mapped->address + offset_in_page(address));
	return 0;
}

static int lkl_futex_atomic_word(int op, u32 oparg, int *oval, u32 *word)
{
	u32 oldval, newval, observed;

	if (op != FUTEX_OP_SET && op != FUTEX_OP_ADD && op != FUTEX_OP_OR &&
	    op != FUTEX_OP_ANDN && op != FUTEX_OP_XOR)
		return -ENOSYS;

	oldval = __atomic_load_n(word, __ATOMIC_SEQ_CST);
	for (;;) {
		switch (op) {
		case FUTEX_OP_SET:
			newval = oparg;
			break;
		case FUTEX_OP_ADD:
			newval = oldval + oparg;
			break;
		case FUTEX_OP_OR:
			newval = oldval | oparg;
			break;
		case FUTEX_OP_ANDN:
			newval = oldval & ~oparg;
			break;
		default:
			newval = oldval ^ oparg;
			break;
		}
		observed = lkl_phys_cmpxchg(word, oldval, newval);
		if (observed == oldval)
			break;
		oldval = observed;
	}
	*oval = oldval;
	return 0;
}

static int lkl_futex_atomic_op_mm(struct mm_struct *mm, int op, u32 oparg,
				  int *oval, u32 __user *uaddr)
{
	struct lkl_ext_user_page mapped;
	u32 *word;
	int ret;

	ret = lkl_futex_map_word(mm, uaddr, &mapped, &word);
	if (ret)
		return ret;
	ret = lkl_futex_atomic_word(op, oparg, oval, word);
	lkl_ext_user_unmap_page(&mapped, !ret);
	return ret;
}

static int lkl_futex_cmpxchg_mm(struct mm_struct *mm, u32 *uval,
				u32 __user *uaddr, u32 oldval, u32 newval)
{
	struct lkl_ext_user_page mapped;
	u32 *word;
	int ret;

	ret = lkl_futex_map_word(mm, uaddr, &mapped, &word);
	if (ret)
		return ret;
	*uval = lkl_phys_cmpxchg(word, oldval, newval);
	lkl_ext_user_unmap_page(&mapped, *uval == oldval);
	return 0;
}

int arch_futex_atomic_op_inuser(int op, u32 oparg, int *oval,
				u32 __user *uaddr)
{
	if (lkl_ext_user_uaccess())
		return lkl_futex_atomic_op_mm(current->mm, op, oparg, oval,
					   uaddr);
	if (lkl_ext_user_raw_pointer_forbidden() ||
	    !IS_ALIGNED((unsigned long)uaddr, sizeof(*uaddr)))
		return -EFAULT;
	return lkl_futex_atomic_word(op, oparg, oval,
				     (u32 __force *)uaddr);
}
EXPORT_SYMBOL(arch_futex_atomic_op_inuser);

int futex_atomic_cmpxchg_inatomic(u32 *uval, u32 __user *uaddr,
				  u32 oldval, u32 newval)
{
	if (lkl_ext_user_uaccess())
		return lkl_futex_cmpxchg_mm(current->mm, uval, uaddr,
					     oldval, newval);
	if (lkl_ext_user_raw_pointer_forbidden() ||
	    !IS_ALIGNED((unsigned long)uaddr, sizeof(*uaddr)))
		return -EFAULT;
	*uval = lkl_phys_cmpxchg((u32 __force *)uaddr, oldval, newval);
	return 0;
}
EXPORT_SYMBOL(futex_atomic_cmpxchg_inatomic);

