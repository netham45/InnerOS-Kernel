enum lkl_projection_stage {
	P_INSTALL, P_FLUSH, P_INVALIDATE_START, P_INVALIDATE_END,
	P_ATTACH, P_DETACH, P_EXIT, P_AUDIT, P_STAGE_COUNT
};

#ifdef CONFIG_LKL_EXT_USER_STATS
static const char *const lkl_projection_stage_names[] = {
	[P_INSTALL] = "install", [P_FLUSH] = "flush",
	[P_INVALIDATE_START] = "invalidate_start",
	[P_INVALIDATE_END] = "invalidate_end", [P_ATTACH] = "attach",
	[P_DETACH] = "detach", [P_EXIT] = "exit", [P_AUDIT] = "audit",
};

struct lkl_projection_metric {
	u64 n, wait, hold;
};

static struct {
	struct lkl_projection_metric stages[P_STAGE_COUNT];
} ____cacheline_aligned_in_smp projection_metrics[NR_CPUS + 1];

static void lkl_projection_trace_show(struct seq_file *m)
{
	struct lkl_ext_mm *context;
	u64 stamp = 0, id = 0;
	unsigned int stage = 0, i;
	pid_t pid = 0;

	for (i = 0; i < P_STAGE_COUNT; i++) {
		struct lkl_projection_metric sum = {};
		unsigned int slot;

		for (slot = 0; slot <= NR_CPUS; slot++) {
			const struct lkl_projection_metric *s = &projection_metrics[slot].stages[i];

			sum.n += READ_ONCE(s->n);
			sum.wait += READ_ONCE(s->wait);
			sum.hold += READ_ONCE(s->hold);
		}
		seq_printf(m, "pstage_projection_%s n=%llu wait=%llu hold=%llu\n",
			   lkl_projection_stage_names[i], sum.n, sum.wait, sum.hold);
	}
#ifdef CONFIG_LKL_SMP
	spin_lock(&lkl_kernel_mms_lock);
#endif
	list_for_each_entry(context, &lkl_kernel_mms, all_mms) {
		u64 started = smp_load_acquire(&context->projection_started);
		unsigned int sampled_stage;
		pid_t sampled_pid;

		if (!started || (stamp && started >= stamp))
			continue;
		sampled_stage = READ_ONCE(context->projection_stage);
		sampled_pid = READ_ONCE(context->projection_pid);
		smp_rmb();
		if (READ_ONCE(context->projection_started) != started)
			continue;
		stamp = started;
		id = context->id;
		stage = sampled_stage;
		pid = sampled_pid;
	}
#ifdef CONFIG_LKL_SMP
	spin_unlock(&lkl_kernel_mms_lock);
#endif
	if (stamp)
		seq_printf(m, "pstage_projection_active stage=%s pid=%d mm=%llu age_tsc=%llu\n",
			   lkl_projection_stage_names[stage], pid, id,
			   lkl_cpu_acct_tsc() - stamp);
}
#endif

static void lkl_projection_lock(struct lkl_ext_mm *context,
				enum lkl_projection_stage stage)
{
#ifdef CONFIG_LKL_EXT_USER_STATS
	u64 before = lkl_cpu_acct_tsc(), acquired;
#endif

	mutex_lock(&context->projection_lock);
#ifdef CONFIG_LKL_EXT_USER_STATS
	acquired = lkl_cpu_acct_tsc();
	context->projection_wait = acquired - before;
	WRITE_ONCE(context->projection_pid, task_pid_nr(current));
	WRITE_ONCE(context->projection_stage, stage);
	smp_store_release(&context->projection_started, acquired);
#endif
}

static void lkl_projection_unlock(struct lkl_ext_mm *context)
{
#ifdef CONFIG_LKL_EXT_USER_STATS
	unsigned int stage = context->projection_stage, slot;
	struct lkl_projection_metric *s;
	u64 wait = context->projection_wait;
	u64 hold = lkl_cpu_acct_tsc() - context->projection_started;

	WRITE_ONCE(context->projection_started, 0);
#endif
	mutex_unlock(&context->projection_lock);
#ifdef CONFIG_LKL_EXT_USER_STATS
	slot = lkl_mm_stats_slot();
	s = &projection_metrics[slot].stages[stage];
	if (slot == NR_CPUS) {
		lkl_mm_profile_add(&s->n, 1);
		lkl_mm_profile_add(&s->wait, wait);
		lkl_mm_profile_add(&s->hold, hold);
	} else {
		s->n++;
		s->wait += wait;
		s->hold += hold;
	}
#endif
}

/* Census: the caller pins mm; RCU pins the sampled owner task under SMP.
 * The owner and wait-list samples need not describe the same instant. */
int lkl_ext_user_mm_projection_lock_info(struct mm_struct *mm, s32 *owner_pid, u32 *owner_state, u32 *waiters, u64 *id)
{
	struct lkl_ext_mm *context;
	struct task_struct *owner;
	struct list_head *entry;
	u32 n = 0;
#ifdef CONFIG_LKL_SMP
	unsigned long flags;
#endif

	*owner_pid = 0; *owner_state = 0; *waiters = 0; *id = 0;
	if (!mm || mm == &init_mm || !(context = mm->context.ext_user))
		return -ENOENT;
	*id = context->id;
#ifdef CONFIG_LKL_SMP
	rcu_read_lock();
#endif
	owner = (struct task_struct *)(atomic_long_read(&context->projection_lock.owner) & ~7UL);
	if (owner) {
		*owner_pid = task_pid_nr(owner);
		*owner_state = READ_ONCE(owner->__state);
	}
#ifdef CONFIG_LKL_SMP
	rcu_read_unlock();
	/* Diagnostics must not spin behind a stalled mutex slow path. */
	if (!raw_spin_trylock_irqsave(&context->projection_lock.wait_lock, flags))
		return 0;
#endif
	list_for_each(entry, &context->projection_lock.wait_list)
		if (++n >= 4096)
			break;
#ifdef CONFIG_LKL_SMP
	raw_spin_unlock_irqrestore(&context->projection_lock.wait_lock, flags);
#endif
	*waiters = n;
	return 0;
}

bool lkl_ext_user_mm_managed(struct mm_struct *mm)
{
	return mm && mm != &init_mm && mm->context.ext_user;
}

#ifdef CONFIG_LKL_SMP
static bool lkl_kernel_mm_has_projector(struct mm_struct *mm, bool live)
{
	struct lkl_ext_mm *context;
	bool attached;

	if (!lkl_ext_user_mm_managed(mm))
		return false;
	context = mm->context.ext_user;
	/* List membership changes under the projection lock; only the
	 * empty/nonempty observation is needed on this fault-path probe.
	 */
	attached = READ_ONCE(context->projectors.next) != &context->projectors &&
		   (!live || !READ_ONCE(context->dying));
	return attached;
}
#endif

bool lkl_ext_user_mm_native_attached(struct mm_struct *mm)
{
#ifdef CONFIG_LKL_SMP
	return lkl_kernel_mm_has_projector(mm, false);
#else
	return lkl_ext_user_mm_managed(mm) &&
		!list_empty(&mm->context.ext_user->projectors);
#endif
}

bool lkl_ext_user_mm_native_projected(struct mm_struct *mm)
{
#ifdef CONFIG_LKL_SMP
	return lkl_kernel_mm_has_projector(mm, true);
#else
	return lkl_ext_user_mm_native_attached(mm) &&
		!mm->context.ext_user->dying;
#endif
}

bool lkl_ext_user_rmap_lazy_native4k(struct mm_struct *mm)
{
	return lkl_ext_user_mm_managed(mm);
}

bool lkl_ext_user_rmap_reclaim_requires_ack(struct mm_struct *mm)
{
	return lkl_ext_user_mm_native_projected(mm);
}

u64 lkl_ext_user_uaccess_generation(struct mm_struct *mm)
{
	return lkl_ext_user_mm_managed(mm) ?
		atomic64_read(&mm->context.ext_user->uaccess_generation) : 0;
}

u64 lkl_ext_user_mm_identity_cpu_held(struct mm_struct *mm)
{
	return lkl_ext_user_mm_managed(mm) ? mm->context.ext_user->id : 0;
}

#ifdef CONFIG_LKL_SMP
/*
 * The only sleeper on projector->idle is lkl_kernel_projector_detach() (wait_event(!busy)), once per projector.  Waking on every unpin took idle.lock for every fault;
 * the wake is skipped when nobody is queued.  The pairing is the waitqueue_active() one: atomic_dec_and_test() is a fully ordered RMW here (asm/atomic.h: SEQ_CST),
 * so the decrement is globally visible before the queue is read; the waiter's prepare_to_wait_event() adds itself to the queue and then runs set_current_state()
 * (a full barrier) before it re-reads busy.  Either the unpinner sees the waiter queued (and wakes it) or the waiter sees busy == 0 (and does not sleep).
 */
static void lkl_kernel_projector_unpin(struct lkl_kernel_projector *projector)
{
	if (atomic_dec_and_test(&projector->busy) &&
	    waitqueue_active(&projector->idle))
		wake_up_all(&projector->idle);
}

static struct lkl_kernel_projector *
lkl_kernel_projector_pin(struct lkl_ext_mm *context, pid_t tgid)
{
	struct lkl_kernel_projector *projector, *target = NULL;

	rcu_read_lock();
	list_for_each_entry_rcu(projector, &context->projectors, link) {
		if (projector->tgid != tgid)
			continue;
		atomic_inc(&projector->busy);
		if (READ_ONCE(projector->detached))
			lkl_kernel_projector_unpin(projector);
		else
			target = projector;
		break;
	}
	rcu_read_unlock();
	return target;
}

/*
 * projection_lock held, around a drain or the release of a projector: until it ends, a revocation that is no longer queued (a drain took it, or the PTE hook found no
 * projector left to queue it for) may not have reached the native side.  Set before the pending_lock section that makes it so, see lkl_kernel_drained().
 */
static void lkl_kernel_draining(struct lkl_ext_mm *context, bool draining)
{
	if (draining) {
		WRITE_ONCE(context->draining, true);
		smp_wmb();
	} else {
		/* Release: the host calls above are ordered before the clear. */
		smp_store_release(&context->draining, false);
	}
}

/*
 * No lock held: has every revocation this task queued before (or learnt of under a PTL) reached the native side?  False may only mean that somebody is at it; taking
 * projection_lock waits for him.  The order of the reads is the order the drain writes in: who sees the emptied queue sees draining too, until the native side is done.
 */
static bool lkl_kernel_drained(struct lkl_ext_mm *context)
{
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
	return false;	/* every drain point audits */
#else
	if (READ_ONCE(context->pending_count) || READ_ONCE(context->revoke_all))
		return false;
	smp_rmb();
	return !smp_load_acquire(&context->draining);
#endif
}

/* The sequence that every revocation of address's 2 MiB block increments. */
static u64 *lkl_kernel_revoke_seq(struct lkl_ext_mm *context, unsigned long address)
{
	return &context->revoke_seq[(address >> PMD_SHIFT) % LKL_KERNEL_REVOKE_SEQS];
}

/*
 * Release, not SEQ_CST: for a queued revocation the increment is inside the pending_lock section, so a drainer that takes pending_lock afterwards (and then the vmproj
 * lock the checked install compares under) sees it by the lock chain; the PTE change that follows is under the same PTL as the sample, so a sample of the old entry is
 * ordered before this by the PTL.  A reader that loaded the sequence before the increment is rejected by the compare under the vmproj lock, or its MAP lands before the
 * drain's UNMAP and is revoked by it.  For a notifier START the range is visible to a reader that loads (acquire) this value.
 */
static void lkl_kernel_revoke_stamp(struct lkl_ext_mm *context, unsigned long start, unsigned long end)
{
	unsigned long block = start >> PMD_SHIFT, last = (end - 1) >> PMD_SHIFT;

	if (last - block >= LKL_KERNEL_REVOKE_SEQS)
		last = block + LKL_KERNEL_REVOKE_SEQS - 1;
	for (; block <= last; block++)
		__atomic_add_fetch(&context->revoke_seq[block % LKL_KERNEL_REVOKE_SEQS], 1, __ATOMIC_RELEASE);
}

/*
 * Is a revocation of [start, end) queued?  A fault that installs such an address drains first: the queued UNMAP would only take its new mapping away again.  Revocations of
 * other addresses are none of its business; while programs are swapped out there are always some.  Not needed for correctness: revoke_seq is what refuses an old sample.
 */
static bool lkl_kernel_revoke_queued(struct lkl_ext_mm *context, unsigned long start, unsigned long end)
{
	const struct lkl_ext_user_projection *op;
	bool found;
	u32 n;

	if (!READ_ONCE(context->pending_count) && !READ_ONCE(context->revoke_all))
		return false;
	spin_lock(&context->pending_lock);
	n = context->pending_count;
	found = context->revoke_all || n > LKL_KERNEL_PENDING_SCAN;
	for (op = context->pending + context->pending_offset; n && !found; n--, op++)
		found = op->address < end && start < op->address + op->length;
	spin_unlock(&context->pending_lock);
	return found;
}

/* projection_lock held; the detached check excludes new users. */
static void lkl_kernel_projector_detach(struct lkl_ext_mm *context,
					struct lkl_kernel_projector *projector)
{
	spin_lock(&context->pending_lock);
	WRITE_ONCE(projector->detached, true);
	list_del_rcu(&projector->link);
	spin_unlock(&context->pending_lock);
	wait_event(projector->idle, !atomic_read(&projector->busy));
}
#endif
/* A host failure cannot allow Linux to recycle a still-native-visible PFN.
 * panic is the core DEAD boundary, not FreeBSD panic (plan section 5).
 */
static void lkl_kernel_project(struct lkl_kernel_projector *projector,
	const struct lkl_ext_user_projection *ops, u32 count)
{
	u32 offset;

	for (offset = 0; offset < count; offset += LKL_KERNEL_PROJECT_CHUNK) {
		/* bracketed: a slow slice's longest host op (cpu_acct keystat ring) names the projection when it is the one that blocked */
		int error = LKL_CPU_HOSTOP(LKL_CPU_ACCT_PH_OP_PROJECT,
			lkl_kernel_projection_ops->project(projector->opaque,
			ops + offset, min_t(u32, count - offset,
					   LKL_KERNEL_PROJECT_CHUNK)));

		if (unlikely(error))
			panic("LKL synchronous projection failed: %d", error);
	}
}

static void lkl_kernel_revoke(struct lkl_ext_mm *context,
	const struct lkl_ext_user_projection *ops, u32 count)
{
	struct lkl_kernel_projector *projector;

	list_for_each_entry(projector, &context->projectors, link)
		lkl_kernel_project(projector, ops, count);
}
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
static void lkl_kernel_audit_range_locked(struct lkl_ext_mm *context,
					  unsigned long start, unsigned long end);
static void lkl_kernel_audit_installs_locked(struct lkl_ext_mm *context);
#endif

#ifdef CONFIG_LKL_SMP
static int lkl_kernel_op_order(const void *a, const void *b)
{
	const struct lkl_ext_user_projection *x = a, *y = b;

	return x->address < y->address ? -1 : x->address > y->address;
}

/*
 * Joins what several CPUs unmapped side by side: fewer ranges for the core to walk and invalidate.  The order does not matter, UNMAP and PROTECT only ever take access
 * away.  Returns the new count.
 */
static u32 lkl_kernel_join_ops(struct lkl_ext_user_projection *ops, u32 count)
{
	u32 i, last = 0;

	for (i = 1; i < count && ops[i - 1].address <= ops[i].address; i++)
		;
	if (i < count)
		sort(ops, count, sizeof(*ops), lkl_kernel_op_order, NULL);
	for (i = 1; i < count; i++) {
		struct lkl_ext_user_projection *op = &ops[last];

		if (op->kind == ops[i].kind && op->prot == ops[i].prot && ops[i].address <= op->address + op->length)
			op->length = max(op->address + op->length, ops[i].address + ops[i].length) - op->address;
		else if (++last != i)
			ops[last] = ops[i];
	}
	return last + 1;
}
#endif

static void lkl_kernel_flush_locked(struct lkl_ext_mm *context)
{
#ifdef CONFIG_LKL_SMP
	struct lkl_ext_user_projection *pending = NULL;
	u32 count;
	bool revoke_all;

	spin_lock(&context->pending_lock);
	lkl_kernel_draining(context, true);	/* before the count is zeroed, in the same producer-lock section */
	revoke_all = context->revoke_all;
	count = context->pending_count;
	if (!revoke_all && count) {
		pending = context->pending + context->pending_offset;
		context->pending_offset ^= LKL_KERNEL_PENDING_OPS;
	}
	context->pending_count = 0;
	context->revoke_all = false;
	spin_unlock(&context->pending_lock);

	if (revoke_all) {
		struct lkl_ext_user_projection op = {
			.kind = LKL_EXT_USER_PROJECT_UNMAP,
			.address = 0,
			.length = LKL_EXT_USER_TASK_SIZE,
			.mm_id = context->id,
		};

		/* Overflow supersedes every operation in the drained batch. */
		lkl_kernel_revoke(context, &op, 1);
	} else if (pending) {
		/* projection_lock pins this half; producers write the other half. */
		count = lkl_kernel_join_ops(pending, count);
		lkl_kernel_revoke(context, pending, count);
	}
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
	if (revoke_all) {
		lkl_kernel_audit_range_locked(context, 0, LKL_EXT_USER_TASK_SIZE);
	} else if (pending) {
		u32 i;

		for (i = 0; i < count; i++)
			lkl_kernel_audit_range_locked(context, pending[i].address,
						      pending[i].address + pending[i].length);
	}
	lkl_kernel_audit_installs_locked(context);
#endif
	lkl_kernel_draining(context, false);
#else
	if (context->revoke_all) {
		struct lkl_ext_user_projection op = {
			.kind = LKL_EXT_USER_PROJECT_UNMAP,
			.address = 0,
			.length = LKL_EXT_USER_TASK_SIZE,
			.mm_id = context->id,
		};

		/* Queue exhaustion conservatively revokes, never loses a change. */
		lkl_kernel_revoke(context, &op, 1);
	} else if (context->pending_count) {
		lkl_kernel_revoke(context, context->pending, context->pending_count);
	}
	context->pending_count = 0;
	context->revoke_all = false;
#endif
}

int lkl_ext_user_flush_mm(struct mm_struct *mm, bool defer_on_eagain)
{
	struct lkl_ext_mm *context;

	if (!lkl_ext_user_mm_managed(mm))
		return 0;
	context = mm->context.ext_user;
#ifdef CONFIG_LKL_SMP
	if (lkl_kernel_drained(context))
		return 0;
#endif
	lkl_projection_lock(context, P_FLUSH);
	lkl_kernel_flush_locked(context);
	lkl_projection_unlock(context);
	return 0;
}

#ifdef CONFIG_ARCH_WANT_BATCHED_UNMAP_TLB_FLUSH
bool lkl_ext_user_batch_prepare(struct mm_struct *mm)
{
	struct arch_tlbflush_unmap_batch *batch = &current->tlb_ubc.arch;

	if (!lkl_ext_user_mm_managed(mm))
		return false;
	if (batch->count == LKL_TLBBATCH_MMS)
		lkl_ext_user_batch_flush(batch);
	/* An overflow would revoke the whole address space. */
	if (READ_ONCE(mm->context.ext_user->pending_count) >= LKL_KERNEL_PENDING_OPS / 2)
		lkl_ext_user_flush_mm(mm, false);
	return true;
}

/* PTL held: the page is still mapped by mm's rmap, so mm is alive. */
void lkl_ext_user_batch_add(struct arch_tlbflush_unmap_batch *batch, struct mm_struct *mm)
{
	unsigned int i;

	for (i = batch->count; i--; )
		if (batch->mm[i] == mm)
			return;
	mmgrab(mm);
	batch->mm[batch->count++] = mm;
}

void lkl_ext_user_batch_flush(struct arch_tlbflush_unmap_batch *batch)
{
	while (batch->count) {
		struct mm_struct *mm = batch->mm[--batch->count];

		lkl_ext_user_flush_mm(mm, false);
		mmdrop(mm);
	}
}
#endif

#ifdef CONFIG_LKL_SMP
static bool lkl_kernel_projection_pending(struct mm_struct *mm, u32 threshold)
{
	struct lkl_ext_mm *context;
	bool pending;

	if (!lkl_ext_user_mm_managed(mm))
		return false;
	context = mm->context.ext_user;
	spin_lock(&context->pending_lock);
	pending = context->revoke_all || context->pending_count >= threshold;
	spin_unlock(&context->pending_lock);
	return pending;
}
#endif

bool lkl_ext_user_projection_near_full(struct mm_struct *mm)
{
#ifdef CONFIG_LKL_SMP
	return lkl_kernel_projection_pending(mm, LKL_KERNEL_PENDING_OPS / 2);
#else
	return lkl_ext_user_mm_managed(mm) &&
		(mm->context.ext_user->revoke_all ||
		 mm->context.ext_user->pending_count >= LKL_KERNEL_PENDING_OPS / 2);
#endif
}

bool lkl_ext_user_tlb_revoke_ready(struct mm_struct *mm)
{
	return lkl_ext_user_flush_mm(mm, false) == 0;
}

/* All host failures enter DEAD before returning, so gather failure retention
 * is unreachable on this host; the generic gather still references this API.
 */
void lkl_ext_user_defer_gather_batches(struct mm_struct *mm,
	struct mmu_gather_batch *batches)
{
	panic("LKL synchronous projection did not revoke gathered pages");
}

static u32 lkl_kernel_pte_prot(pte_t pte)
{
	u32 prot = 0;

	if (!pte_get_bits(pte, _PAGE_PRESENT))
		return 0;
	if (pte_read(pte))
		prot |= LKL_EXT_USER_PROT_READ;
	if (pte_write(pte) && pte_dirty(pte))
		prot |= LKL_EXT_USER_PROT_WRITE;
	if (pte_exec(pte))
		prot |= LKL_EXT_USER_PROT_EXEC;
	return prot;
}
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
static void lkl_kernel_audit_record_locked(struct lkl_ext_mm *context,
					    unsigned long address, unsigned long length)
{
	unsigned long end = address + length;

	for (; address < end; address += PAGE_SIZE) {
		context->audit_installs[context->audit_head++ %
					ARRAY_SIZE(context->audit_installs)] = address;
		if (context->audit_count < ARRAY_SIZE(context->audit_installs))
			context->audit_count++;
	}
}
static bool lkl_kernel_audit_pending(struct lkl_ext_mm *context)
{
	bool pending;

#ifdef CONFIG_LKL_SMP
	spin_lock(&context->pending_lock);
#endif
	pending = context->pending_count || context->revoke_all;
#ifdef CONFIG_LKL_SMP
	spin_unlock(&context->pending_lock);
#endif
	return pending;
}


/* The PTL stabilizes each authoritative PTE for the native comparison.
 * A newly pending revocation has not reached its drain point; audit it on
 * that drain instead of interpreting the old native grant as corruption.
 */
static void lkl_kernel_audit_range_locked(struct lkl_ext_mm *context,
					  unsigned long start, unsigned long end)
{
	struct lkl_kernel_projector *projector;
	end = min_t(unsigned long, end, LKL_EXT_USER_TASK_SIZE);
	if (start >= end)
		return;


	list_for_each_entry(projector, &context->projectors, link) {
		unsigned long cursor = start;

		while (cursor < end) {
			u64 address, native_pa, expected_pa = 0;
			u32 native_prot, linux_prot = 0;
			pgd_t *pgd;
			p4d_t *p4d;
			pud_t *pud;
			pmd_t *pmd;
			pte_t *ptep;
			spinlock_t *ptl;
			int error = 0;
			bool pending;

			error = lkl_kernel_projection_ops->audit_next(projector->opaque,
					cursor, end, &address, &native_pa, &native_prot);
			if (error == -ENOSYS) {
				atomic64_inc(&lkl_proj_audit_unsupported);
				break;
			}
			if (error == -ENOENT)
				break;
			if (error || address < cursor || address >= end ||
			    (address & ~PAGE_MASK))
				panic("LKL projection audit native walk failed: %d", error);
			cursor = address + PAGE_SIZE;
			pgd = pgd_offset(context->mm, address);
			if (pgd_none(*pgd) || pgd_bad(*pgd))
				goto missing;
			p4d = p4d_offset(pgd, address);
			if (p4d_none(*p4d) || p4d_bad(*p4d))
				goto missing;
			pud = pud_offset(p4d, address);
			if (pud_none(*pud) || pud_bad(*pud))
				goto missing;
			pmd = pmd_offset(pud, address);
			if (pmd_none(*pmd) || pmd_bad(*pmd))
				goto missing;
#ifdef CONFIG_LKL_EXT_USER_THP
			if (pmd_leaf(*pmd)) {
				pmd_t entry;

				ptl = pmd_lock(context->mm, pmd);
				entry = READ_ONCE(*pmd);
				if (!pmd_leaf(entry) || !pmd_present(entry)) {
					spin_unlock(ptl);
					goto missing;
				}
				linux_prot = pmd_read(entry) ?
					LKL_EXT_USER_PROT_READ : 0;
				if (pmd_write(entry) && pmd_dirty(entry))
					linux_prot |= LKL_EXT_USER_PROT_WRITE;
				if (pmd_exec(entry))
					linux_prot |= LKL_EXT_USER_PROT_EXEC;
				error = lkl_kernel_projection_ops->audit_frame(
					((u64)pmd_pfn(entry) << PAGE_SHIFT) -
					memory_start + (address & ~PMD_MASK), &expected_pa);
				pending = lkl_kernel_audit_pending(context);
				if (!pending && (error || !linux_prot ||
				    (native_prot & ~linux_prot) ||
				    native_pa != expected_pa))
					panic("LKL projection audit leaf mismatch at %llx",
					      address);
				spin_unlock(ptl);
				continue;
			}
#endif
			ptep = pte_offset_map_lock(context->mm, pmd, address, &ptl);
			if (!ptep)
				goto missing;
			if (pte_present(ptep_get(ptep))) {
				pte_t entry = ptep_get(ptep);

				linux_prot = lkl_kernel_pte_prot(entry);
				error = lkl_kernel_projection_ops->audit_frame(
					((u64)pte_pfn(entry) << PAGE_SHIFT) -
					memory_start, &expected_pa);
			}
			pending = lkl_kernel_audit_pending(context);
			if (!pending && (error || !linux_prot ||
			    (native_prot & ~linux_prot) || native_pa != expected_pa))
				panic("LKL projection audit PTE mismatch at %llx", address);
			pte_unmap_unlock(ptep, ptl);
			continue;
missing:
			pending = lkl_kernel_audit_pending(context);
			if (!pending)
				panic("LKL projection audit unmapped PTE at %llx", address);
		}
	}
}

static void lkl_kernel_audit_installs_locked(struct lkl_ext_mm *context)
{
	u32 i;

	for (i = 0; i < context->audit_count; i++) {
		unsigned long address = context->audit_installs[i];

		lkl_kernel_audit_range_locked(context, address,
					      address + PAGE_SIZE);
	}
}
#endif

/* PTL-only producer: no host calls and no allocation, including overflow. */
static void lkl_kernel_queue(struct mm_struct *mm,
	struct lkl_ext_user_projection op)
{
	struct lkl_ext_mm *context = mm->context.ext_user;
#ifdef CONFIG_LKL_SMP
	struct lkl_ext_user_projection *pending;
	struct lkl_ext_user_projection *last;

	if (READ_ONCE(context->dying))
		return;
	spin_lock(&context->pending_lock);
	lkl_kernel_revoke_stamp(context, op.address, op.address + op.length);
	if (context->dying || list_empty(&context->projectors) ||
	    context->revoke_all)
		goto unlock;
	pending = context->pending;
	pending += context->pending_offset;
	op.mm_id = context->id;
	if (context->pending_count) {
		last = &pending[context->pending_count - 1];
		if (last->kind == op.kind && last->prot == op.prot &&
		    last->address + last->length == op.address) {
			last->length += op.length;
			goto unlock;
		}
	}
	if (context->pending_count == LKL_KERNEL_PENDING_OPS) {
		context->revoke_all = true;
		goto unlock;
	}
	pending[context->pending_count++] = op;
unlock:
	spin_unlock(&context->pending_lock);
#else
	struct lkl_ext_user_projection *last;

	if (context->dying || list_empty(&context->projectors) ||
	    context->revoke_all)
		return;
	op.mm_id = context->id;
	if (context->pending_count) {
		last = &context->pending[context->pending_count - 1];
		if (last->kind == op.kind && last->prot == op.prot &&
		    last->address + last->length == op.address) {
			last->length += op.length;
			return;
		}
	}
	if (context->pending_count == LKL_KERNEL_PENDING_OPS) {
		context->revoke_all = true;
		return;
	}
	context->pending[context->pending_count++] = op;
#endif
}
#include "mm_pte_notifier.inc"


/* u64 + __atomic_*: read by SNAPSHOT ext-user without the CPU lease; atomic64_t is the generic UP version (irq save/restore of the global irqs_enabled; KPI 'Host-called Linux helpers'). */
static u64 lkl_mm_init_failures;

int lkl_ext_user_mm_init(struct task_struct *task, struct mm_struct *mm)
{
	struct lkl_ext_mm *context;
	struct mmu_notifier *notifier;

	mm->context.ext_user = NULL;
	mm->context.ldt = NULL;		/* dup_mm() copied the pointer with the rest of the mm; lkl_ldt_dup() makes this mm's own copy */
	mm->context.ldt_serial = 0;
	context = kzalloc(sizeof(*context), GFP_KERNEL);
	if (!context)
		return -ENOMEM;
	mutex_init(&context->projection_lock);
#ifdef CONFIG_LKL_SMP
	spin_lock_init(&context->pending_lock);
	init_waitqueue_head(&context->invalidate_wait);
#endif
	INIT_LIST_HEAD(&context->projectors);
	atomic64_set(&context->uaccess_generation, 1);
	context->id = atomic64_inc_return(&lkl_kernel_next_mm_id);
	if (unlikely(!context->id))
		panic("LKL external mm identity exhausted");
	context->mm = mm;
	/*
	 * Register the MMU notifier NOW, while the mm has no VMAs.  mmu_notifier_get() registers through mm_take_all_locks(), which gives up with -EINTR when
	 * ANY signal is pending for current (signal_pending(): the flag, not the mask) - but only from inside its per-VMA loops: an mm without VMAs has nothing to
	 * iterate, so EINTR is impossible here.  Registering at attach time (after exec populated the stack VMA) failed whenever the exec'ing thread carried a
	 * signal across execve (a Go runtime's SIGURG preemption signal: the slot2 `snap install firefox` hang) and the native exec failed.  init_new_context()
	 * runs in mm_init() before dup_mmap()/the exec stack exist, with no lock held but the new mm's own mmap_lock (taken by mmu_notifier_get): the allocations
	 * here are GFP_KERNEL like the context's, never under projection_lock (nobody can hold it for an mm that does not exist yet).  mm_init() can still fail
	 * AFTER this (mm_alloc_cid, percpu counters): lkl_ext_user_mm_destroy() then tears the registration down synchronously.
	 */
	notifier = mmu_notifier_get(&lkl_kernel_notifier_ops, mm);
	if (IS_ERR(notifier)) {
		int error = PTR_ERR(notifier);

		kfree(context);
		return error;
	}
	context->notifier = notifier;
#ifdef CONFIG_LKL_SMP
	mm->context.ext_user = context;
	spin_lock(&lkl_kernel_mms_lock);
	list_add_tail(&context->all_mms, &lkl_kernel_mms);
	spin_unlock(&lkl_kernel_mms_lock);
#else
	list_add_tail(&context->all_mms, &lkl_kernel_mms);
	mm->context.ext_user = context;
#endif
	return 0;
}

#ifdef LKL_MM_INIT_FAIL_TEST
/*
 * Test kernels only (KCFLAGS=-DLKL_MM_INIT_FAIL_TEST=N, N > 0; compiled out of every other kernel, nothing can enable it at run time): kernel/fork.c mm_init()
 * asks this right after init_new_context() and mm_alloc_cid() succeeded, and fails (-> destroy_context() -> lkl_ext_user_mm_destroy() with the notifier still
 * registered: the teardown path no VM can otherwise reach) on every Nth call made by a task whose comm starts with "mmf_" (the fork-loop fixture names itself with
 * prctl(PR_SET_NAME); the rest of the guest is never touched).
 */
static atomic_t lkl_mm_init_fail_calls = ATOMIC_INIT(0);

bool lkl_ext_user_mm_init_fail_test(void)
{
	if (strncmp(current->comm, "mmf_", 4))
		return false;
	if (atomic_inc_return(&lkl_mm_init_fail_calls) % LKL_MM_INIT_FAIL_TEST)
		return false;
	__atomic_add_fetch(&lkl_mm_init_failures, 1, __ATOMIC_RELAXED);
	return true;
}
#endif

/* Always counted; read at a lease boundary by the host snapshot. */
int lkl_ext_user_mm_profile_snapshot(u64 *notifiers_live, u64 *init_failures)
{
	if (!notifiers_live || !init_failures)
		return -EINVAL;
	*notifiers_live = (u64)atomic_read(&lkl_kernel_notifiers_live);
	*init_failures = __atomic_load_n(&lkl_mm_init_failures, __ATOMIC_RELAXED);
	return 0;
}

void lkl_ext_user_mm_destroy(struct mm_struct *mm)
{
	struct lkl_ext_mm *context = mm->context.ext_user;

	lkl_ldt_mm_free(mm);
	if (!context)
		return;
#ifdef CONFIG_LKL_SMP
	spin_lock(&lkl_kernel_mms_lock);
	list_del(&context->all_mms);
	spin_unlock(&lkl_kernel_mms_lock);
#endif
	/* An attached mm must have completed notifier release before teardown. */
	if (unlikely(!list_empty(&context->projectors)))
		panic("LKL external mm destroyed before projection release");
	if (context->notifier) {
		/*
		 * Registered at mm_init() but never released: mm_init() failed after init_new_context() (the only way to get here; every mm that
		 * ran exit_mmap() went through lkl_kernel_release_notifier(), which cleared the pointer) and the mm is about to be freed by
		 * free_mm() without exit_mmap()/__mmdrop().  mmu_notifier_put() frees the notifier and drops the mm_count reference it holds
		 * from an SRCU callback: wait for that callback BEFORE the mm is freed (or it runs on freed memory), and free the subscriptions
		 * __mmdrop() would have freed.  Process context, nothing locked.
		 */
		mmu_notifier_put(context->notifier);
		context->notifier = NULL;
		mmu_notifier_synchronize();
		mmu_notifier_subscriptions_destroy(mm);
	}
#ifndef CONFIG_LKL_SMP
	list_del(&context->all_mms);
#endif
	mm->context.ext_user = NULL;
	kvfree(context->pending);
	kfree(context);
}

int lkl_ext_user_register_projection_ops(
	const struct lkl_ext_user_projection_ops *ops)
{
	if (!ops || !ops->attach || !ops->project || !ops->release ||
	    !ops->project_checked || !ops->young)
		return -EINVAL;
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
	/* Legacy registration cannot establish the appended callback's size. */
	return -EOPNOTSUPP;
#endif
	if (lkl_kernel_projection_ops && lkl_kernel_projection_ops != ops)
		return -EBUSY;
	lkl_kernel_projection_ops = ops;
	return 0;
}
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
int lkl_ext_user_register_projection_ops_audit(
	const struct lkl_ext_user_projection_ops *ops, u32 size)
{
	if (!ops || size != sizeof(*ops) || ops->size != size ||
	    !ops->attach || !ops->project || !ops->release ||
	    !ops->project_checked || !ops->young || !ops->audit_next ||
	    !ops->audit_frame)
		return -EINVAL;
	if (lkl_kernel_projection_ops && lkl_kernel_projection_ops != ops)
		return -EBUSY;
	lkl_kernel_projection_ops = ops;
	return 0;
}
#endif

bool lkl_ext_user_projection_registered(void)
{
	return lkl_kernel_projection_ops != NULL;
}

#ifdef LKL_ATTACH_RECLAIM_TEST
/*
 * Test kernels only (KCFLAGS=-DLKL_ATTACH_RECLAIM_TEST=1 [-DLKL_ATTACH_RECLAIM_TEST_AFTER=n]; compiled out of every production kernel, nothing can enable it at run time).
 * Emulates what direct reclaim does inside a GFP_KERNEL allocation: it unmaps through the mm's notifiers (try_to_unmap ->
 * mmu_notifier_invalidate_range_start for every mm that maps the page, this one included, e.g. a fork child sharing its parent's pages).  Called
 * at each allocation point of the attach path, so an allocation made while projection_lock is held self-deadlocks here, deterministically.
 */
#ifndef LKL_ATTACH_RECLAIM_TEST_AFTER
#define LKL_ATTACH_RECLAIM_TEST_AFTER 0
#endif
static atomic_t lkl_kernel_test_reclaim_calls;

static void lkl_kernel_test_reclaim(struct mm_struct *mm)
{
	struct mmu_notifier_range range;

	/* Armed only from the Nth allocation point on (two per first attach of an mm): a test can let BOOT finish and the core reach RUNNING first. */
	if (atomic_inc_return(&lkl_kernel_test_reclaim_calls) <= LKL_ATTACH_RECLAIM_TEST_AFTER)
		return;
	mmu_notifier_range_init(&range, MMU_NOTIFY_UNMAP, 0, mm, 0, PAGE_SIZE);
	mmu_notifier_invalidate_range_start(&range);
	mmu_notifier_invalidate_range_end(&range);
}
#define LKL_ATTACH_ALLOC_POINT(mm) lkl_kernel_test_reclaim(mm)
#else
#define LKL_ATTACH_ALLOC_POINT(mm) do { } while (0)
#endif

#ifdef CONFIG_LKL_SMP
#define LKL_KERNEL_PENDING_BUFFERS 2U
#endif

int lkl_ext_user_attach_vmspace_task_cpu_held(struct task_struct *task,
	void *opaque, bool prepared)
{
	struct lkl_kernel_projector *projector, *member;
	struct lkl_ext_mm *context;
	struct lkl_ext_user_projection *pending = NULL;
#ifdef CONFIG_LKL_SMP
	struct mm_struct *mm;
#endif
	u64 granule = 0;
	int error;

#ifdef CONFIG_LKL_SMP
	if (!task || !opaque || !lkl_kernel_projection_ops)
		return -EINVAL;
	mm = get_task_mm(task);
	if (!lkl_ext_user_mm_managed(mm)) {
		error = -EINVAL;
		goto put_mm;
	}
	context = mm->context.ext_user;
	if (READ_ONCE(context->dying)) {
		error = -ESHUTDOWN;
		goto put_mm;
	}
	LKL_ATTACH_ALLOC_POINT(mm);
	projector = kzalloc(sizeof(*projector), GFP_KERNEL);
	if (!projector) {
		error = -ENOMEM;
		goto put_mm;
	}
#else
	if (!task || !opaque || !lkl_kernel_projection_ops ||
	    !lkl_ext_user_mm_managed(task->mm))
		return -EINVAL;
	context = task->mm->context.ext_user;
	if (context->dying)
		return -ESHUTDOWN;
	if (!context->notifier)	/* registered at mm_init() (lkl_ext_user_mm_init); never absent on a live mm */
		return -ESHUTDOWN;
	LKL_ATTACH_ALLOC_POINT(task->mm);
	projector = kzalloc(sizeof(*projector), GFP_KERNEL);
	if (!projector)
		return -ENOMEM;
#endif
	projector->opaque = opaque;
	projector->tgid = task_tgid_nr(task);
#ifdef CONFIG_LKL_SMP
	atomic_set(&projector->busy, 0);
	init_waitqueue_head(&projector->idle);
#endif
	/*
	 * Never allocate under projection_lock.  A GFP_KERNEL allocation enters
	 * direct reclaim, which unmaps pages through lkl_kernel_invalidate_start()
	 * and takes this same lock for every mm that maps the page, this one
	 * included (a fork child shares its parent's pages): the allocating task
	 * would deadlock on itself, and every task that later reclaims a page this
	 * mm maps would queue behind it.  The queue is installed under the lock.
	 */
	if (!READ_ONCE(context->pending)) {
#ifdef CONFIG_LKL_SMP
		LKL_ATTACH_ALLOC_POINT(mm);
		pending = kvcalloc(LKL_KERNEL_PENDING_BUFFERS * LKL_KERNEL_PENDING_OPS,
			sizeof(*pending), GFP_KERNEL);
#else
		LKL_ATTACH_ALLOC_POINT(task->mm);
		pending = kvcalloc(LKL_KERNEL_PENDING_OPS, sizeof(*pending),
			GFP_KERNEL);
#endif
		if (!pending) {
			kfree(projector);
#ifdef CONFIG_LKL_SMP
			error = -ENOMEM;
			goto put_mm;
#else
			return -ENOMEM;
#endif
		}
	}
	lkl_projection_lock(context, P_ATTACH);
#ifdef CONFIG_LKL_SMP
	if (context->dying || !context->notifier) {
		error = -ESHUTDOWN;
		goto out;
	}
#endif
	if (!context->pending) {
#ifdef CONFIG_LKL_SMP
		WRITE_ONCE(context->pending, pending);
#else
		context->pending = pending;
#endif
		pending = NULL;
	}
	list_for_each_entry(member, &context->projectors, link) {
		if (member->opaque == opaque) {
			error = member->tgid == projector->tgid ? 0 : -EBUSY;
			goto out;
		}
		if (member->tgid == projector->tgid) {
			error = -EBUSY;
			goto out;
		}
	}
	error = lkl_kernel_projection_ops->attach(opaque, context->id,
		task_tgid_vnr(task), task_pid_vnr(task), &granule);
	if (error)
		goto out;
#ifdef CONFIG_LKL_EXT_USER_THP
	/* Low 32 bits are the 4 KiB projection granule.  Every endpoint attached
	 * to this mm must support a leaf before a MAP2M can be sent. */
	if ((granule & ~(LKL_EXT_USER_GRANULE_F_2M | 0xffffffffULL)) ||
	    (granule & 0xffffffffULL) != LKL_EXT_USER_PROJECT_GRANULE) {
		error = lkl_kernel_projection_ops->release(opaque, context->id);
		if (error)
			panic("LKL incompatible projector release failed: %d", error);
		error = -EINVAL;
		goto out;
	}
	projector->map2m_capable = !!(granule & LKL_EXT_USER_GRANULE_F_2M);
	context->native_2m_capable = list_empty(&context->projectors) ?
		projector->map2m_capable :
		context->native_2m_capable && projector->map2m_capable;
	if (projector->map2m_capable)
		atomic_long_inc(&lkl_kernel_map2m_capable_attaches);
#else
	if (granule != LKL_EXT_USER_PROJECT_GRANULE) {
		error = lkl_kernel_projection_ops->release(opaque, context->id);
		if (error)
			panic("LKL incompatible projector release failed: %d", error);
		error = -EINVAL;
		goto out;
	}
#endif
#ifdef CONFIG_LKL_SMP
	spin_lock(&context->pending_lock);
#endif
#ifdef CONFIG_LKL_SMP
	list_add_tail_rcu(&projector->link, &context->projectors);
#else
	list_add_tail(&projector->link, &context->projectors);
#endif
#ifdef CONFIG_LKL_SMP
	spin_unlock(&context->pending_lock);
#endif
	projector = NULL;
out:
	lkl_projection_unlock(context);
	kvfree(pending);
	kfree(projector);
#ifdef CONFIG_LKL_SMP
put_mm:
	if (mm)
		mmput(mm);
#endif
	return error;
}

int lkl_ext_user_attach_vmspace(struct lkl_external_task *handle, void *opaque)
{
	int error = lkl_ext_user_begin(handle);

	if (error)
		return error;
	error = lkl_ext_user_attach_vmspace_task_cpu_held(
		lkl_ext_user_task_struct(handle), opaque, false);
	lkl_ext_user_end(handle);
	return error;
}

int lkl_ext_user_attach_vmspace_unbound(struct lkl_external_task *handle,
	void *opaque)
{
#ifdef CONFIG_LKL_SMP
	struct task_struct *task;
	int error;

	if (!handle || !opaque)
		return -EINVAL;
	error = lkl_host_control_begin();
	if (error < 0)
		return error;
	/* Take a task reference while the PREPARED handle is still in the
	 * registry; the attach helper then holds the mm across allocation
	 * and projection. Do not dereference handle after the lookup. */
	task = lkl_ext_user_get_prepared_task(handle);
	if (task) {
		error = lkl_ext_user_attach_vmspace_task_cpu_held(task, opaque, true);
		put_task_struct(task);
	} else {
		error = -ESRCH;
	}
	lkl_host_control_end();
	return error;
#else
	int error = lkl_cpu_get();

	if (error < 0)
		return error;
	error = lkl_ext_user_attach_vmspace_task_cpu_held(
		lkl_ext_user_task_struct_unbound(handle), opaque, true);
	lkl_cpu_put();
	return error;
#endif
}

int lkl_ext_user_flush_projection_cpu_held(struct lkl_external_task *handle)
{
	struct task_struct *task = lkl_ext_user_task_struct(handle);
#ifdef CONFIG_LKL_SMP
	struct mm_struct *mm;
	int error;

	if (!task)
		return -EPERM;
	mm = get_task_mm(task);
	if (!mm)
		return 0;
	error = lkl_ext_user_flush_mm(mm, false);
	mmput(mm);
	return error;
#else

	return task ? lkl_ext_user_flush_mm(task->mm, false) : -EPERM;
#endif
}

int lkl_ext_user_flush_projection(struct lkl_external_task *handle)
{
	int error = lkl_ext_user_begin(handle);

	if (error)
		return error;
	error = lkl_ext_user_flush_projection_cpu_held(handle);
	lkl_ext_user_end(handle);
	return error;
}

int lkl_ext_user_task_projection_pending(struct task_struct *task)
{
#ifdef CONFIG_LKL_SMP
	bool pending;

	if (!task)
		return 0;
	task_lock(task);
	pending = lkl_kernel_projection_pending(task->mm, 1);
	task_unlock(task);
	return pending;
#else
	struct lkl_ext_mm *context;

	if (!task || !lkl_ext_user_mm_managed(task->mm))
		return 0;
	context = task->mm->context.ext_user;
	return context->pending_count || context->revoke_all;
#endif
}

int lkl_ext_user_projection_pending_cpu_held(struct lkl_external_task *handle)
{
	struct task_struct *task = lkl_ext_user_task_struct(handle);

	return task ? lkl_ext_user_task_projection_pending(task) : -EPERM;
}

int lkl_ext_user_projection_pending(struct lkl_external_task *handle)
{
	int error = lkl_ext_user_begin(handle);

	if (error)
		return error;
	error = lkl_ext_user_projection_pending_cpu_held(handle);
	lkl_ext_user_end(handle);
	return error;
}
/*
 * Exec/exit of one CLONE_VM process must detach its vmspace even while a
 * different process keeps the Linux mm alive. The endpoint owns opaque until
 * this call completes; notifier release handles final Linux-mm teardown.
 */
int lkl_ext_user_detach_vmspace(u64 mm_id, void *opaque)
{
	struct lkl_ext_mm *context;
	struct lkl_kernel_projector *projector;
	struct mm_struct *mm = NULL;
#ifdef CONFIG_LKL_SMP
	int error = lkl_host_control_begin();
#else
	int error = lkl_cpu_get();
#endif

	if (error < 0)
		return error;
#ifdef CONFIG_LKL_SMP
	spin_lock(&lkl_kernel_mms_lock);
	list_for_each_entry(context, &lkl_kernel_mms, all_mms) {
		if (context->id != mm_id)
			continue;
		/* Even after the last mmput, detach must serialize with release. */
		if (!atomic_inc_not_zero(&context->mm->mm_count))
			break;
		mm = context->mm;
		break;
	}
	spin_unlock(&lkl_kernel_mms_lock);
#else
	list_for_each_entry(context, &lkl_kernel_mms, all_mms) {
		if (context->id == mm_id && mmget_not_zero(context->mm)) {
			mm = context->mm;
			break;
		}
	}
#endif
	if (!mm) {
#ifdef CONFIG_LKL_SMP
		lkl_host_control_end();
#else
		lkl_cpu_put();
#endif
		return 0; /* Final notifier release already removed the vmspace. */
	}
	lkl_projection_lock(context, P_DETACH);
	list_for_each_entry(projector, &context->projectors, link) {
		if (projector->opaque != opaque)
			continue;
#ifdef CONFIG_LKL_SMP
		lkl_kernel_draining(context, true);
		lkl_kernel_projector_detach(context, projector);
#endif
		error = lkl_kernel_projection_ops->release(opaque, context->id);
		if (unlikely(error))
			panic("LKL projector detach failed: %d", error);
#ifdef CONFIG_LKL_SMP
		lkl_kernel_draining(context, false);
#else
		list_del(&projector->link);
#endif
#ifdef CONFIG_LKL_EXT_USER_THP
		/* An incapable member can leave; reevaluate the surviving set. */
		context->native_2m_capable = !list_empty(&context->projectors);
		if (context->native_2m_capable) {
			struct lkl_kernel_projector *member;

			list_for_each_entry(member, &context->projectors, link)
				context->native_2m_capable &= member->map2m_capable;
		}
#endif
#ifdef CONFIG_LKL_SMP
		kfree_rcu(projector, rcu);
#else
		kfree(projector);
#endif
		break;
	}
	lkl_projection_unlock(context);
#ifdef CONFIG_LKL_SMP
	mmdrop(mm);
	lkl_host_control_end();
#else
	mmput(mm);
	lkl_cpu_put();
#endif
	return 0;
}


int lkl_ext_user_prepare_unmap(struct mm_struct *mm, unsigned long start,
	unsigned long end)
{
	return lkl_ext_user_flush_mm(mm, false);
}

int lkl_ext_user_inval_profile_snapshot(struct lkl_ext_user_inval_profile *out)
{
#ifdef CONFIG_LKL_SMP
	unsigned int i, j;
#endif

	if (!out)
		return -EINVAL;
#ifdef CONFIG_LKL_SMP
	for (i = 0; i < ARRAY_SIZE(out->count); i++)
		for (j = 0; j < ARRAY_SIZE(out->count[i]); j++)
			out->count[i][j] = lkl_mm_profile_read(&lkl_kernel_inval_profile.count[i][j]);
#else
	*out = lkl_kernel_inval_profile;
#endif
	return 0;
}

#include "mm_fault.inc"
