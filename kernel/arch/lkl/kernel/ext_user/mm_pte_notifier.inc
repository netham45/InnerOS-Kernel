/*
 * PMD transition                 Native action before old PFN reuse
 * none -> leaf                   none (fault projects on demand)
 * leaf -> none/table             UNMAP 2 MiB (zap, split, COW, reclaim)
 * leaf -> different PFN          UNMAP 2 MiB (COW, mremap replacement)
 * leaf -> same PFN, less access  PROTECT 2 MiB (fork WP, mprotect, uffd)
 * leaf -> invalid                UNMAP 2 MiB (split/collapse transition)
 * leaf -> more access            none (next fault installs new access)
 * table -> leaf                  existing PTE revokes / notifier START
 *
 * The producer holds the PMD PTL, not projection_lock. It enqueues without
 * allocation or host calls, serialized by pending_lock on SMP and by the
 * CPU lease on UP. Notifier END or gather flushes under projection_lock
 * before old frames become reusable. START synchronously revokes for rmap,
 * collapse and external invalidations. For a batch of rmap removals
 * (LKL_EXT_USER_BATCHED_INVALIDATION) START and END do nothing: the batch
 * drains the queue before its first frame is written out, copied or freed.
 * Partial unmap/protect, MADV_DONTNEED/FREE and swap/reclaim pass through
 * these hooks or notifier START; fork WP changes the parent here while the
 * child's mm has no native mapping yet. Exit releases every projector.
 * THP migration is disabled. No native leaf is tracked locally: any partial
 * native revocation drops the entire leaf and faults rebuild current state.
 */

/*
 * uaccess_generation stamps cached user-access translations (uaccess.c): a cached positive result (pfn P, write or not, of this mm) is stale once a PRESENT
 * entry of the mm changes or goes.  An entry that was not present before cannot have a cached translation, and a later user of the new entry revalidates the PTE
 * under the PTL anyway (lkl_ext_user_revalidate), so a fresh install does not bump the counter: the first-touch fault of N threads no longer writes one shared line.
 * "Present" is pte_present() (it includes PROT_NONE), a superset of "has a projection prot".  The bump stays inside the PTL hold of the caller, before the PTE store.
 */
bool lkl_ext_user_pte_update(struct mm_struct *mm, unsigned long address,
	pte_t *old, pte_t first, unsigned int count)
{
	unsigned int i;
	pte_t next = first;
	bool had_present = false;

	if (!lkl_ext_user_mm_managed(mm))
		return false;
	for (i = 0; i < count; i++) {
		pte_t previous = ptep_get(old + i);
		u32 before = lkl_kernel_pte_prot(previous);
		u32 after = lkl_kernel_pte_prot(next);
		struct lkl_ext_user_projection op = {
			.kind = LKL_EXT_USER_PROJECT_UNMAP,
			.address = (address & PAGE_MASK) + i * PAGE_SIZE,
			.length = PAGE_SIZE,
		};

		had_present |= pte_present(previous);
		if (before && (!after || pte_pfn(previous) != pte_pfn(next)))
			lkl_kernel_queue(mm, op);
		else if (before & ~after) {
			op.kind = LKL_EXT_USER_PROJECT_PROTECT;
			op.prot = before & after;
			lkl_kernel_queue(mm, op);
		}
		/* Upgrades stay lazy; they never broaden another projector. */
		next = __pte(pte_val(next) + (1UL << PFN_PTE_SHIFT));
	}
	if (had_present)
		atomic64_inc(&mm->context.ext_user->uaccess_generation);
	return true;
}

bool lkl_ext_user_pte_clear(struct mm_struct *mm, unsigned long address,
	pte_t old)
{
	if (!lkl_ext_user_mm_managed(mm))
		return false;
	if (pte_present(old)) {
		atomic64_inc(&mm->context.ext_user->uaccess_generation);
		lkl_kernel_queue(mm, (struct lkl_ext_user_projection) {
			.kind = LKL_EXT_USER_PROJECT_UNMAP,
			.address = address & PAGE_MASK,
			.length = PAGE_SIZE,
		});
	}
	return true;
}

/*
 * Accessed bit (memory-design 3.6.1).  The program's loads and stores mark the NATIVE entry; Linux's software bit only records faults and system-call copies.  Linux's
 * "test and clear young" (asm/pgtable-mmu-3level.h) therefore asks every projector of the mm to read and clear the native bit of the range too, and reports software OR
 * native.  The core walks its tables without a lock that can sleep (the caller holds a PTE spinlock); nothing is queued, unmapped or flushed, and the uaccess generation
 * is untouched: the translation did not change.  Each projector is pinned like a fault's (SMP: under RCU; detach waits for the pin), and EVERY projector is visited
 * and cleared: processes sharing an mm have separate native tables.
 */
bool lkl_ext_user_native_young(struct mm_struct *mm, unsigned long address,
	unsigned long length)
{
	struct lkl_ext_mm *context;
	struct lkl_kernel_projector *projector;
	bool young = false;

	if (!lkl_ext_user_mm_managed(mm) || !lkl_kernel_projection_ops ||
	    address >= LKL_EXT_USER_TASK_SIZE)
		return false;
	context = mm->context.ext_user;
	address &= PAGE_MASK;
	length = PAGE_ALIGN(min_t(unsigned long, address + length,
				  LKL_EXT_USER_TASK_SIZE)) - address;
#ifdef CONFIG_LKL_SMP
	rcu_read_lock();
	list_for_each_entry_rcu(projector, &context->projectors, link) {
		atomic_inc(&projector->busy);
		if (!READ_ONCE(projector->detached) &&
		    lkl_kernel_projection_ops->young(projector->opaque, context->id,
						     address, length) > 0)
			young = true;
		lkl_kernel_projector_unpin(projector);
	}
	rcu_read_unlock();
#else
	/* UP: the CPU lease is held and the core call never yields it, so no attach or detach can run while the list is walked. */
	list_for_each_entry(projector, &context->projectors, link)
		if (lkl_kernel_projection_ops->young(projector->opaque, context->id,
						     address, length) > 0)
			young = true;
#endif
	return young;
}

/*
 * A present file page leaving the page table (zap of a private file mapping, reclaim): the native entry may still be there (its UNMAP is queued, not yet drained), and
 * its accessed bit is the only record that the program used the page.  Fold it into the returned entry so zap_present_folio_ptes() marks the folio accessed like x86
 * Linux would.  Anonymous pages are skipped: nothing reads their bit there.  A mapping already revoked (strict START, exit) has no native entry left: nothing to add.
 */
pte_t lkl_ext_user_ptep_get_and_clear(struct mm_struct *mm, unsigned long address,
	pte_t *ptep)
{
	pte_t pte = ptep_get(ptep);

	if (pte_get_bits(pte, _PAGE_PRESENT) && !pte_young(pte) &&
	    lkl_ext_user_mm_managed(mm) && pfn_valid(pte_pfn(pte)) &&
	    !folio_test_anon(page_folio(pte_page(pte))) &&
	    lkl_ext_user_native_young(mm, address, PAGE_SIZE))
		pte = pte_mkyoung(pte);
	pte_clear(mm, address, ptep);
	page_table_check_pte_clear(mm, pte);
	return pte;
}

#ifdef CONFIG_LKL_EXT_USER_THP
static u32 lkl_kernel_pmd_prot(pmd_t pmd)
{
	u32 prot = 0;

	/* Invalid PMDs are still pmd_present() for Linux split accounting. */
	if (!(pmd_val(pmd) & _PAGE_PRESENT) || !pmd_leaf(pmd) ||
	    (pmd_val(pmd) & _PAGE_PROTNONE))
		return 0;
	if (pmd_read(pmd))
		prot |= LKL_EXT_USER_PROT_READ;
	if (pmd_exec(pmd))
		prot |= LKL_EXT_USER_PROT_EXEC;
	if (pmd_write(pmd) && pmd_dirty(pmd))
		prot |= LKL_EXT_USER_PROT_WRITE;
	return prot;
}

bool lkl_ext_user_pmd_update(struct mm_struct *mm, unsigned long address,
	pmd_t old, pmd_t new)
{
	struct lkl_ext_user_projection op = {
		.kind = LKL_EXT_USER_PROJECT_UNMAP,
		.address = address & PMD_MASK,
		.length = PMD_SIZE,
	};
	u32 before, after;

	if (!lkl_ext_user_mm_managed(mm))
		return false;
	if (!pmd_leaf(old))
		return true;
	before = lkl_kernel_pmd_prot(old);
	after = lkl_kernel_pmd_prot(new);
	if (pmd_val(old) & _PAGE_PRESENT)	/* a present leaf changes or goes: stamp (a fresh leaf over a non-present PMD needs none, see pte_update) */
		atomic64_inc(&mm->context.ext_user->uaccess_generation);
	if (!before)
		return true;
	if (!after || !pmd_leaf(new) || pmd_pfn(old) != pmd_pfn(new))
		lkl_kernel_queue(mm, op);
	else if (before & ~after) {
		op.kind = LKL_EXT_USER_PROJECT_PROTECT;
		op.prot = before & after;
		lkl_kernel_queue(mm, op);
	}
	return true;
}

bool lkl_ext_user_pmd_clear(struct mm_struct *mm, unsigned long address,
	pmd_t old)
{
	return lkl_ext_user_pmd_update(mm, address, old, __pmd(0));
}

/* A PMD leaf: the native side holds either one 2 MiB leaf or up to 512 4 KiB entries for it; both are read and cleared over the whole 2 MiB. */
int lkl_ext_user_pmdp_test_and_clear_young(struct vm_area_struct *vma,
	unsigned long address, pmd_t *pmdp)
{
	pmd_t pmd = READ_ONCE(*pmdp);
	int young = pmd_young(pmd);

	if (young)
		WRITE_ONCE(*pmdp, pmd_mkold(pmd));	/* no hook: the translation did not change */
	if ((pmd_val(pmd) & _PAGE_PRESENT) && pmd_leaf(pmd) &&
	    lkl_ext_user_native_young(vma->vm_mm, address & PMD_MASK, PMD_SIZE))
		young = 1;
	return young;
}
#endif

void lkl_ext_user_tlb_flush(struct mm_struct *mm, unsigned long start,
	unsigned long end)
{
#ifdef CONFIG_LKL_EXT_USER_THP
	/*
	 * A PMD-range flush can accompany a raw pmd_clear() (collapse or
	 * moving a page table), which has no mm/address argument. Queue an
	 * overlapping UNMAP even if no PMD hook ran. Sony drops the entire
	 * native leaf on partial overlap; ordinary PTE mappings can refault.
	 */
	if (lkl_ext_user_mm_managed(mm) && end > start &&
	    start < LKL_EXT_USER_TASK_SIZE) {
		unsigned long limit = min(end, (unsigned long)LKL_EXT_USER_TASK_SIZE);

		if (limit > start) {
			atomic64_inc(&mm->context.ext_user->uaccess_generation);
			lkl_kernel_queue(mm, (struct lkl_ext_user_projection) {
				.kind = LKL_EXT_USER_PROJECT_UNMAP,
				.address = start & PAGE_MASK,
				.length = PAGE_ALIGN(limit) - (start & PAGE_MASK),
			});
		}
	}
#else
	/* May hold PTL: the PTE hooks already queued the exact revocations. */
#endif
}

/* Live MMU notifiers (one per mm since mm_init() registers it): allocated by mmu_notifier_get(), freed from the SRCU callback after mmu_notifier_put().
 * Always counted (a plain atomic); shown in the ext-user snapshot so a leak of a registration (mm_init failure teardown) is visible. */
static atomic_t lkl_kernel_notifiers_live = ATOMIC_INIT(0);

static struct mmu_notifier *lkl_kernel_alloc_notifier(struct mm_struct *mm)
{
	struct lkl_kernel_notifier *notifier;

	notifier = kzalloc(sizeof(*notifier), GFP_KERNEL);
	if (notifier)
		atomic_inc(&lkl_kernel_notifiers_live);
	return notifier ? &notifier->notifier : ERR_PTR(-ENOMEM);
}

static void lkl_kernel_free_notifier(struct mmu_notifier *notifier)
{
	atomic_dec(&lkl_kernel_notifiers_live);
	kfree(container_of(notifier, struct lkl_kernel_notifier, notifier));
}

static int lkl_kernel_invalidate_start(struct mmu_notifier *notifier,
	const struct mmu_notifier_range *range)
{
	struct lkl_ext_mm *context = range->mm->context.ext_user;
	struct lkl_ext_user_projection op = {
		.kind = LKL_EXT_USER_PROJECT_UNMAP,
		.address = range->start & PAGE_MASK,
		.mm_id = context->id,
	};

	if (!mmu_notifier_range_blockable(range))
		return -EAGAIN;
	if (range->flags & LKL_EXT_USER_BATCHED_INVALIDATION)
		return 0;
#if defined(LKL_MM_DIAG) && LKL_MM_DIAG
	if (range->flags & LKL_EXT_USER_RELAXED_INVALIDATION)
		LKL_DIAG_ADD(relaxed_starts, 1);
	else
		LKL_DIAG_ADD(strict_starts, 1);
	if (range->flags & LKL_EXT_USER_FORK_INVALIDATION)
		LKL_DIAG_ADD(fork_starts, 1);
#endif
	atomic64_inc(&context->uaccess_generation);
#ifdef CONFIG_LKL_SMP
	if ((range->flags & LKL_EXT_USER_RELAXED_INVALIDATION) && lkl_kernel_drained(context))
		return 0;
#endif
	lkl_projection_lock(context, P_INVALIDATE_START);
#ifdef CONFIG_LKL_SMP
	if (!(range->flags & LKL_EXT_USER_RELAXED_INVALIDATION)) {
		lkl_inval_begin(&context->inval, range->start, range->end);
		if (range->end > range->start)
			lkl_kernel_revoke_stamp(context, range->start, range->end);
	}
#endif
	lkl_kernel_flush_locked(context);
	if (!(range->flags & LKL_EXT_USER_RELAXED_INVALIDATION) &&
	    !context->dying && range->end > range->start &&
	    op.address < LKL_EXT_USER_TASK_SIZE) {
		op.length = PAGE_ALIGN(min_t(unsigned long, range->end,
			LKL_EXT_USER_TASK_SIZE)) - op.address;
		lkl_kernel_revoke(context, &op, 1);
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
		lkl_kernel_audit_range_locked(context, op.address,
					      op.address + op.length);
#endif
		lkl_mm_profile_add(&lkl_kernel_inval_profile.count[3][0], 1);
		if (range->flags & LKL_EXT_USER_RMAP_CLEAR_INVALIDATION)
			((struct mmu_notifier_range *)range)->
				lkl_ext_user_rmap_acked = true;
	}
	lkl_projection_unlock(context);
	return 0;
}

static void lkl_kernel_invalidate_end(struct mmu_notifier *notifier,
	const struct mmu_notifier_range *range)
{
#ifdef CONFIG_LKL_SMP
	struct lkl_ext_mm *context = range->mm->context.ext_user;
	const bool strict = !(range->flags & LKL_EXT_USER_RELAXED_INVALIDATION);
#endif

	if (range->flags & LKL_EXT_USER_BATCHED_INVALIDATION)
		return;
	if (mmu_notifier_range_blockable(range)) {
#ifdef CONFIG_LKL_SMP
		if (!strict && lkl_kernel_drained(context))
			return;
		lkl_projection_lock(context, P_INVALIDATE_END);
#if defined(LKL_MM_DIAG) && LKL_MM_DIAG
		if (range->flags & LKL_EXT_USER_FORK_INVALIDATION) {
			struct lkl_kernel_projector *projector;
			u32 n;

			spin_lock(&context->pending_lock);
			if (context->revoke_all) {
				list_for_each_entry(projector, &context->projectors, link) {
					LKL_DIAG_ADD(fork_unmap_ops, 1);
					LKL_DIAG_ADD(fork_unmap_slots,
						     LKL_EXT_USER_TASK_SIZE / PAGE_SIZE);
				}
			} else {
				for (n = 0; n < context->pending_count; n++) {
					const struct lkl_ext_user_projection *op =
						context->pending + context->pending_offset + n;

					if (op->kind != LKL_EXT_USER_PROJECT_PROTECT ||
					    op->address < range->start ||
					    op->address >= range->end)
						continue;
					list_for_each_entry(projector, &context->projectors, link) {
						LKL_DIAG_ADD(fork_protect_ops, 1);
						LKL_DIAG_ADD(fork_protect_slots,
							     op->length / PAGE_SIZE);
					}
				}
			}
			spin_unlock(&context->pending_lock);
		}
#endif
		lkl_kernel_flush_locked(context);
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
		lkl_kernel_audit_range_locked(context, range->start,
			min_t(unsigned long, range->end, LKL_EXT_USER_TASK_SIZE));
		lkl_kernel_audit_installs_locked(context);
#endif
		if (strict)
			lkl_inval_end(&context->inval, range->start, range->end);
		lkl_projection_unlock(context);
		if (strict && wq_has_sleeper(&context->invalidate_wait))
			wake_up_all(&context->invalidate_wait);
#else
		lkl_ext_user_flush_mm(range->mm, false);
#endif
		lkl_mm_profile_add(&lkl_kernel_inval_profile.count[8][0], 1);
	}
}

static void lkl_kernel_release_locked(struct lkl_ext_mm *context)
{
	struct lkl_kernel_projector *projector, *next;

	list_for_each_entry_safe(projector, next, &context->projectors, link) {
		int error;
#ifdef CONFIG_LKL_SMP
		lkl_kernel_projector_detach(context, projector);
#endif
		error = lkl_kernel_projection_ops->release(projector->opaque,
							   context->id);
		if (unlikely(error))
			panic("LKL synchronous projection release failed: %d", error);
#ifdef CONFIG_LKL_SMP
		kfree_rcu(projector, rcu);
#else
		list_del(&projector->link);
		kfree(projector);
#endif
	}
#ifdef CONFIG_LKL_SMP
	spin_lock(&context->pending_lock);
#endif
	context->pending_count = 0;
	context->revoke_all = false;
#ifdef CONFIG_LKL_SMP
	spin_unlock(&context->pending_lock);
#endif
}

void lkl_ext_user_exit_mmap(struct mm_struct *mm)
{
	struct lkl_ext_mm *context = mm->context.ext_user;
	struct mmu_notifier *notifier;

	if (!context)
		return;
	notifier = context->notifier;
	if (!notifier)
		return;

	lkl_projection_lock(context, P_EXIT);
#ifdef CONFIG_LKL_SMP
	lkl_kernel_draining(context, true);
	spin_lock(&context->pending_lock);
	WRITE_ONCE(context->dying, true);
	spin_unlock(&context->pending_lock);
#else
	context->dying = true;
#endif
	lkl_kernel_release_locked(context);
#ifdef CONFIG_LKL_SMP
	lkl_kernel_draining(context, false);
#endif
	context->notifier = NULL;
	lkl_projection_unlock(context);
#ifdef CONFIG_LKL_SMP
	wake_up_all(&context->invalidate_wait);
#endif
	/* Unhash before the generic release walk; the SRCU callback retains
	 * the subscription and its mm_count reference until readers finish.
	 */
	mmu_notifier_put(notifier);
}

static const struct mmu_notifier_ops lkl_kernel_notifier_ops = {
	.alloc_notifier = lkl_kernel_alloc_notifier,
	.free_notifier = lkl_kernel_free_notifier,
	.invalidate_range_start = lkl_kernel_invalidate_start,
	.invalidate_range_end = lkl_kernel_invalidate_end,
};
