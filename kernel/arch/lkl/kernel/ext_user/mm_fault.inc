/* SPDX-License-Identifier: GPL-2.0 */
/* Direct 4 KiB native fault service; included by mm_kernel.inc. */
#include "mm_prot.h"
#include <linux/log2.h>
#include <asm/hostshm.h>
#if defined(LKL_PF) && LKL_PF
#include <asm/lkl_pf.h>
#include <lkl_pf.h>

/* Only a sampled native entry lends an accumulator. All retries contribute
 * to the same durations, including sleeps that release or migrate the lease. */
#define LKL_MEM_PARAM , struct lkl_pf_fault *pf
#define LKL_MEM_PASS(value) , (value)
#define LKL_MEM_STAMP() (pf ? lkl_pf_now_ns() : 0)
#define LKL_MEM_LEG(stage, start) do {					\
	if (start)							\
		lkl_pf_fault_add(pf, (stage), (start), lkl_pf_now_ns());	\
} while (0)
#define LKL_MEM_TSC(stage, start, end) do {				\
	if (pf)								\
		lkl_pf_fault_add(pf, (stage), lkl_pf_tsc_ns(start),	\
				 lkl_pf_tsc_ns(end));			\
} while (0)
#define LKL_MEM_PROJECT_LOCK(ctx, stage) do {				\
	u64 __start = LKL_MEM_STAMP();					\
	lkl_projection_lock((ctx), (stage));				\
	LKL_MEM_LEG(LKL_PF_FAULT_PROJ_LOCK, __start);			\
} while (0)
#else
#define LKL_MEM_PARAM
#define LKL_MEM_PASS(value)
#define LKL_MEM_LEG(stage, start) do { } while (0)
#define LKL_MEM_TSC(stage, start, end) do { } while (0)
#define LKL_MEM_PROJECT_LOCK(ctx, stage) lkl_projection_lock((ctx), (stage))
#endif
#if defined(LKL_MM_DIAG) && LKL_MM_DIAG && defined(CONFIG_LKL_SMP)
void lkl_cpu_relax_nap_sites(struct seq_file *m);
#endif
/* Allocation OOM and native page-table exhaustion both reach this handler
 * without mmap_lock. pagefault_out_of_memory() only resolves memcg OOM; its
 * global case merely logs and retries the same fault forever. */
#define LKL_MAP_SHORTAGE_RETRIES 12000
static bool lkl_fault_reclaim_or_oom(void)
{
	struct oom_control oc = { .gfp_mask = GFP_KERNEL };
	bool victim;

	if (mem_cgroup_oom_synchronize(true) || fatal_signal_pending(current))
		return true;
	if (!mutex_trylock(&oom_lock))
		return true;	/* the other OOM selector owns this round */
	victim = out_of_memory(&oc);
	mutex_unlock(&oom_lock);
	return victim;
}
static atomic_long_t lkl_kernel_map_shortage;	/* faults resumed for a retry after -EAGAIN (counter) */
static atomic_long_t lkl_kernel_map_refused;	/* MAP ops the core refused (answered with SIGBUS); a counter for the census/diagnostics */
/* Concurrent faulters of one process at pin (projector->busy counts this fault too): 1, 2, 3-4, 5-8, 9-16, 17+. */
#define LKL_BUSY_BUCKETS 6
static inline unsigned int lkl_busy_bucket(int busy)
{
	return busy <= 1 ? 0 : busy == 2 ? 1 : busy <= 4 ? 2 : busy <= 8 ? 3 : busy <= 16 ? 4 : 5;
}
#ifdef CONFIG_LKL_SMP
static struct lkl_fault_cpu_stats {
	struct lkl_ext_user_fault_profile profile;
	u64 pq[6][5];
	u64 busy[LKL_BUSY_BUCKETS][5];	/* same fields as pq, by atomic_read(&target->busy) at pin (this fault included) */
	u64 fsplit[LKL_FSPLIT_N];	/* lkl_ext_user_fault_split_snapshot */
} ____cacheline_aligned_in_smp lkl_fault_cpu[NR_CPUS + 1];
#define LKL_FAULT_ADD(field, delta) do {				\
	unsigned int slot = lkl_mm_stats_slot();			\
	u64 *counter = &lkl_fault_cpu[slot].profile.field;		\
	if (slot == NR_CPUS)					\
		__atomic_fetch_add(counter, (delta), __ATOMIC_RELAXED);	\
	else							\
		*counter += (delta);				\
} while (0)
#define LKL_FAULT_READ(field) ({				\
	u64 sum = 0;					\
	unsigned int cpu;				\
	for (cpu = 0; cpu <= NR_CPUS; cpu++)		\
		sum += READ_ONCE(lkl_fault_cpu[cpu].profile.field); \
	sum;						\
})
static void lkl_kernel_fault_max(u64 cycles)
{
	unsigned int slot = lkl_mm_stats_slot();
	u64 *counter = &lkl_fault_cpu[slot].profile.max_lease_cycles;

	if (slot == NR_CPUS) {
		u64 old = __atomic_load_n(counter, __ATOMIC_RELAXED);

		while (cycles > old &&
		       !__atomic_compare_exchange_n(counter, &old, cycles, false,
						    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
			;
	} else {
		*counter = max(*counter, cycles);
	}
}
#else
static struct lkl_ext_user_fault_profile lkl_kernel_fault_profile;
static u64 lkl_kernel_fsplit[LKL_FSPLIT_N];
#define LKL_FAULT_ADD(field, delta) lkl_mm_profile_add(&lkl_kernel_fault_profile.field, delta)
#define LKL_FAULT_READ(field) lkl_mm_profile_read(&lkl_kernel_fault_profile.field)
#endif
/* Anonymous writable faults whose aligned 2 MiB window lies entirely inside the VMA: what a 2 MiB leaf (L1 / THP) could take */
static atomic_long_t lkl_kernel_anon_w_2m;
/* Where the lease time of a successful granule projection goes, by fault class (lkl_kernel_fault_class): [class][0] projections, [1] projection_lock wait, [2] pending-revocation flush, [3] lookup (PTL walk +
 * page references), [4] the core's project() call. TSC cycles. */
#ifndef CONFIG_LKL_SMP
static u64 lkl_kernel_pq_cost[6][5];
#endif

static u64 lkl_pq_read(unsigned int c, unsigned int field)
{
#ifdef CONFIG_LKL_SMP
	u64 sum = 0;
	unsigned int cpu;

	for (cpu = 0; cpu <= NR_CPUS; cpu++)
		sum += READ_ONCE(lkl_fault_cpu[cpu].pq[c][field]);
	return sum;
#else
	return lkl_kernel_pq_cost[c][field];
#endif
}

#ifdef CONFIG_LKL_SMP
static u64 lkl_busy_read(unsigned int bucket, unsigned int field)
{
	u64 sum = 0;
	unsigned int cpu;

	for (cpu = 0; cpu <= NR_CPUS; cpu++)
		sum += READ_ONCE(lkl_fault_cpu[cpu].busy[bucket][field]);
	return sum;
}
#endif

/* The profile class of a faulting VMA (fields class_*[0..5], see struct lkl_ext_user_fault_profile): 0 anon writable, 1 anon read-only, 2 private file exec, 3 private file
 * read-only, 4 private file writable, 5 shared or special (shmem, memfd/hostshm, device).  [6] and [7] stay the fault-around / prefault counters. */
static unsigned int lkl_kernel_fault_class(struct vm_area_struct *vma)
{
	if (vma_is_anonymous(vma))
		return (vma->vm_flags & VM_WRITE) ? 0 : 1;
	if ((vma->vm_flags & (VM_SHARED | VM_IO | VM_PFNMAP | VM_MIXEDMAP)))
		return 5;
	if (vma->vm_flags & VM_EXEC)
		return 2;
	return (vma->vm_flags & VM_WRITE) ? 4 : 3;
}


/* release/tail/total/handoff accounting adds timestamp reads to every fault: compiled in only with KCFLAGS=-DLKL_FAULT_SPLIT=1 (default 0, no cost). */
#ifndef LKL_FAULT_SPLIT
#define LKL_FAULT_SPLIT 0
#endif
#if LKL_FAULT_SPLIT
#define LKL_FS_STAMP() lkl_cpu_acct_tsc()
#define LKL_FS_ADD(field, t0) LKL_FAULT_ADD(field, lkl_cpu_acct_tsc() - (t0))
#else
#define LKL_FS_STAMP() 0
#define LKL_FS_ADD(field, t0) do { } while (0)
#endif
/* Fast / slow split of where a fault's time goes (ext_user.h LKL_FSPLIT_*): [base] fast calls, [base+1] fast cycles, [base+2] slow calls, [base+3] slow cycles. */
#ifdef CONFIG_LKL_SMP
#define LKL_FSP_ADD(idx, delta) do {					\
	unsigned int slot = lkl_mm_stats_slot();			\
	u64 *counter = &lkl_fault_cpu[slot].fsplit[idx];		\
	if (slot == NR_CPUS)						\
		__atomic_fetch_add(counter, (delta), __ATOMIC_RELAXED);	\
	else								\
		*counter += (delta);					\
} while (0)
#else
#define LKL_FSP_ADD(idx, delta) lkl_mm_profile_add(&lkl_kernel_fsplit[idx], delta)
#endif
#if LKL_FAULT_SPLIT
#define LKL_FSP_NOTE(base, cycles) do {					\
	const u64 fsp_cycles = (cycles);				\
	const unsigned int fsp_base = (base) + (fsp_cycles >= LKL_FSPLIT_SLOW_CYCLES ? 2 : 0); \
	LKL_FSP_ADD(fsp_base, 1);					\
	LKL_FSP_ADD(fsp_base + 1, fsp_cycles);				\
} while (0)
#else
#define LKL_FSP_NOTE(base, cycles) do { } while (0)
#endif
#if LKL_FAULT_SPLIT
#define LKL_FSP_COUNT(idx) LKL_FSP_ADD(idx, 1)
#else
#define LKL_FSP_COUNT(idx) do { } while (0)
#endif
#ifdef CONFIG_PER_VMA_LOCK
/* Kill switch of the per-VMA lock first step of lkl_kernel_page_fault: lkl_vma_lock=0 on the guest command line (recipe cmdline.extra) or at run time in /sys/module/kernel/parameters/lkl_vma_lock. */
static bool lkl_kernel_vma_lock = true;
core_param(lkl_vma_lock, lkl_kernel_vma_lock, bool, 0644);
#endif
static struct lkl_ext_user_native_ready_profile lkl_kernel_native_ready_profile;

/*
 * What one present PTE may project natively (the per-PTE part of lkl_kernel_lookup, shared with the fault-around collector).  The PTL of the page table
 * holding `pte` is held by the caller.  Returns 0 with *op filled and (RAM pages) a reference in *page, -EFAULT when the PTE grants nothing, -ERANGE for a PFN
 * that is neither RAM nor a live hostshm window.
 */
static int lkl_kernel_pte_op(struct mm_struct *mm, struct vm_area_struct *vma,
	unsigned long address, pte_t pte, bool write_fault,
	struct lkl_ext_user_projection *op, struct page **page)
{
	unsigned long physical;
	u32 prot;

	*page = NULL;
	prot = lkl_kernel_fault_prot(lkl_kernel_pte_prot(pte),
		vma->vm_flags & VM_READ, vma->vm_flags & VM_WRITE,
		vma->vm_flags & VM_EXEC, write_fault);
	if (!prot)
		return -EFAULT;
	physical = pte_pfn(pte) << PAGE_SHIFT;
	if (lkl_hostshm_pfn_window(pte_pfn(pte)) || lkl_host_phys_pfn(pte_pfn(pte))) {
		/* A page of a FreeBSD shared-memory object (hostshm file) or of host physical memory (/proc/host/phys alias): see lkl_kernel_lookup(). */
		*op = (struct lkl_ext_user_projection) {
			.kind = LKL_EXT_USER_PROJECT_MAP,
			.prot = prot,
			.flags = pte_young(pte) ? LKL_EXT_USER_PROJECT_YOUNG : 0,
			.address = address & PAGE_MASK,
			.length = PAGE_SIZE,
			.physical_offset = physical - memory_start,
			.mm_id = mm->context.ext_user->id,
		};
		return 0;
	}
	if (!pfn_valid(pte_pfn(pte)) || physical < memory_start ||
	    physical >= memory_end || memory_end - physical < PAGE_SIZE)
		return -ERANGE;
	*page = pte_page(pte);
	get_page(*page);
	/* YOUNG: the native accessed bit starts as Linux's (a fault just made the faulting page young; a fault-around neighbour keeps the age the scan gave it). */
	*op = (struct lkl_ext_user_projection) {
		.kind = LKL_EXT_USER_PROJECT_MAP,
		.prot = prot,
		.flags = pte_young(pte) ? LKL_EXT_USER_PROJECT_YOUNG : 0,
		.address = address & PAGE_MASK,
		.length = PAGE_SIZE,
		.physical_offset = physical - memory_start,
		.mm_id = mm->context.ext_user->id,
	};
	return 0;
}

#ifdef CONFIG_LKL_SMP
/* No access requirement for callers that only project an existing page. */
static inline bool lkl_kernel_projection_satisfies(u32 prot, unsigned int flags)
{
	u32 required = 0;

	if (!flags)
		return true;
	if (flags & FAULT_FLAG_WRITE)
		required |= LKL_EXT_USER_PROT_WRITE;
	if (flags & FAULT_FLAG_INSTRUCTION)
		required |= LKL_EXT_USER_PROT_EXEC;
	if (!required)
		required = LKL_EXT_USER_PROT_READ;
	return (prot & required) == required;
}
#endif

/*
 * The VMA covering `address` for the projection helpers.  Normally the maple-tree lookup (mmap_lock held).  While a fault projects under the per-VMA read lock (no mmap_lock; lkl_kernel_page_fault
 * sets current->thread.fault_vma) the only VMA that is stable is the locked one: an address inside it is answered with it, any other address has no VMA here (never a tree walk without a lock).
 */
static inline struct vm_area_struct *lkl_kernel_vma_at(struct mm_struct *mm, unsigned long address)
{
	struct vm_area_struct *held = READ_ONCE(current->thread.fault_vma);

	if (held)
		return held->vm_mm == mm && address >= held->vm_start && address < held->vm_end ? held : NULL;
	return vma_lookup(mm, address);
}

/* mmap_lock held. The returned page reference survives dropping the PTL. */
static int lkl_kernel_lookup(struct mm_struct *mm, unsigned long address,
	bool write_fault, struct lkl_ext_user_projection *op, struct page **page,
	pte_t *snapshot)
{
	struct vm_area_struct *vma = lkl_kernel_vma_at(mm, address);
	pgd_t *pgd = pgd_offset(mm, address);
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	pte_t *ptep, pte;
	spinlock_t *ptl;
	int error = -EFAULT;

	*page = NULL;
	if (!vma || pgd_none(*pgd) || pgd_bad(*pgd))
		return error;
	p4d = p4d_offset(pgd, address);
	if (p4d_none(*p4d) || p4d_bad(*p4d))
		return error;
	pud = pud_offset(p4d, address);
	if (pud_none(*pud) || pud_bad(*pud) || !pud_present(*pud))
		return error;
	pmd = pmd_offset(pud, address);
	if (pmd_none(*pmd) || pmd_bad(*pmd) || !pmd_present(*pmd))
		return error;
#ifdef CONFIG_LKL_EXT_USER_THP
	if (pmd_leaf(*pmd)) {
		/* Diagnostics return the faulting 4 KiB subpage of a THP,
		 * never reinterpret a leaf's PFN as a PTE-table address. */
		ptl = pmd_lock(mm, pmd);
		if (!pmd_trans_huge(*pmd) ||
		    !(pmd_val(*pmd) & _PAGE_PRESENT) ||
		    (pmd_val(*pmd) & _PAGE_PMD_INVALID)) {
			spin_unlock(ptl);
			return -EFAULT;
		}
		pte = pfn_pte(pmd_pfn(*pmd) +
			((address & ~PMD_MASK) >> PAGE_SHIFT),
			__pgprot((pmd_val(*pmd) & ~PAGE_MASK) & ~_PAGE_PSE));
		if (snapshot)
			*snapshot = pte;
		error = lkl_kernel_pte_op(mm, vma, address, pte,
					  write_fault, op, page);
		spin_unlock(ptl);
		return error;
	}
#endif
	ptep = pte_offset_map_lock(mm, pmd, address, &ptl);
	if (!ptep)
		return error;
	pte = ptep_get(ptep);
	if (snapshot)
		*snapshot = pte;
	error = lkl_kernel_pte_op(mm, vma, address, pte, write_fault, op, page);
	pte_unmap_unlock(ptep, ptl);
	return error;
}
#ifdef CONFIG_LKL_EXT_USER_STATS
/* SIGBUS causes (read out of /proc/lkl_projection; no printing from the fault path): by projection errno, and Linux's own VM_FAULT_SIGBUS; plus the last address/cause */
static atomic_long_t lkl_kernel_sigbus_cause[5];	/* 0 ERANGE, 1 EOPNOTSUPP, 2 ENOMEM, 3 EIO, 4 handle_mm_fault VM_FAULT_SIGBUS/HWPOISON */
static atomic_long_t lkl_kernel_sigbus_last_addr;
static atomic_long_t lkl_kernel_sigbus_last_cause;

static void lkl_kernel_note_sigbus(unsigned long address, int cause)
{
	unsigned int k = cause == -ERANGE ? 0 : cause == -EOPNOTSUPP ? 1 :
			 cause == -ENOMEM ? 2 : cause == -EIO ? 3 : 4;

	atomic_long_inc(&lkl_kernel_sigbus_cause[k]);
	atomic_long_set(&lkl_kernel_sigbus_last_addr, address);
	atomic_long_set(&lkl_kernel_sigbus_last_cause, cause);
}
#else
static inline void lkl_kernel_note_sigbus(unsigned long address, int cause) { }
#endif
#ifdef CONFIG_LKL_EXT_USER_THP
enum lkl_map2m_ineligible_reason {
	LKL_MAP2M_NO_CAP,
	LKL_MAP2M_VMA_PARTIAL,
	LKL_MAP2M_PERMISSION,
	LKL_MAP2M_RAM,
	LKL_MAP2M_FOLIO,
	LKL_MAP2M_OFFSET,
	LKL_MAP2M_NATIVE,
	LKL_MAP2M_INVALID,
	LKL_MAP2M_INELIGIBLE_COUNT,
};
static atomic_long_t lkl_kernel_map2m_sent;
static atomic_long_t lkl_kernel_map2m_split_fallbacks;
static atomic_long_t lkl_kernel_map2m_ineligible[LKL_MAP2M_INELIGIBLE_COUNT];
#endif


#ifdef CONFIG_LKL_EXT_USER_THP
/*
 * MAP2M sample -> install: the native fault owns the CPU lease and the
 * mmap read lock. The fault projector takes projection_lock and drains
 * revocations BEFORE taking the PMD PTL; the PTL protects the PMD snapshot
 * and folio reference. It drops PTL but retains projection_lock, the folio
 * reference and the lease across the synchronous host MAP2M call. The host
 * callback cannot re-enter Linux, so no Linux PMD/PTE mutation can occur
 * between sampling and installation. Splitting an ineligible PMD happens
 * only AFTER dropping projection_lock: split's notifier START must acquire
 * it to revoke. PMD changes (COW, split, fork WP, partial mprotect/munmap,
 * mremap, MADV_DONTNEED/FREE, reclaim/swap, khugepaged collapse, userfaultfd)
 * and notifier START revoke every native endpoint synchronously before a
 * former PFN is reused or an old permission is weakened. Exit releases all
 * endpoints; a child mm faults into its own endpoint. THP migration is
 * disabled. Native partial UNMAP/PROTECT drops the whole leaf: no Linux
 * per-leaf state is necessary, and the next access samples current tables.
 */
static int lkl_kernel_lookup_map2m(struct mm_struct *mm, pmd_t *pmd,
#ifdef CONFIG_LKL_SMP
	unsigned long address, unsigned int flags,
#else
	unsigned long address, bool write_fault,
#endif
	struct lkl_ext_user_projection *op, struct page *pages[4])
{
	struct vm_area_struct *vma = lkl_kernel_vma_at(mm, address);
	unsigned long base = address & PMD_MASK, pfn, physical;
	struct page *head;
	pmd_t entry;
	spinlock_t *ptl = pmd_lock(mm, pmd);
	u32 prot;
	int reason = -1;

#ifdef CONFIG_LKL_SMP
	bool write_fault = flags & FAULT_FLAG_WRITE;
#endif

	entry = *pmd;
	if (!pmd_trans_huge(entry) ||
	    !(pmd_val(entry) & _PAGE_PRESENT) ||
	    (pmd_val(entry) & _PAGE_PMD_INVALID)) {
		reason = LKL_MAP2M_INVALID;
		goto retry;
	}
	if (!vma || vma->vm_start > base ||
	    vma->vm_end < base + PMD_SIZE) {
		reason = LKL_MAP2M_VMA_PARTIAL;
		goto invalid_extent;
	}
	if (!mm->context.ext_user->native_2m_capable) {
		reason = LKL_MAP2M_NO_CAP;
		goto split;
	}
	if (vma->vm_flags & (VM_SPECIAL | VM_HUGETLB)) {
		reason = LKL_MAP2M_PERMISSION;
		goto split;
	}
	prot = lkl_kernel_fault_prot(lkl_kernel_pmd_prot(entry),
		vma->vm_flags & VM_READ, vma->vm_flags & VM_WRITE,
		vma->vm_flags & VM_EXEC, write_fault);
#ifdef CONFIG_LKL_SMP
	if (!lkl_kernel_projection_satisfies(prot, flags)) {
		reason = LKL_MAP2M_PERMISSION;
		goto retry;
	}
#endif
	if (!(prot & LKL_EXT_USER_PROT_READ)) {
		reason = LKL_MAP2M_PERMISSION;
		goto split;
	}
	pfn = pmd_pfn(entry);
	physical = pfn << PAGE_SHIFT;
	if (lkl_hostshm_pfn_window(pfn) || !pfn_valid(pfn) ||
	    physical < memory_start || physical >= memory_end ||
	    memory_end - physical < PMD_SIZE) {
		reason = LKL_MAP2M_RAM;
		goto split;
	}
	head = pfn_to_page(pfn);
	if (folio_order(page_folio(head)) != HPAGE_PMD_ORDER ||
	    page_to_pfn(&page_folio(head)->page) != pfn) {
		reason = LKL_MAP2M_FOLIO;
		goto split;
	}
	if ((physical - memory_start) & (PMD_SIZE - 1)) {
		reason = LKL_MAP2M_OFFSET;
		goto split;
	}
	get_page(head);
	pages[0] = head;
	*op = (struct lkl_ext_user_projection) {
		.kind = LKL_EXT_USER_PROJECT_MAP2M,
		.prot = prot,
		.flags = pmd_young(entry) ? LKL_EXT_USER_PROJECT_YOUNG : 0,
		.address = base,
		.length = PMD_SIZE,
		.physical_offset = physical - memory_start,
		.mm_id = mm->context.ext_user->id,
	};
	spin_unlock(ptl);
	return 0;

invalid_extent:
	spin_unlock(ptl);
	atomic_long_inc(&lkl_kernel_map2m_ineligible[reason]);
	/* split_huge_pmd() BUGs if the VMA does not span its whole PMD. */
	return -EOPNOTSUPP;
retry:
	spin_unlock(ptl);
	atomic_long_inc(&lkl_kernel_map2m_ineligible[reason]);
#ifdef CONFIG_LKL_SMP
	if (flags)
		return -EFAULT;
#endif
	return -EAGAIN;
split:
	spin_unlock(ptl);
	atomic_long_inc(&lkl_kernel_map2m_ineligible[reason]);
	return -E2BIG;
}

/* mmap_lock held; never take projection_lock across split or pte_alloc.
 * For file/shmem Linux clears the PMD without creating PTEs. Install an
 * empty table, then let the native thread refault through handle_mm_fault()
 * with its normal retry/userfaultfd handling, rather than doing a blocking
 * fault under the CPU lease. Returns 1 to request that native refault. */
static int lkl_kernel_split_map2m(struct mm_struct *mm,
	unsigned long address)
{
	struct vm_area_struct *vma = lkl_kernel_vma_at(mm, address);
	pgd_t *pgd = pgd_offset(mm, address);
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	unsigned long base = address & PMD_MASK;

	if (!vma)
		return -EFAULT;
	if (vma->vm_start > base || vma->vm_end < base + PMD_SIZE)
		return -EOPNOTSUPP;
	if (pgd_none(*pgd) || pgd_bad(*pgd))
		return -EFAULT;
	p4d = p4d_offset(pgd, address);
	if (p4d_none(*p4d) || p4d_bad(*p4d))
		return -EFAULT;
	pud = pud_offset(p4d, address);
	if (pud_none(*pud) || pud_bad(*pud) || !pud_present(*pud))
		return -EFAULT;
	pmd = pmd_offset(pud, address);
	if (pmd_none(*pmd) || pmd_bad(*pmd) || !pmd_present(*pmd))
		return -EFAULT;
	if (pmd_trans_huge(*pmd)) {
		atomic_long_inc(&lkl_kernel_map2m_split_fallbacks);
		split_huge_pmd(vma, pmd, address);
	}
	if (pmd_leaf(*pmd))
		return -EOPNOTSUPP;
	if (pmd_none(*pmd)) {
		if (pte_alloc(mm, pmd))
			return -ENOMEM;
		return 1;
	}
	return 0;
}
#endif

#ifdef CONFIG_LKL_EXT_USER_THP
/* The PMD of `address` when it is a present leaf (no lock held: lkl_kernel_lookup_map2m rechecks it under the PMD lock), else NULL. */
static pmd_t *lkl_kernel_leaf_pmd(struct mm_struct *mm, unsigned long address)
{
	pgd_t *pgd = pgd_offset(mm, address);
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;

	if (pgd_none(*pgd) || pgd_bad(*pgd))
		return NULL;
	p4d = p4d_offset(pgd, address);
	if (p4d_none(*p4d) || p4d_bad(*p4d))
		return NULL;
	pud = pud_offset(p4d, address);
	if (pud_none(*pud) || pud_bad(*pud) || !pud_present(*pud))
		return NULL;
	pmd = pmd_offset(pud, address);
	if (pmd_none(*pmd) || pmd_bad(*pmd) || !pmd_present(*pmd) || !pmd_leaf(*pmd))
		return NULL;
	return pmd;
}
#endif

/*
 * What one fault projects: a PMD leaf of a 2 MiB-capable mm as one MAP2M (THP builds), otherwise the 4 KiB page (the native unit is one 4 KiB frame).
 * mmap_lock held.  Any page reference is returned in *page (released by the caller).  Errors are lkl_kernel_lookup's, plus -E2BIG (the leaf has to be
 * split) and -LKL_EXT_USER_E_LEAF_INELIGIBLE from the later project call.
 */
static int lkl_kernel_sample(struct mm_struct *mm,
#ifdef CONFIG_LKL_SMP
	unsigned long address, unsigned int flags,
#else
	unsigned long address, bool write_fault,
#endif
	struct lkl_ext_user_projection *op, struct page **page)
{
#ifdef CONFIG_LKL_SMP
	const bool write_fault = flags & FAULT_FLAG_WRITE;
#endif
	int error;
#ifdef CONFIG_LKL_EXT_USER_THP
	pmd_t *leaf = lkl_kernel_leaf_pmd(mm, address);

	if (leaf) {
		struct page *pages[4] = {};

		error = lkl_kernel_lookup_map2m(mm, leaf, address,
#ifdef CONFIG_LKL_SMP
						flags, op, pages);
#else
						write_fault, op, pages);
#endif
		*page = pages[0];
		return error;
	}
#endif
	error = lkl_kernel_lookup(mm, address, write_fault, op, page, NULL);
#ifdef CONFIG_LKL_SMP
	if (!error && !lkl_kernel_projection_satisfies(op->prot, flags)) {
		if (*page)
			put_page(*page);
		*page = NULL;
		error = -EFAULT;
	}
#endif
	return error;
}


/*
 * Fewer faults per page (the lease is held per fault, so FEWER faults is the lever: one fault costs a lease hand-off, a sleep/wake of a host thread when another
 * thread holds the lease).  /proc/lkl_faultaround, default 3:
 *   bit 0 (around): a READ fault on a file/shmem mapping also projects the present PTEs FORWARD of the faulting page up to the end of its 16-page (64 KiB)
 *         aligned window (what Linux's own fault-around mapped), in the same projection call;
 *   bit 1 (prefault): a WRITE fault on an anonymous or shmem mapping that continues a sequential run (the thread's previous 255 such faults were the preceding
 *         pages, see LKL_PREFAULT_MIN_RUN; and the VMA spans at least 1 MiB) populates the rest of the 64 KiB window in the same fault (handle_mm_fault per page, no retry flag so mmap_lock stays held) and projects
 *         those pages, so a zero-fill loop faults once per 16 pages instead of once per page.
 * Only pages FORWARD of the fault are projected: earlier ones of the window are usually natively mapped already and re-projecting them is wasted work.  Each
 * projected neighbour gets the MOST its PTE grants (see lkl_kernel_collect_around).  Class counters of the fault profile: class_calls/blocks/cycles[6] = around
 * projections / pages / cycles (collect + project), [7] = prefault runs / pages / cycles.
 */
#define LKL_FAULT_AROUND_PAGES 16U
/* Prefault is residency Linux would not have produced (mincore/pagemap/Rss/st_blocks show the extra pages, like THP would), so it only starts where it pays for itself and
 * cannot be seen by a short run: the thread must already have taken LKL_PREFAULT_MIN_RUN (255 = the u8 counter's maximum, so the first 256 pages of a run) consecutive page
 * faults, and the VMA must span at least LKL_PREFAULT_MIN_VMA_PAGES (1 MiB).  Touching up to 256 pages one after another is therefore EXACTLY Linux's residency whatever
 * the mapping is merged with (LTP mlock201: 8 pages, memset of 4, mlock2(ONFAULT) must lock 4); a longer sequential run runs at most one window (16 pages) ahead of the
 * touched pages.  The cost is the first 256 faults of each run, 4% of a 25 MiB zero-fill. */
#define LKL_PREFAULT_MIN_RUN 255U
#define LKL_PREFAULT_MIN_VMA_PAGES 256UL
static unsigned int lkl_kernel_faultaround_mode = 7;	/* bit0 around projection, bit1 sequential prefault, bit2 single lease hold per fault (resume inside the serving hold) */

/* mmap_lock and projection_lock held.  Samples the present PTEs of [from, to) (one 64 KiB window, same page table) under one PTL; each gets a page reference, released by the caller.
 * Each page is projected with the MOST its PTE grants (write_fault=true: WRITE only for a dirty+writable PTE), never less: a MAP replaces the native entry, so projecting a
 * neighbour read-only while it is natively writable would DOWNGRADE it and two pages of one window written alternately would fault forever (seen: 230 M faults at boot). */
static unsigned int lkl_kernel_collect_around(struct mm_struct *mm, struct vm_area_struct *vma,
	unsigned long from, unsigned long end,
	struct lkl_ext_user_projection *ops, struct page **pages)
{
	unsigned long start = max(from, vma->vm_start);
	unsigned long a, address = start;
	pgd_t *pgd = pgd_offset(mm, address);
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	pte_t *ptep;
	spinlock_t *ptl;
	unsigned int n = 0;

	if (pgd_none(*pgd) || pgd_bad(*pgd))
		return 0;
	p4d = p4d_offset(pgd, address);
	if (p4d_none(*p4d) || p4d_bad(*p4d))
		return 0;
	pud = pud_offset(p4d, address);
	if (pud_none(*pud) || pud_bad(*pud) || !pud_present(*pud))
		return 0;
	pmd = pmd_offset(pud, address);
	if (pmd_none(*pmd) || pmd_bad(*pmd) || !pmd_present(*pmd))
		return 0;
#ifdef CONFIG_LKL_EXT_USER_THP
	if (pmd_leaf(*pmd))
		return 0;	/* fault-around must never descend a PMD leaf */
#endif
	ptep = pte_offset_map_lock(mm, pmd, start, &ptl);
	if (!ptep)
		return 0;
	for (a = start; a < end; a += PAGE_SIZE) {
		pte_t pte = ptep_get(ptep + ((a - start) >> PAGE_SHIFT));

		if (!pte_present(pte))
			continue;
		if (lkl_kernel_pte_op(mm, vma, a, pte, true, &ops[n], &pages[n]))
			continue;
		n++;
	}
	pte_unmap_unlock(ptep, ptl);
	return n;
}

#ifdef CONFIG_MEMCG
#include <linux/memcontrol.h>
static bool lkl_kernel_prefault_memcg_ok(void)
{
	struct mem_cgroup *memcg;
	bool ok = true;

	rcu_read_lock();
	for (memcg = mem_cgroup_from_task(current); memcg; memcg = parent_mem_cgroup(memcg)) {
		unsigned long max = READ_ONCE(memcg->memory.max);

		if (max != PAGE_COUNTER_MAX &&
		    max < page_counter_read(&memcg->memory) + 4UL * LKL_FAULT_AROUND_PAGES) {
			ok = false;
			break;
		}
	}
	rcu_read_unlock();
	return ok;
}
#else
static bool lkl_kernel_prefault_memcg_ok(void) { return true; }
#endif

/* mmap_lock held for read.  Returns the end of the range this fault populated (0 = nothing); pages populated here may be projected writable. */
static unsigned long lkl_kernel_prefault(struct vm_area_struct *vma,
					 unsigned long address LKL_MEM_PARAM)
{
	struct thread_struct *t = &current->thread;
	unsigned long page = address >> PAGE_SHIFT, a, end, window = (unsigned long)LKL_FAULT_AROUND_PAGES * PAGE_SIZE;
	u64 start;

#ifdef CONFIG_LKL_SMP
	if (!(READ_ONCE(lkl_kernel_faultaround_mode) & 2) || !(vma->vm_flags & VM_WRITE) ||
#else
	if (!(lkl_kernel_faultaround_mode & 2) || !(vma->vm_flags & VM_WRITE) ||
#endif
	    (vma->vm_flags & (VM_GROWSDOWN | VM_LOCKED | VM_LOCKONFAULT | VM_IO | VM_PFNMAP | VM_MIXEDMAP | VM_HUGETLB)) ||
	    !(vma_is_anonymous(vma) || vma_is_shmem(vma)) || userfaultfd_armed(vma) ||
	    vma_pages(vma) < LKL_PREFAULT_MIN_VMA_PAGES)
		return 0;
	/* Speculative allocation must never be what pushes the system into reclaim/OOM: only prefault while a program's page still comes from above the low watermark (the
	 * free pages of the whole system include those kept for the kernel) and the task's memory cgroups (every level) keep headroom for a window; a memcg charge failure
	 * inside handle_mm_fault would otherwise leave a pending memcg OOM behind. */
	if (!user_pages_above(WMARK_LOW) || !lkl_kernel_prefault_memcg_ok())
		return 0;
	if (t->pf_last + 1 != page) {
		t->pf_last = page;
		t->pf_run = 0;
		return 0;
	}
	t->pf_last = page;
	if (t->pf_run < 255)
		t->pf_run++;
	if (t->pf_run < LKL_PREFAULT_MIN_RUN)
		return 0;
	start = lkl_cpu_acct_tsc();
	end = min((address & ~(window - 1)) + window, vma->vm_end);
	for (a = (address & PAGE_MASK) + PAGE_SIZE; a < end; a += PAGE_SIZE) {
		vm_fault_t f = handle_mm_fault(vma, a, FAULT_FLAG_USER | FAULT_FLAG_WRITE, NULL);

		if (f & (VM_FAULT_ERROR | VM_FAULT_RETRY | VM_FAULT_COMPLETED))
			break;
	}
	if (a > (address & PAGE_MASK) + PAGE_SIZE) {
		LKL_FAULT_ADD(class_calls[7], 1);
		LKL_FAULT_ADD(class_blocks[7], (a - (address & PAGE_MASK)) / PAGE_SIZE - 1);
		LKL_FAULT_ADD(class_cycles[7], lkl_cpu_acct_tsc() - start);
	}
	LKL_MEM_TSC(LKL_PF_FAULT_PREFAULT, start, lkl_cpu_acct_tsc());
	t->pf_last = (a - PAGE_SIZE) >> PAGE_SHIFT;	/* the next fault of a continuing run is the first page not populated */
	return a > (address & PAGE_MASK) + PAGE_SIZE ? a : 0;
}


/* mmap_lock held for read.  End of the range (forward of the faulting page) this fault projects beyond the page itself; 0 = just the page. */
static unsigned long lkl_kernel_fault_range(struct vm_area_struct *vma,
					    unsigned long address,
					    unsigned int flags LKL_MEM_PARAM)
{
	unsigned long window = (unsigned long)LKL_FAULT_AROUND_PAGES * PAGE_SIZE;


	if (flags & FAULT_FLAG_WRITE)
		return lkl_kernel_prefault(vma, address LKL_MEM_PASS(pf));
#ifdef CONFIG_LKL_SMP
	if ((READ_ONCE(lkl_kernel_faultaround_mode) & 1) && vma->vm_file &&
	    !(vma->vm_flags & (VM_IO | VM_PFNMAP | VM_MIXEDMAP | VM_HUGETLB)))
#else
	if ((lkl_kernel_faultaround_mode & 1) && vma->vm_file && !(vma->vm_flags & (VM_IO | VM_PFNMAP | VM_MIXEDMAP | VM_HUGETLB)))
#endif
		return min((address & ~(window - 1)) + window, vma->vm_end);
	return 0;
}

#include <linux/proc_fs.h>
#include <linux/uaccess.h>
static int lkl_faultaround_show(struct seq_file *m, void *v)
{
#ifdef CONFIG_LKL_SMP
	seq_printf(m, "%u\n", READ_ONCE(lkl_kernel_faultaround_mode));
#else
	seq_printf(m, "%u\n", lkl_kernel_faultaround_mode);
#endif
	return 0;
}
static int lkl_faultaround_open(struct inode *inode, struct file *file)
{
	return single_open(file, lkl_faultaround_show, NULL);
}
static ssize_t lkl_faultaround_write(struct file *file, const char __user *buf, size_t len, loff_t *off)
{
	char tmp[8] = { 0 };
	unsigned int v;

	if (len >= sizeof(tmp) || copy_from_user(tmp, buf, len) || kstrtouint(strim(tmp), 0, &v))
		return -EINVAL;
	WRITE_ONCE(lkl_kernel_faultaround_mode, v & 7);
	return len;
}
static const struct proc_ops lkl_faultaround_ops = {
	.proc_open = lkl_faultaround_open, .proc_read = seq_read, .proc_write = lkl_faultaround_write,
	.proc_lseek = seq_lseek, .proc_release = single_release,
};
#ifdef CONFIG_LKL_EXT_USER_STATS
static int lkl_projection_show(struct seq_file *m, void *v)
{
	seq_printf(m,
		"sigbus_erange %ld\nsigbus_eopnotsupp %ld\nsigbus_enomem %ld\nsigbus_eio %ld\nsigbus_vm_fault %ld\n"
		"sigbus_last_addr %lx\nsigbus_last_cause %lx\n",
		atomic_long_read(&lkl_kernel_sigbus_cause[0]),
		atomic_long_read(&lkl_kernel_sigbus_cause[1]),
		atomic_long_read(&lkl_kernel_sigbus_cause[2]),
		atomic_long_read(&lkl_kernel_sigbus_cause[3]),
		atomic_long_read(&lkl_kernel_sigbus_cause[4]),
		atomic_long_read(&lkl_kernel_sigbus_last_addr),
		atomic_long_read(&lkl_kernel_sigbus_last_cause));
	/* Fault classes of the projected faults (see lkl_kernel_fault_class), read by the console sampler to rank where faults come from. */
	seq_printf(m,
		"fault_calls %llu\nfault_anon_w %llu\nfault_anon_r %llu\nfault_file_x %llu\nfault_file_r %llu\nfault_file_w %llu\nfault_shared %llu\n"
		"fault_major %llu\nfault_write %llu\nfault_file %llu\nfault_anon_w_2m %ld\n",
		LKL_FAULT_READ(calls),
		LKL_FAULT_READ(class_calls[0]), LKL_FAULT_READ(class_calls[1]), LKL_FAULT_READ(class_calls[2]),
		LKL_FAULT_READ(class_calls[3]), LKL_FAULT_READ(class_calls[4]), LKL_FAULT_READ(class_calls[5]),
		LKL_FAULT_READ(major_calls), LKL_FAULT_READ(write_calls), LKL_FAULT_READ(file_calls),
		atomic_long_read(&lkl_kernel_anon_w_2m));
	{
		static const char *const cname[6] = { "anon_w", "anon_r", "file_x", "file_r", "file_w", "shared" };
		unsigned int c;

		for (c = 0; c < 6; c++)
			seq_printf(m, "pq_%s n=%llu lock=%llu flush=%llu lookup=%llu project=%llu\n", cname[c],
				   lkl_pq_read(c, 0), lkl_pq_read(c, 1),
				   lkl_pq_read(c, 2), lkl_pq_read(c, 3),
				   lkl_pq_read(c, 4));
	}
#ifdef CONFIG_LKL_SMP
	{	/* the same fields by how many faults of the process were inside the lookup + project legs when this one pinned (projector->busy, itself included): 1, 2, 3-4, 5-8, 9-16, 17+ */
		static const char *const bname[LKL_BUSY_BUCKETS] = { "1", "2", "3_4", "5_8", "9_16", "17p" };
		unsigned int b;

		for (b = 0; b < LKL_BUSY_BUCKETS; b++)
			seq_printf(m, "pq_busy_%s n=%llu lock=%llu flush=%llu lookup=%llu project=%llu\n", bname[b],
				   lkl_busy_read(b, 0), lkl_busy_read(b, 1),
				   lkl_busy_read(b, 2), lkl_busy_read(b, 3),
				   lkl_busy_read(b, 4));
	}
#endif
	lkl_projection_trace_show(m);
#if defined(LKL_MM_DIAG) && LKL_MM_DIAG
	{
		struct lkl_mm_diag_cpu sum = {};
		unsigned int cpu;

		for (cpu = 0; cpu <= NR_CPUS; cpu++) {
			const struct lkl_mm_diag_cpu *d = &lkl_mm_diag[cpu];

			sum.fork_starts += READ_ONCE(d->fork_starts);
			sum.fork_unmap_ops += READ_ONCE(d->fork_unmap_ops);
			sum.fork_unmap_slots += READ_ONCE(d->fork_unmap_slots);
			sum.fork_protect_ops += READ_ONCE(d->fork_protect_ops);
			sum.fork_protect_slots += READ_ONCE(d->fork_protect_slots);
			sum.projection_only_faults += READ_ONCE(d->projection_only_faults);
			sum.strict_starts += READ_ONCE(d->strict_starts);
			sum.relaxed_starts += READ_ONCE(d->relaxed_starts);
			sum.busy_waits += READ_ONCE(d->busy_waits);
			sum.stale_retries += READ_ONCE(d->stale_retries);
			sum.slow_installs += READ_ONCE(d->slow_installs);
		}
		seq_printf(m, "mm_diag fork_ranges=%llu fork_unmap_ops=%llu fork_unmap_slots=%llu fork_protect_ops=%llu fork_protect_slots=%llu projection_only_faults=%llu strict_starts=%llu relaxed_starts=%llu busy_waits=%llu stale_retries=%llu slow_installs=%llu\n",
			   sum.fork_starts, sum.fork_unmap_ops, sum.fork_unmap_slots,
			   sum.fork_protect_ops, sum.fork_protect_slots,
			   sum.projection_only_faults, sum.strict_starts,
			   sum.relaxed_starts, sum.busy_waits,
			   sum.stale_retries, sum.slow_installs);
	}
#endif
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
	seq_printf(m, "proj_audit_unsupported %lld\n",
		   atomic64_read(&lkl_proj_audit_unsupported));
#endif
#if defined(LKL_MM_DIAG) && LKL_MM_DIAG && defined(CONFIG_LKL_SMP)
	lkl_cpu_relax_nap_sites(m);
#endif
#ifdef CONFIG_LKL_EXT_USER_THP
	seq_printf(m,
		"map2m_capable_attaches %ld\nmap2m_sent %ld\n"
		"map2m_split_fallbacks %ld\n"
		"map2m_ineligible_no_cap %ld\n"
		"map2m_ineligible_vma_partial %ld\n"
		"map2m_ineligible_permission %ld\n"
		"map2m_ineligible_ram %ld\n"
		"map2m_ineligible_folio %ld\n"
		"map2m_ineligible_offset %ld\n"
		"map2m_ineligible_native %ld\n"
		"map2m_ineligible_invalid %ld\n",
		atomic_long_read(&lkl_kernel_map2m_capable_attaches),
		atomic_long_read(&lkl_kernel_map2m_sent),
		atomic_long_read(&lkl_kernel_map2m_split_fallbacks),
		atomic_long_read(&lkl_kernel_map2m_ineligible[LKL_MAP2M_NO_CAP]),
		atomic_long_read(&lkl_kernel_map2m_ineligible[LKL_MAP2M_VMA_PARTIAL]),
		atomic_long_read(&lkl_kernel_map2m_ineligible[LKL_MAP2M_PERMISSION]),
		atomic_long_read(&lkl_kernel_map2m_ineligible[LKL_MAP2M_RAM]),
		atomic_long_read(&lkl_kernel_map2m_ineligible[LKL_MAP2M_FOLIO]),
		atomic_long_read(&lkl_kernel_map2m_ineligible[LKL_MAP2M_OFFSET]),
		atomic_long_read(&lkl_kernel_map2m_ineligible[LKL_MAP2M_NATIVE]),
		atomic_long_read(&lkl_kernel_map2m_ineligible[LKL_MAP2M_INVALID]));
#endif
	return 0;
}

static int lkl_projection_open(struct inode *inode, struct file *file)
{
	return single_open(file, lkl_projection_show, NULL);
}

static const struct proc_ops lkl_projection_ops = {
	.proc_open = lkl_projection_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};
#endif
/* /proc/lkl_fsplit: the fault-time split counters (ext_user.h LKL_FSPLIT_*; counted only with -DLKL_FAULT_SPLIT=1, all zero otherwise), for guest-side measurements. */
static int lkl_fsplit_show(struct seq_file *m, void *v)
{
	static const char *const group[] = { "minor", "retry", "major", "mmap", "fault" };
	u64 s[LKL_FSPLIT_N];
	unsigned int i;

	lkl_ext_user_fault_split_snapshot(s, LKL_FSPLIT_N);
	for (i = 0; i < ARRAY_SIZE(group); i++)
		seq_printf(m, "%s fast_n %llu fast_cycles %llu slow_n %llu slow_cycles %llu\n", group[i], s[4 * i], s[4 * i + 1], s[4 * i + 2], s[4 * i + 3]);
	seq_printf(m, "vma_ok %llu\nvma_retry %llu\nvma_other %llu\nslow_threshold_cycles %llu\n", s[LKL_FSPLIT_VMA], s[LKL_FSPLIT_VMA + 1], s[LKL_FSPLIT_VMA + 2], LKL_FSPLIT_SLOW_CYCLES);
	return 0;
}
static int lkl_fsplit_open(struct inode *inode, struct file *file)
{
	return single_open(file, lkl_fsplit_show, NULL);
}
static const struct proc_ops lkl_fsplit_ops = {
	.proc_open = lkl_fsplit_open, .proc_read = seq_read, .proc_lseek = seq_lseek, .proc_release = single_release,
};
static int __init lkl_faultaround_init(void)
{
	proc_create("lkl_faultaround", 0644, NULL, &lkl_faultaround_ops);
	proc_create("lkl_fsplit", 0444, NULL, &lkl_fsplit_ops);
#ifdef CONFIG_LKL_EXT_USER_STATS
	proc_create("lkl_projection", 0444, NULL, &lkl_projection_ops);
#endif
	return 0;
}
late_initcall(lkl_faultaround_init);
#ifdef CONFIG_LKL_SMP
/* The 2 MiB block a leaf of a THP build would cover, else the page. */
static bool lkl_kernel_block_invalidating(struct lkl_ext_mm *context, unsigned long address)
{
	const unsigned long mask = IS_ENABLED(CONFIG_LKL_EXT_USER_THP) ? PMD_MASK : PAGE_MASK;

	return lkl_inval_overlaps(&context->inval, address & mask, (address & mask) + ~mask + 1);
}

/* The PTE sample holds page references, not projection_lock. The checked host
 * call compares revoke_seq while owning the same vmproj lock as every revoke.
 * -ESTALE asks the caller to use the original locked path after three races. */
static int lkl_kernel_project_checked_page(struct mm_struct *mm,
					    unsigned long address,
					    unsigned int flags LKL_MEM_PARAM)
{
	struct lkl_ext_mm *context = mm->context.ext_user;
	unsigned int attempt;
	u64 pq_lock = 0, pq_flush = 0;	/* projection_lock wait and pending-revocation flush of the -ESTALE legs, charged to the fault when it succeeds */

	for (attempt = 0; attempt < 3; attempt++) {
		struct lkl_kernel_projector *target;
		struct lkl_ext_user_projection single;
		struct lkl_ext_user_projection *op = &single;
		u64 *const revoke_seq = lkl_kernel_revoke_seq(context, address);	/* a 2 MiB leaf's too */
		u64 seq;
		int error;
		u64 t_start = lkl_cpu_acct_tsc(), t_sample;
		struct page *page = NULL;
		unsigned int busy;
		bool block_busy;

		target = lkl_kernel_projector_pin(context, task_tgid_nr(current));
		if (!target || READ_ONCE(context->dying)) {
			if (target)
				lkl_kernel_projector_unpin(target);
			return -ENODEV;
		}
		busy = lkl_busy_bucket(atomic_read(&target->busy));
		/* Acquire pairs with the release increments (queue, START): a reader that sees START's value sees its range, looked up next.  The sample below is ordered after that. */
		seq = __atomic_load_n(revoke_seq, __ATOMIC_ACQUIRE);
		block_busy = lkl_kernel_block_invalidating(context, address);
		if (block_busy && lkl_inval_overlaps(&context->inval, address & PAGE_MASK, (address & PAGE_MASK) + PAGE_SIZE)) {
			lkl_kernel_projector_unpin(target);
			return -EBUSY;
		}
		error = lkl_kernel_sample(mm, address, flags, op, &page);
		if (!error && block_busy && op->length > PAGE_SIZE) {
			lkl_kernel_projector_unpin(target);
			if (page)
				put_page(page);
			return -EBUSY;
		}
		t_sample = lkl_cpu_acct_tsc();
		if (!error && lkl_kernel_revoke_queued(context, op->address, op->address + op->length)) {
			error = -ESTALE;
			lkl_kernel_projector_unpin(target);
			if (page)
				put_page(page);
			{
				u64 t_lock = lkl_cpu_acct_tsc(), t_held;

				LKL_MEM_PROJECT_LOCK(context, P_FLUSH);
				t_held = lkl_cpu_acct_tsc();
				lkl_kernel_flush_locked(context);
				pq_lock += t_held - t_lock;
				pq_flush += lkl_cpu_acct_tsc() - t_held;
			}
			lkl_projection_unlock(context);
			goto stale;
		}
		if (!error)
			error = lkl_kernel_projection_ops->project_checked(
				target->opaque, op, 1, revoke_seq, seq);
		lkl_kernel_projector_unpin(target);
		if (page)
			put_page(page);
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
		if (!error) {
			LKL_MEM_PROJECT_LOCK(context, P_AUDIT);
			lkl_kernel_audit_record_locked(context, op->address, op->length);
			lkl_projection_unlock(context);
		}
#endif
		if (!error) {
			struct vm_area_struct *vma = lkl_kernel_vma_at(mm, address);
			unsigned int slot = lkl_mm_stats_slot();
			u64 *c = lkl_fault_cpu[slot].pq[vma ?
				lkl_kernel_fault_class(vma) : 5];
			u64 *b = lkl_fault_cpu[slot].busy[busy];
			u64 lookup = t_sample - t_start;
			u64 project = lkl_cpu_acct_tsc() - t_sample;

			if (slot == NR_CPUS) {
				__atomic_fetch_add(&c[0], 1, __ATOMIC_RELAXED);
				__atomic_fetch_add(&c[1], pq_lock, __ATOMIC_RELAXED);
				__atomic_fetch_add(&c[2], pq_flush, __ATOMIC_RELAXED);
				__atomic_fetch_add(&c[3], lookup, __ATOMIC_RELAXED);
				__atomic_fetch_add(&c[4], project, __ATOMIC_RELAXED);
				__atomic_fetch_add(&b[0], 1, __ATOMIC_RELAXED);
				__atomic_fetch_add(&b[1], pq_lock, __ATOMIC_RELAXED);
				__atomic_fetch_add(&b[2], pq_flush, __ATOMIC_RELAXED);
				__atomic_fetch_add(&b[3], lookup, __ATOMIC_RELAXED);
				__atomic_fetch_add(&b[4], project, __ATOMIC_RELAXED);
			} else {
				c[0]++;
				c[1] += pq_lock;
				c[2] += pq_flush;
				c[3] += lookup;
				c[4] += project;
				b[0]++;
				b[1] += pq_lock;
				b[2] += pq_flush;
				b[3] += lookup;
				b[4] += project;
			}
		}
		if (error == -ESTALE) {
stale:
#if defined(LKL_MM_DIAG) && LKL_MM_DIAG
			LKL_DIAG_ADD(stale_retries, 1);
#endif
			continue;
		}
		/* Optional THP leaf split needs the locked projection path. */
		if (error == -E2BIG
#ifdef CONFIG_LKL_EXT_USER_THP
		    || error == -LKL_EXT_USER_E_LEAF_INELIGIBLE
#endif
		    )
			return error;
		if (unlikely(error && error != -ENOMEM && error != -EAGAIN &&
			     error != -EBUSY && error != -ENODEV &&
			     error != -EFAULT && error != -ERANGE)) {
			atomic_long_inc(&lkl_kernel_map_refused);
			lkl_ext_user_record_map_refused(error, op->prot, op->address);
			return -EIO;
		}
		return error;
	}
	return -ESTALE;
}
#endif


/* mmap_lock held. projection_lock serializes the PTL sample and native
 * installation with notifier START and with queued revocations. */
static int lkl_kernel_project_page(struct mm_struct *mm, unsigned long address,
#ifdef CONFIG_LKL_SMP
	unsigned int flags, unsigned long range_end
#else
	bool write_fault, unsigned long range_end
#endif
	LKL_MEM_PARAM)
{
	struct lkl_ext_mm *context = mm->context.ext_user;
	struct lkl_kernel_projector *projector, *target;
	struct lkl_ext_user_projection op;
	struct page *page;
	int error;
#ifdef CONFIG_LKL_EXT_USER_THP
	bool leaf_fallback;
#endif
#ifdef CONFIG_LKL_SMP
	if (range_end <= (address & PAGE_MASK) + PAGE_SIZE) {
		error = lkl_kernel_project_checked_page(mm, address, flags LKL_MEM_PASS(pf));
		if (error == -ESTALE) {
#if defined(LKL_MM_DIAG) && LKL_MM_DIAG
			LKL_DIAG_ADD(slow_installs, 1);
#endif
		} else if (error != -E2BIG
#ifdef CONFIG_LKL_EXT_USER_THP
			   && error != -LKL_EXT_USER_E_LEAF_INELIGIBLE
#endif
			   ) {
			return error;
		}
	}
#endif
#ifdef CONFIG_LKL_EXT_USER_THP
retry_after_split:
	leaf_fallback = false;
#endif
	target = NULL;
	LKL_MEM_PROJECT_LOCK(context, P_INSTALL);
#ifdef CONFIG_LKL_SMP
	{
		/* the block of a 2 MiB leaf, or the page and what is projected with it */
		const unsigned long mask = IS_ENABLED(CONFIG_LKL_EXT_USER_THP) ? PMD_MASK : PAGE_MASK;
		const unsigned long start = address & mask;

		if (lkl_kernel_revoke_queued(context, start, max(range_end, start + ~mask + 1)))
			lkl_kernel_flush_locked(context);
	}
#else
	lkl_kernel_flush_locked(context);
#endif
	list_for_each_entry(projector, &context->projectors, link)
		if (projector->tgid == task_tgid_nr(current)) {
			target = projector;
			break;
		}
	if (!target || context->dying) {
		error = -ENODEV;
		goto out;
	}
#ifdef CONFIG_LKL_SMP
	if (lkl_inval_overlaps(&context->inval, address & PAGE_MASK, (address & PAGE_MASK) + PAGE_SIZE)) {
		error = -EBUSY;
		goto out;
	}
	page = NULL;
	error = lkl_kernel_sample(mm, address, flags, &op, &page);
	if (!error && op.length > PAGE_SIZE && lkl_kernel_block_invalidating(context, address)) {
		if (page)
			put_page(page);
		error = -EBUSY;
		goto out;
	}
	/* The faulting page is what the task waits for: its neighbours can fault on their own. */
	if (range_end > (address & PAGE_MASK) + PAGE_SIZE && lkl_inval_overlaps(&context->inval, address & PAGE_MASK, range_end))
		range_end = 0;
#else
	error = lkl_kernel_sample(mm, address, write_fault, &op, &page);
#endif
	if (!error) {
		/*
		 * Installing ONE native mapping may fail for lack of host memory (a page-table page): nothing native-visible was
		 * created and Linux's PTE is untouched, so this is a fault the task can be given an answer for (SIGBUS in
		 * lkl_kernel_page_fault), never a reason to end the core.  Revocations stay fatal in lkl_kernel_project(): a failed
		 * unmap/protect could leave a stale native PFN.  Any other MAP failure is still a core bug (panic).
		 */
#ifdef CONFIG_LKL_EXT_USER_THP
		if (op.kind == LKL_EXT_USER_PROJECT_MAP2M)
			atomic_long_inc(&lkl_kernel_map2m_sent);
#endif
		error = lkl_kernel_projection_ops->project(target->opaque, &op, 1);
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
		if (!error)
			lkl_kernel_audit_record_locked(context, op.address, op.length);
#endif
#ifdef CONFIG_LKL_EXT_USER_THP
		if (op.kind == LKL_EXT_USER_PROJECT_MAP2M &&
		    error == -LKL_EXT_USER_E_LEAF_INELIGIBLE) {
			atomic_long_inc(&lkl_kernel_map2m_ineligible[LKL_MAP2M_NATIVE]);
			leaf_fallback = true;
		}
#endif
		if (unlikely(error && error != -ENOMEM && error != -EAGAIN
#ifdef CONFIG_LKL_EXT_USER_THP
			     && !leaf_fallback
#endif
			     )) {
			/*
			 * The core refused a MAP (a disagreement between this side and the native rules, e.g. an unsupported protection).  Nothing
			 * native-visible was created, so this is a fault the task can be given an answer for (SIGBUS in lkl_kernel_page_fault), never a
			 * reason to end the core: the state that triggers it is user-controlled.  Revocations stay fatal in lkl_kernel_project().
			 */
			atomic_long_inc(&lkl_kernel_map_refused);
			lkl_ext_user_record_map_refused(error, op.prot, op.address);	/* no printk here: lease and projection_lock are held (fault_log.h) */
			error = -EIO;
		}
		if (page)
			put_page(page);
		if (!error && op.kind == LKL_EXT_USER_PROJECT_MAP && range_end > (address & PAGE_MASK) + PAGE_SIZE) {
			struct vm_area_struct *vma = lkl_kernel_vma_at(mm, address);
			struct lkl_ext_user_projection ops[LKL_FAULT_AROUND_PAGES];
			struct page *pages[LKL_FAULT_AROUND_PAGES];
			unsigned int n, i;
			u64 start = lkl_cpu_acct_tsc();

			n = vma ? lkl_kernel_collect_around(mm, vma, (address & PAGE_MASK) + PAGE_SIZE, min(range_end, vma->vm_end), ops, pages) : 0;
			if (n) {
				/* Best effort: the faulting page is installed; a failure here only means those pages fault on their own. */
				(void)lkl_kernel_projection_ops->project(target->opaque, ops, n);
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
				for (i = 0; i < n; i++)
					lkl_kernel_audit_record_locked(context,
								ops[i].address, ops[i].length);
#endif
				for (i = 0; i < n; i++)
					if (pages[i])
						put_page(pages[i]);
				LKL_FAULT_ADD(class_calls[6], 1);
				LKL_FAULT_ADD(class_blocks[6], n);
				LKL_FAULT_ADD(class_cycles[6], lkl_cpu_acct_tsc() - start);
			}
		}
	}
#ifdef CONFIG_LKL_EXT_USER_THP
	else if (error == -E2BIG)
		leaf_fallback = true;
	if (leaf_fallback) {
		/* Split outside projection_lock: notifier START synchronously
		 * revokes the old leaf before its frames can be reused. */
		lkl_projection_unlock(context);
		error = lkl_kernel_split_map2m(mm, address);
		if (error == 1)
			return 0; /* file/shmem: refault into PTE table */
		if (error)
			return error;
		goto retry_after_split;
	}
#endif
out:
	lkl_projection_unlock(context);
	return error;
}

#ifdef CONFIG_LKL_SMP
/* Only after dropping mmap_lock and projection_lock: END needs to finish
 * taking the caller's MM locks and drain its revocations before waking us. */
static int lkl_kernel_wait_invalidation(struct lkl_ext_mm *context, unsigned long address)
{
	return wait_event_killable(context->invalidate_wait,
		!lkl_kernel_block_invalidating(context, address) || READ_ONCE(context->dying));
}
#endif

int lkl_ext_user_project_page_mm_cpu_held(struct mm_struct *mm, u64 address)
{
	int error;

	if (!lkl_ext_user_mm_managed(mm) || address >= LKL_EXT_USER_TASK_SIZE)
		return -EFAULT;
#ifdef CONFIG_LKL_SMP
retry:
#endif
	mmap_read_lock(mm);
#ifdef CONFIG_LKL_SMP
	error = lkl_kernel_project_page(mm, address, 0, 0 LKL_MEM_PASS(NULL));
#else
	error = lkl_kernel_project_page(mm, address, false, 0 LKL_MEM_PASS(NULL));
#endif
	mmap_read_unlock(mm);
#ifdef CONFIG_LKL_SMP
	if (error == -EBUSY) {
		error = lkl_kernel_wait_invalidation(mm->context.ext_user, address);
		if (!error)
			goto retry;
		return error;
	}
#endif
	return error == -EAGAIN ? -ENOMEM : error;	/* explicit projections cannot retry a host shortage */
}

int lkl_ext_user_project_page_cpu_held(struct lkl_external_task *handle,
	u64 address)
{
	int error = lkl_ext_user_begin_cpu_held(handle);

	if (error)
		return error;
	error = lkl_ext_user_project_page_mm_cpu_held(current->mm, address);
	lkl_ext_user_end_cpu_held(handle);
	return error;
}

int lkl_ext_user_project_page(struct lkl_external_task *handle, u64 address)
{
	int error = lkl_ext_user_begin(handle);

	if (error)
		return error;
	error = lkl_ext_user_project_page_mm_cpu_held(current->mm, address);
	lkl_ext_user_end(handle);
	return error;
}

static atomic_long_t lkl_kernel_fault_signals;

static long lkl_kernel_fault_signal(struct lkl_external_task *handle,
	int signal, int code, u64 address, u32 error_code)
{
	const long n = atomic_long_inc_return(&lkl_kernel_fault_signals);
	const u32 tn = ++current->thread.fault.logged;

	/* A task that retries the same refused access (Path of Exile 2: two threads spinning
	 * in Wine's segv_handler, ~50k faults/s; Borderlands 4: a "Background Work" thread, 43 million
	 * faults at RIP 0) shows up as a burst of identical lines.  Logged: the first 64 fault signals of
	 * the boot, every 65536th, and per TASK the first 8, then every power of two (the first faults of
	 * a storm are the ones that matter, and a global counter has spent its 64 long before a game starts).
	 * rip/rsp/fs/gs are the interrupted context: a first access at -0x18 with fs=0 is a TLS slot of a
	 * thread whose FS base was lost, the same address with fs != 0 is a NULL pointer's field. */
	if (n <= 64 || !(n & 0xffff) || tn <= 8 || is_power_of_2(tn)) {
		const struct pt_regs *r = &current->thread.regs;

		pr_info("lkl fault signal #%ld: %s[%d] sig=%d code=%d addr=%#llx err=%#x tn=%u rip=%#llx rsp=%#llx fs=%#llx gs=%#llx\n",
			n, current->comm, task_pid_nr(current), signal, code, address, error_code, tn,
			(unsigned long long)r->ip, (unsigned long long)r->sp,
			(unsigned long long)current->thread.fs_base, (unsigned long long)current->thread.gs_base);
	}
	lkl_ext_user_set_sync_fault(handle, signal, code, address, 14, error_code);
	return LKL_EXT_USER_RESUME;
}

static long lkl_kernel_page_fault(struct lkl_external_task *handle, u64 address,
	u32 error_code, struct lkl_ext_user_regs *regs, bool cpu_held LKL_MEM_PARAM)
{
	unsigned int flags = FAULT_FLAG_DEFAULT | FAULT_FLAG_USER;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	vm_fault_t fault;
	u64 start = lkl_cpu_acct_tsc(), lease, before;
	unsigned long range_end;
	long result;
	int error, code = SEGV_MAPERR;
#ifdef CONFIG_PER_VMA_LOCK
	bool vma_try = READ_ONCE(lkl_kernel_vma_lock);
#endif
#if defined(LKL_PF) && LKL_PF
	u64 pf_leg;
#endif

	if (!handle || !regs || error_code & ~(LKL_EXT_USER_PF_PRESENT |
	    LKL_EXT_USER_PF_WRITE | LKL_EXT_USER_PF_USER |
	    LKL_EXT_USER_PF_RESERVED | LKL_EXT_USER_PF_INSTRUCTION))
		return -EINVAL;
	error = cpu_held ? lkl_ext_user_begin_cpu_held(handle) :
		lkl_ext_user_begin_acct(handle, LKL_CPU_ACCT_HOLD_FAULT);
	if (error)
		return error;
	lease = lkl_cpu_acct_tsc();
	LKL_FAULT_ADD(calls, 1);
	LKL_FAULT_ADD(wait_cycles, lease - start);
	{
		struct lkl_ext_acct_stamps *stamps = lkl_external_task_acct_slot(handle);
		u64 acquired = stamps ? stamps->acquired_tsc : 0, queue, handoff;
		unsigned int b;

		if (acquired >= start && lease >= acquired) {
#if defined(LKL_PF) && LKL_PF
			if (pf && !cpu_held) {
				u64 pf_acquired = lkl_pf_tsc_ns(acquired);

				lkl_pf_fault_add(pf, LKL_PF_FAULT_TOKEN,
						 lkl_pf_tsc_ns(start), pf_acquired);
				lkl_pf_fault_add(pf, LKL_PF_FAULT_BIND,
						 pf_acquired, lkl_pf_tsc_ns(lease));
			}
#endif
			queue = acquired - start;
			LKL_FAULT_ADD(queue_cycles, queue);
			LKL_FAULT_ADD(bind_cycles, lease - acquired);
			b = queue ? 64u - (unsigned int)__builtin_clzll(queue) : 0u;
			LKL_FAULT_ADD(queue_hist[min(b, 23u)], 1);
			if (queue > LKL_FAULT_CONTENDED_CYCLES) {
				LKL_FAULT_ADD(contended_calls, 1);
				if (LKL_FAULT_SPLIT) {
					handoff = lkl_cpu_acct_handoff_tsc();
					if (handoff >= start && acquired >= handoff) {
						LKL_FAULT_ADD(handoff_calls, 1);
						LKL_FAULT_ADD(handoff_cycles, acquired - handoff);
					}
				}
			}
		}
	}
	lkl_mm_profile_add(&lkl_kernel_native_ready_profile.misses, 1);
	mm = current->mm;
	if (!lkl_ext_user_mm_native_projected(mm)) {
		result = -ENODEV;
		goto out;
	}
	current->thread.cr2 = address;
	memcpy(&current->thread.regs, regs, sizeof(current->thread.regs));
	current->thread.fs_base = regs->fs_base;
	current->thread.gs_base = regs->gs_base;
	lkl_ldt_import(current, regs);
	if (error_code & LKL_EXT_USER_PF_WRITE) {
		flags |= FAULT_FLAG_WRITE;
		LKL_FAULT_ADD(write_calls, 1);
	}
	if (error_code & LKL_EXT_USER_PF_INSTRUCTION)
		flags |= FAULT_FLAG_INSTRUCTION;
	if (address >= LKL_EXT_USER_TASK_SIZE ||
	    (error_code & LKL_EXT_USER_PF_RESERVED)) {
		/* x86 do_kern_addr_fault() -> bad_area_nosemaphore(): a user access to a kernel-half address is SEGV_MAPERR (a reserved-bit fault keeps ACCERR). */
		result = lkl_kernel_fault_signal(handle, SIGSEGV,
			address >= LKL_EXT_USER_TASK_SIZE ? SEGV_MAPERR : SEGV_ACCERR,
			address, error_code);
		goto out;
	}
#ifdef CONFIG_PER_VMA_LOCK
	/*
	 * The x86 handler's first step (arch/x86/mm/fault.c, CONFIG_PER_VMA_LOCK): try the per-VMA read lock, so handle_mm_fault() (where a fault sleeps on a page lock, a
	 * reclaim, an allocation) does not hold mmap_lock and a concurrent mmap/munmap/mprotect writer no longer queues every other faulting thread behind it.  Once per fault; a
	 * missing VMA, an access error, VM_FAULT_RETRY and an error all fall back to the mmap_lock path below, which redoes the fault and reports errors exactly as before.  A resolved fault is also
	 * PROJECTED under the VMA lock alone (the helpers find the VMA through lkl_kernel_vma_at; every other structure they touch is protected by the PTL and the projection protocol, as before), so the
	 * whole fault takes no mmap_lock; after a VM_FAULT_COMPLETED (the lock was dropped for IO) the projection takes mmap_read_lock (project_unlocked).  Kill switch: lkl_vma_lock=0 on the guest command line (/sys/module/kernel/parameters).
	 */
	if (vma_try) {
		vma_try = false;
		vma = lock_vma_under_rcu(mm, address);
		if (!vma) {
			LKL_FSP_COUNT(LKL_FSPLIT_VMA + 2);
		} else if (((flags & FAULT_FLAG_WRITE) && !(vma->vm_flags & VM_WRITE)) ||
			   ((flags & FAULT_FLAG_INSTRUCTION) && !(vma->vm_flags & VM_EXEC)) ||
			   (!(flags & (FAULT_FLAG_WRITE | FAULT_FLAG_INSTRUCTION)) &&
			    !(vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC)))) {
			vma_end_read(vma);
			LKL_FSP_COUNT(LKL_FSPLIT_VMA + 2);
		} else {
			before = lkl_cpu_acct_tsc();
			fault = handle_mm_fault(vma, address & PAGE_MASK, flags | FAULT_FLAG_VMA_LOCK, NULL);
			{
				u64 end = lkl_cpu_acct_tsc();

				LKL_MEM_TSC(LKL_PF_FAULT_MM, before, end);
#if defined(LKL_PF) && LKL_PF
				if (pf)
					pf->vm_fault |= (__force unsigned int)fault;
#endif
				before = end - before;
			}
			LKL_FAULT_ADD(mm_fault_cycles, before);
			LKL_FSP_NOTE((fault & VM_FAULT_MAJOR) ? LKL_FSPLIT_MAJOR : (fault & VM_FAULT_RETRY) ? LKL_FSPLIT_RETRY : LKL_FSPLIT_MINOR, before);
			if (fault & VM_FAULT_MAJOR) {
				LKL_FAULT_ADD(major_calls, 1);
				LKL_FAULT_ADD(major_cycles, before);
			}
			if (!(fault & (VM_FAULT_RETRY | VM_FAULT_ERROR))) {
				if (fault & VM_FAULT_COMPLETED)
					goto project_unlocked;	/* the lock was dropped inside handle_mm_fault */
				LKL_FSP_COUNT(LKL_FSPLIT_VMA);
				range_end = lkl_kernel_fault_range(vma, address, flags LKL_MEM_PASS(pf));
				before = lkl_cpu_acct_tsc();
				{
					const unsigned int fclass = lkl_kernel_fault_class(vma);

					if (fclass == 0 && (address & PMD_MASK) >= vma->vm_start && (address & PMD_MASK) + PMD_SIZE <= vma->vm_end)
						atomic_long_inc(&lkl_kernel_anon_w_2m);
					WRITE_ONCE(current->thread.fault_vma, vma);
					error = lkl_kernel_project_page(mm, address, flags, range_end LKL_MEM_PASS(pf));
					WRITE_ONCE(current->thread.fault_vma, NULL);
					LKL_FAULT_ADD(class_calls[fclass], 1);
					LKL_FAULT_ADD(class_cycles[fclass], lkl_cpu_acct_tsc() - before);
				}
				vma_end_read(vma);
				goto projected;
			}
			if (!(fault & VM_FAULT_RETRY))
				vma_end_read(vma);	/* an error: only RETRY has already released the VMA lock */
			if (fault & VM_FAULT_RETRY) {
				LKL_FSP_COUNT(LKL_FSPLIT_VMA + 1);
				LKL_FAULT_ADD(retries, 1);
				if (fault & VM_FAULT_MAJOR)
					flags |= FAULT_FLAG_TRIED;
			} else {
				LKL_FSP_COUNT(LKL_FSPLIT_VMA + 2);
			}
			if (fatal_signal_pending(current)) {
				result = LKL_EXT_USER_RESUME;
				goto out;
			}
		}
	}
#endif
retry:
#ifdef CONFIG_LKL_SMP
	code = SEGV_MAPERR;
#endif
#if defined(LKL_PF) && LKL_PF
	pf_leg = LKL_MEM_STAMP();
#endif
	before = LKL_FS_STAMP();
	mmap_read_lock(mm);
	LKL_FSP_NOTE(LKL_FSPLIT_MMAP, LKL_FS_STAMP() - before);
	LKL_MEM_LEG(LKL_PF_FAULT_MMAP, pf_leg);
	vma = find_vma(mm, address);
	if (!vma)
		goto bad_area;
	if (vma->vm_start > address) {
		if (!(vma->vm_flags & VM_GROWSDOWN))
			goto bad_area;
#if defined(LKL_PF) && LKL_PF
		pf_leg = LKL_MEM_STAMP();
#endif
		vma = expand_stack(mm, address);
		LKL_MEM_LEG(LKL_PF_FAULT_MMAP, pf_leg);
		if (!vma)
			goto bad_area_unlocked;
	}
#if defined(LKL_PF) && LKL_PF
	if (pf)
		pf->vma_class = lkl_kernel_fault_class(vma) + 1;
#endif
	code = SEGV_ACCERR;
	if (((flags & FAULT_FLAG_WRITE) && !(vma->vm_flags & VM_WRITE)) ||
	    ((flags & FAULT_FLAG_INSTRUCTION) && !(vma->vm_flags & VM_EXEC)) ||
	    (!(flags & (FAULT_FLAG_WRITE | FAULT_FLAG_INSTRUCTION)) &&
	     !(vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC))))
		goto bad_area;
	if (vma->vm_file)
		LKL_FAULT_ADD(file_calls, 1);
#if defined(LKL_MM_DIAG) && LKL_MM_DIAG
	{
		struct lkl_ext_user_projection existing;
		struct page *pinned;
		u32 required = (flags & FAULT_FLAG_WRITE) ? LKL_EXT_USER_PROT_WRITE :
			(flags & FAULT_FLAG_INSTRUCTION) ? LKL_EXT_USER_PROT_EXEC :
			LKL_EXT_USER_PROT_READ;

		if (!lkl_kernel_lookup(mm, address, !!(flags & FAULT_FLAG_WRITE),
				       &existing, &pinned, NULL)) {
			if (existing.prot & required)
				LKL_DIAG_ADD(projection_only_faults, 1);
			if (pinned)
				put_page(pinned);
		}
	}
#endif
	before = lkl_cpu_acct_tsc();
	fault = handle_mm_fault(vma, address & PAGE_MASK, flags, NULL);
	{
		u64 end = lkl_cpu_acct_tsc();

		LKL_MEM_TSC(LKL_PF_FAULT_MM, before, end);
#if defined(LKL_PF) && LKL_PF
		if (pf)
			pf->vm_fault |= (__force unsigned int)fault;
#endif
		before = end - before;
	}
	LKL_FAULT_ADD(mm_fault_cycles, before);
	LKL_FSP_NOTE((fault & VM_FAULT_MAJOR) ? LKL_FSPLIT_MAJOR : (fault & VM_FAULT_RETRY) ? LKL_FSPLIT_RETRY : LKL_FSPLIT_MINOR, before);
	if (fault & VM_FAULT_MAJOR) {
		LKL_FAULT_ADD(major_calls, 1);
		LKL_FAULT_ADD(major_cycles, before);
	}
	if (fault & VM_FAULT_COMPLETED)
		goto project_unlocked;
	if (fault & VM_FAULT_RETRY) {
		LKL_FAULT_ADD(retries, 1);
		if (fatal_signal_pending(current)) {
			result = LKL_EXT_USER_RESUME;
			goto out;
		}
		flags |= FAULT_FLAG_TRIED;
		goto retry;
	}
	if (fault & VM_FAULT_ERROR) {
		const unsigned long vma_flags = vma->vm_flags;

		mmap_read_unlock(mm);
		if (fault & VM_FAULT_OOM) {
			if (lkl_fault_reclaim_or_oom())
				result = LKL_EXT_USER_RESUME;
			else
				result = lkl_kernel_fault_signal(handle, SIGBUS,
					BUS_ADRERR, address, error_code);
		} else if (fault & (VM_FAULT_SIGBUS | VM_FAULT_HWPOISON |
				    VM_FAULT_HWPOISON_LARGE)) {
			lkl_kernel_note_sigbus(address, 0x10000 | (fault & 0xffff));
			lkl_ext_user_record_sigbus(0x10000 | (fault & 0xffff), address, 0, vma_flags, 0);
			result = lkl_kernel_fault_signal(handle, SIGBUS, BUS_ADRERR,
				address, error_code);
		} else {
			result = lkl_kernel_fault_signal(handle, SIGSEGV, code,
				address, error_code);
		}
		goto out;
	}
	range_end = lkl_kernel_fault_range(vma, address, flags LKL_MEM_PASS(pf));
	before = lkl_cpu_acct_tsc();
	{
		const unsigned int fclass = lkl_kernel_fault_class(vma);

		if (fclass == 0 && (address & PMD_MASK) >= vma->vm_start && (address & PMD_MASK) + PMD_SIZE <= vma->vm_end)
			atomic_long_inc(&lkl_kernel_anon_w_2m);
#ifdef CONFIG_LKL_SMP
		error = lkl_kernel_project_page(mm, address, flags, range_end LKL_MEM_PASS(pf));
#else
		error = lkl_kernel_project_page(mm, address, flags & FAULT_FLAG_WRITE,
						range_end LKL_MEM_PASS(pf));
#endif
		LKL_FAULT_ADD(class_calls[fclass], 1);
		LKL_FAULT_ADD(class_cycles[fclass], lkl_cpu_acct_tsc() - before);
	}
	mmap_read_unlock(mm);
	goto projected;
project_unlocked:
#if defined(LKL_PF) && LKL_PF
	pf_leg = LKL_MEM_STAMP();
#endif
	before = LKL_FS_STAMP();
	mmap_read_lock(mm);
	LKL_FSP_NOTE(LKL_FSPLIT_MMAP, LKL_FS_STAMP() - before);
	LKL_MEM_LEG(LKL_PF_FAULT_MMAP, pf_leg);
	vma = vma_lookup(mm, address);
	range_end = vma ? lkl_kernel_fault_range(vma, address, flags LKL_MEM_PASS(pf)) : 0;
	before = lkl_cpu_acct_tsc();
	{
		const unsigned int fclass = vma ? lkl_kernel_fault_class(vma) : 5;

		if (vma && fclass == 0 && (address & PMD_MASK) >= vma->vm_start && (address & PMD_MASK) + PMD_SIZE <= vma->vm_end)
			atomic_long_inc(&lkl_kernel_anon_w_2m);
#ifdef CONFIG_LKL_SMP
		error = lkl_kernel_project_page(mm, address, flags, range_end LKL_MEM_PASS(pf));
#else
		error = lkl_kernel_project_page(mm, address, flags & FAULT_FLAG_WRITE,
						range_end LKL_MEM_PASS(pf));
#endif
		LKL_FAULT_ADD(class_calls[fclass], 1);
		LKL_FAULT_ADD(class_cycles[fclass], lkl_cpu_acct_tsc() - before);
	}
	mmap_read_unlock(mm);
projected:
	LKL_FAULT_ADD(project_calls, 1);
	LKL_FAULT_ADD(project_cycles, lkl_cpu_acct_tsc() - before);
	LKL_MEM_TSC(LKL_PF_FAULT_PROJECT, before, lkl_cpu_acct_tsc());
#ifdef CONFIG_LKL_SMP
	if (error == -EFAULT) {
		/* A zap or permission change can race handle_mm_fault even while
		 * mmap_lock is read-held. START and END may both have finished.
		 * No MM lock is held here: retry the VMA check and fault, not
		 * the projection lookup, and let a real fault report errors. */
		lkl_cpu_dead_check();
		cond_resched();
		if (fatal_signal_pending(current)) {
			result = LKL_EXT_USER_RESUME;
			goto out;
		}
		flags &= ~FAULT_FLAG_TRIED;
		goto retry;
	}
	if (error == -EBUSY) {
#if defined(LKL_MM_DIAG) && LKL_MM_DIAG
		LKL_DIAG_ADD(busy_waits, 1);
#endif
#if defined(LKL_PF) && LKL_PF
		pf_leg = LKL_MEM_STAMP();
#endif
		error = lkl_kernel_wait_invalidation(mm->context.ext_user, address);
		LKL_MEM_LEG(LKL_PF_FAULT_INVALIDATE, pf_leg);
		if (!error)
			goto retry;
		/* A fatal signal interrupted the wait; let the common tail deliver it. */
		result = LKL_EXT_USER_RESUME;
		goto out;
	}
#endif
	if (error == -EAGAIN) {
#if defined(LKL_PF) && LKL_PF
		if (pf)
			pf->map_shortage = 1;
#endif
		/* host short of memory: retry by re-faulting, the core naps outside the lease first; bounded */
		if (++current->thread.map_shortage_retries <= LKL_MAP_SHORTAGE_RETRIES) {
			atomic_long_inc(&lkl_kernel_map_shortage);
			result = LKL_EXT_USER_RESUME;
			goto out;
		}
		/* The projector has already reclaimed disposable native mappings.
		 * If the real pool is still short, select a guest OOM victim. */
		if (lkl_fault_reclaim_or_oom()) {
			current->thread.map_shortage_retries = 0;
			result = LKL_EXT_USER_RESUME;
		} else {
			result = lkl_kernel_fault_signal(handle, SIGBUS,
				BUS_ADRERR, address, error_code);
		}
		goto out;
	}
	if (!error)
		current->thread.map_shortage_retries = 0;
	if (error == -ERANGE || error == -EOPNOTSUPP ||
	    error == -ENOMEM || error == -EIO) {	/* no native backing could be installed (or the core refused the MAP): SIGBUS, like a vanished file page */
		lkl_kernel_note_sigbus(address, error);
		lkl_ext_user_record_sigbus(error, address, 0, 0, 0);
		result = lkl_kernel_fault_signal(handle, SIGBUS, BUS_ADRERR,
			address, error_code);
	}
#ifndef CONFIG_LKL_SMP
	else if (error == -EFAULT)
		result = lkl_kernel_fault_signal(handle, SIGSEGV, code,
			address, error_code);
#endif
	else
		result = error;
	goto out;
bad_area:
	mmap_read_unlock(mm);
bad_area_unlocked:
	result = lkl_kernel_fault_signal(handle, SIGSEGV, code, address, error_code);
out:
	before = lkl_cpu_acct_tsc() - lease;
	LKL_FAULT_ADD(lease_cycles, before);
	LKL_FSP_NOTE(LKL_FSPLIT_FAULT, before);
#ifdef CONFIG_LKL_SMP
	lkl_kernel_fault_max(before);
	if ((READ_ONCE(lkl_kernel_faultaround_mode) & 4) && result == LKL_EXT_USER_RESUME) {
#else
	lkl_kernel_fault_profile.max_lease_cycles = max(
		lkl_kernel_fault_profile.max_lease_cycles, before);
	if ((lkl_kernel_faultaround_mode & 4) && result == LKL_EXT_USER_RESUME) {
#endif
		/* Single hold: the return-to-user work runs in the hold that served the fault (one lease acquisition and one bind per fault, not two). */
#if defined(LKL_PF) && LKL_PF
		pf_leg = LKL_MEM_STAMP();
#endif
		before = LKL_FS_STAMP();
		result = lkl_ext_user_resume_in_hold(handle, regs);
		LKL_MEM_LEG(LKL_PF_FAULT_TAIL, pf_leg);
		LKL_FS_ADD(tail_cycles, before);
		before = LKL_FS_STAMP();
		if (cpu_held)
			lkl_ext_user_end_cpu_held(handle);
		else
			lkl_ext_user_end_acct(handle);
		LKL_FS_ADD(release_cycles, before);
		LKL_FS_ADD(total_cycles, start);
		return result;
	}
	before = LKL_FS_STAMP();
	if (cpu_held)
		lkl_ext_user_end_cpu_held(handle);
	else
		lkl_ext_user_end_acct(handle);
	LKL_FS_ADD(release_cycles, before);
	if (result == LKL_EXT_USER_RESUME) {
		long resumed;

#if defined(LKL_PF) && LKL_PF
		pf_leg = LKL_MEM_STAMP();
#endif
		before = LKL_FS_STAMP();
		resumed = cpu_held ? lkl_ext_user_resume_chained_cpu_held(handle, regs) :
			lkl_ext_user_resume_chained(handle, regs);
		LKL_MEM_LEG(LKL_PF_FAULT_TAIL, pf_leg);
		LKL_FS_ADD(tail_cycles, before);
		LKL_FS_ADD(total_cycles, start);
		return resumed;
	}
	LKL_FS_ADD(total_cycles, start);
	return result;
}

long lkl_ext_user_page_fault(struct lkl_external_task *handle, u64 address,
	u32 error_code, struct lkl_ext_user_regs *regs)
{
	return lkl_kernel_page_fault(handle, address, error_code, regs, false LKL_MEM_PASS(NULL));
}

long lkl_ext_user_page_fault_cpu_held(struct lkl_external_task *handle,
	u64 address, u32 error_code, struct lkl_ext_user_regs *regs)
{
	return lkl_kernel_page_fault(handle, address, error_code, regs, true LKL_MEM_PASS(NULL));
}

#if defined(LKL_PF) && LKL_PF
long lkl_ext_user_page_fault_pf(struct lkl_external_task *handle, u64 address,
			      u32 error_code, struct lkl_ext_user_regs *regs,
			      struct lkl_pf_fault *pf);

long lkl_ext_user_page_fault_pf(struct lkl_external_task *handle, u64 address,
			      u32 error_code, struct lkl_ext_user_regs *regs,
			      struct lkl_pf_fault *pf)
{
	return lkl_kernel_page_fault(handle, address, error_code, regs, false, pf);
}
#endif

#undef LKL_MEM_PARAM
#undef LKL_MEM_PASS
#undef LKL_MEM_STAMP
#undef LKL_MEM_LEG
#undef LKL_MEM_TSC
#undef LKL_MEM_PROJECT_LOCK

int lkl_ext_user_page_backing(struct lkl_external_task *handle, u64 address,
	u64 *physical_offset)
{
	struct lkl_ext_user_projection op;
	struct page *page;
	int error;

	if (!physical_offset || address >= LKL_EXT_USER_TASK_SIZE)
		return -EINVAL;
	error = lkl_ext_user_begin(handle);
	if (error)
		return error;
	if (!lkl_ext_user_mm_managed(current->mm)) {
		lkl_ext_user_end(handle);
		return -ENODEV;
	}
	mmap_read_lock(current->mm);
	error = lkl_kernel_lookup(current->mm, address, false, &op, &page, NULL);
	if (!error) {
		*physical_offset = op.physical_offset;
		if (page)
			put_page(page);
	}
	mmap_read_unlock(current->mm);
	lkl_ext_user_end(handle);
	return error;
}

int lkl_ext_user_page_state(struct lkl_external_task *handle, u64 address,
	struct lkl_ext_user_page_state *state)
{
	struct lkl_ext_user_projection op;
	struct vm_area_struct *vma;
	struct page *page;
	pte_t pte = __pte(0);
	int error;
	char *path;

	if (!state || address >= LKL_EXT_USER_TASK_SIZE)
		return -EINVAL;
	error = lkl_ext_user_begin(handle);
	if (error)
		return error;
	memset(state, 0, sizeof(*state));
	if (!lkl_ext_user_mm_managed(current->mm)) {
		lkl_ext_user_end(handle);
		return -ENODEV;
	}
	mmap_read_lock(current->mm);
	vma = vma_lookup(current->mm, address);
	if (!vma) {
		error = -EFAULT;
		goto out;
	}
	state->vma_start = vma->vm_start;
	state->vma_end = vma->vm_end;
	state->vma_flags = vma->vm_flags;
	state->vma_prot = ((vma->vm_flags & VM_READ) ? LKL_EXT_USER_PROT_READ : 0) |
		((vma->vm_flags & VM_WRITE) ? LKL_EXT_USER_PROT_WRITE : 0) |
		((vma->vm_flags & VM_EXEC) ? LKL_EXT_USER_PROT_EXEC : 0);
	error = lkl_kernel_lookup(current->mm, address, true, &op, &page, &pte);
	state->pte_present = pte_present(pte);
	state->pte_prot = lkl_kernel_pte_prot(pte);
	if (!error) {
		state->physical_offset = op.physical_offset;
		state->pte_source = page && PageAnon(page) ? LKL_EXT_USER_PAGE_SOURCE_ANON :
			LKL_EXT_USER_PAGE_SOURCE_CACHE;
		if (page)
			put_page(page);
	}
	/* A missing PTE is a valid diagnostic result, never a ghost mapping. */
	if (error == -EFAULT)
		error = 0;
	if (vma->vm_file) {
		struct inode *inode = file_inode(vma->vm_file);

		state->file_present = 1;
		state->file_inode = inode->i_ino;
		state->file_device = inode->i_sb->s_dev;
		state->file_size = i_size_read(inode);
		state->file_offset = ((u64)vma->vm_pgoff << PAGE_SHIFT) +
			(address - vma->vm_start);
		path = d_path(&vma->vm_file->f_path, state->file_path,
			      sizeof(state->file_path));
		if (!IS_ERR(path))
			memmove(state->file_path, path, strlen(path) + 1);
	}
out:
	mmap_read_unlock(current->mm);
	lkl_ext_user_end(handle);
	return error;
}

int lkl_ext_user_vma_snapshot(struct lkl_external_task *handle,
	struct lkl_ext_user_vma_state *records, u32 capacity, u32 *count)
{
	struct vm_area_struct *vma;
	u32 used = 0;
	int error;

	if (!count || (!records && capacity))
		return -EINVAL;
	error = lkl_ext_user_begin(handle);
	if (error)
		return error;
	if (!current->mm) {
		lkl_ext_user_end(handle);
		return -ENODEV;
	}
	mmap_read_lock(current->mm);
	{
		VMA_ITERATOR(vmi, current->mm, 0);

		for_each_vma(vmi, vma) {
			struct lkl_ext_user_vma_state *record;
			char *path;

			if (used++ >= capacity)
				continue;
			record = &records[used - 1];
			memset(record, 0, sizeof(*record));
			record->start = vma->vm_start;
			record->end = vma->vm_end;
			record->file_offset = (u64)vma->vm_pgoff << PAGE_SHIFT;
			record->prot = ((vma->vm_flags & VM_READ) ? LKL_EXT_USER_PROT_READ : 0) |
				((vma->vm_flags & VM_WRITE) ? LKL_EXT_USER_PROT_WRITE : 0) |
				((vma->vm_flags & VM_EXEC) ? LKL_EXT_USER_PROT_EXEC : 0);
			record->shared = !!(vma->vm_flags & VM_SHARED);
			if (!vma->vm_file)
				continue;
			path = d_path(&vma->vm_file->f_path, record->path,
				      sizeof(record->path));
			if (!IS_ERR(path))
				memmove(record->path, path, strlen(path) + 1);
		}
	}
	mmap_read_unlock(current->mm);
	*count = used;
	lkl_ext_user_end(handle);
	return used > capacity ? -ENOSPC : 0;
}

/* Where a fault's time goes, split into fast / slow (>= LKL_FSPLIT_SLOW_CYCLES, 2^16 TSC cycles ~ 41 us at 1.6 GHz: a CPU-bound minor fault is far below, a sleeping one far above): see ext_user.h
 * LKL_FSPLIT_*.  Counted only with -DLKL_FAULT_SPLIT=1.  Returns the number of counters (LKL_FSPLIT_N) and copies min(n, LKL_FSPLIT_N) of them. */
int lkl_ext_user_fault_split_snapshot(u64 *out, unsigned int n)
{
	unsigned int i;

	if (!out)
		return -EINVAL;
	for (i = 0; i < n && i < LKL_FSPLIT_N; i++) {
#ifdef CONFIG_LKL_SMP
		u64 sum = 0;
		unsigned int cpu;

		for (cpu = 0; cpu <= NR_CPUS; cpu++)
			sum += READ_ONCE(lkl_fault_cpu[cpu].fsplit[i]);
		out[i] = sum;
#else
		out[i] = lkl_mm_profile_read(&lkl_kernel_fsplit[i]);
#endif
	}
	return LKL_FSPLIT_N;
}

int lkl_ext_user_fault_profile_snapshot(struct lkl_ext_user_fault_profile *out)
{
#ifdef CONFIG_LKL_SMP
	unsigned int i;
#endif

	if (!out)
		return -EINVAL;
#ifdef CONFIG_LKL_SMP
	out->calls = LKL_FAULT_READ(calls);
	out->wait_cycles = LKL_FAULT_READ(wait_cycles);
	out->lease_cycles = LKL_FAULT_READ(lease_cycles);
	out->mm_fault_cycles = LKL_FAULT_READ(mm_fault_cycles);
	out->major_calls = LKL_FAULT_READ(major_calls);
	out->major_cycles = LKL_FAULT_READ(major_cycles);
	out->file_calls = LKL_FAULT_READ(file_calls);
	out->write_calls = LKL_FAULT_READ(write_calls);
	out->retries = LKL_FAULT_READ(retries);
	out->project_calls = LKL_FAULT_READ(project_calls);
	out->project_cycles = LKL_FAULT_READ(project_cycles);
	out->max_lease_cycles = 0;
	for (i = 0; i <= NR_CPUS; i++)
		out->max_lease_cycles = max(out->max_lease_cycles,
			READ_ONCE(lkl_fault_cpu[i].profile.max_lease_cycles));
	for (i = 0; i < ARRAY_SIZE(out->class_calls); i++) {
		out->class_calls[i] = LKL_FAULT_READ(class_calls[i]);
		out->class_blocks[i] = LKL_FAULT_READ(class_blocks[i]);
		out->class_cycles[i] = LKL_FAULT_READ(class_cycles[i]);
	}
	out->queue_cycles = LKL_FAULT_READ(queue_cycles);
	out->bind_cycles = LKL_FAULT_READ(bind_cycles);
	out->release_cycles = LKL_FAULT_READ(release_cycles);
	out->contended_calls = LKL_FAULT_READ(contended_calls);
	out->handoff_calls = LKL_FAULT_READ(handoff_calls);
	out->handoff_cycles = LKL_FAULT_READ(handoff_cycles);
	out->tail_cycles = LKL_FAULT_READ(tail_cycles);
	out->total_cycles = LKL_FAULT_READ(total_cycles);
	for (i = 0; i < ARRAY_SIZE(out->queue_hist); i++)
		out->queue_hist[i] = LKL_FAULT_READ(queue_hist[i]);
#else
	*out = lkl_kernel_fault_profile;
#endif
	return 0;
}

int lkl_ext_user_native_ready_snapshot(
	struct lkl_ext_user_native_ready_profile *out)
{
	if (!out)
		return -EINVAL;
#ifdef CONFIG_LKL_SMP
	out->hits = lkl_mm_profile_read(&lkl_kernel_native_ready_profile.hits);
	out->misses = lkl_mm_profile_read(&lkl_kernel_native_ready_profile.misses);
#else
	*out = lkl_kernel_native_ready_profile;
#endif
	return 0;
}
