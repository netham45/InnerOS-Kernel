/* Census: who holds this mm's projection_lock and how many tasks wait for it.  Lease-held readers only (all Linux code runs under the one lease, so the
 * wait list cannot change underneath).  The owner word is a task pointer with three flag bits.  -ENOENT: the mm is not managed. */
int lkl_ext_user_mm_projection_lock_info(struct mm_struct *mm, s32 *owner_pid, u32 *owner_state, u32 *waiters, u64 *id)
{
	struct lkl_ext_mm *context;
	struct task_struct *owner;
	struct list_head *entry;
	u32 n = 0;

	*owner_pid = 0; *owner_state = 0; *waiters = 0; *id = 0;
	if (!mm || mm == &init_mm || !(context = mm->context.ext_user))
		return -ENOENT;
	*id = context->id;
	owner = (struct task_struct *)(atomic_long_read(&context->projection_lock.owner) & ~7UL);
	if (owner) {
		*owner_pid = task_pid_nr(owner);
		*owner_state = READ_ONCE(owner->__state);
	}
	list_for_each(entry, &context->projection_lock.wait_list)
		if (++n >= 4096)
			break;
	*waiters = n;
	return 0;
}

bool lkl_ext_user_mm_managed(struct mm_struct *mm)
{
	return mm && mm != &init_mm && mm->context.ext_user;
}
#ifdef CONFIG_LKL_EXT_USER_QUARTET
void lkl_ext_user_quartet_lock(struct mm_struct *mm)
{
	mutex_lock(&mm->context.ext_user->quartet_lock);
}

void lkl_ext_user_quartet_unlock(struct mm_struct *mm)
{
	mutex_unlock(&mm->context.ext_user->quartet_lock);
}
#endif

bool lkl_ext_user_mm_native_attached(struct mm_struct *mm)
{
	return lkl_ext_user_mm_managed(mm) &&
		!list_empty(&mm->context.ext_user->projectors);
}

bool lkl_ext_user_mm_native_projected(struct mm_struct *mm)
{
	return lkl_ext_user_mm_native_attached(mm) &&
		!mm->context.ext_user->dying;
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

static void lkl_kernel_flush_locked(struct lkl_ext_mm *context)
{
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
}

int lkl_ext_user_flush_mm(struct mm_struct *mm, bool defer_on_eagain)
{
	struct lkl_ext_mm *context;

	if (!lkl_ext_user_mm_managed(mm))
		return 0;
	context = mm->context.ext_user;
	mutex_lock(&context->projection_lock);
	lkl_kernel_flush_locked(context);
	mutex_unlock(&context->projection_lock);
	return 0;
}

bool lkl_ext_user_projection_near_full(struct mm_struct *mm)
{
	return lkl_ext_user_mm_managed(mm) &&
		(mm->context.ext_user->revoke_all ||
		 mm->context.ext_user->pending_count >= LKL_KERNEL_PENDING_OPS / 2);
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

/* PTL-only producer: no host calls and no allocation, including overflow. */
static void lkl_kernel_queue(struct mm_struct *mm,
	struct lkl_ext_user_projection op)
{
	struct lkl_ext_mm *context = mm->context.ext_user;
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
#ifdef CONFIG_LKL_EXT_USER_QUARTET
	mutex_init(&context->quartet_lock);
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
	list_add_tail(&context->all_mms, &lkl_kernel_mms);
	mm->context.ext_user = context;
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
	list_del(&context->all_mms);
	mm->context.ext_user = NULL;
	kvfree(context->pending);
	kfree(context);
}

int lkl_ext_user_register_projection_ops(
	const struct lkl_ext_user_projection_ops *ops)
{
	if (!ops || !ops->attach || !ops->project || !ops->release)
		return -EINVAL;
	if (lkl_kernel_projection_ops && lkl_kernel_projection_ops != ops)
		return -EBUSY;
	lkl_kernel_projection_ops = ops;
	return 0;
}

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

int lkl_ext_user_attach_vmspace_task_cpu_held(struct task_struct *task,
	void *opaque, bool prepared)
{
	struct lkl_kernel_projector *projector, *member;
	struct lkl_ext_mm *context;
	struct lkl_ext_user_projection *pending = NULL;
	u64 granule = 0;
	int error;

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
	projector->opaque = opaque;
	projector->tgid = task_tgid_nr(task);
	/*
	 * Never allocate under projection_lock.  A GFP_KERNEL allocation enters
	 * direct reclaim, which unmaps pages through lkl_kernel_invalidate_start()
	 * and takes this same lock for every mm that maps the page, this one
	 * included (a fork child shares its parent's pages): the allocating task
	 * would deadlock on itself, and every task that later reclaims a page this
	 * mm maps would queue behind it.  The queue is installed under the lock.
	 */
	if (!READ_ONCE(context->pending)) {
		LKL_ATTACH_ALLOC_POINT(task->mm);
		pending = kvcalloc(LKL_KERNEL_PENDING_OPS, sizeof(*pending),
			GFP_KERNEL);
		if (!pending) {
			kfree(projector);
			return -ENOMEM;
		}
	}
	mutex_lock(&context->projection_lock);
	if (!context->pending) {
		context->pending = pending;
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
	/* Low 32 bits keep the old 16 KiB granule.  Every endpoint attached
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
#ifdef CONFIG_LKL_EXT_USER_QUARTET
	if (granule != LKL_EXT_USER_PROJECT_GRANULE) {
#else
	if (granule != PAGE_SIZE) {
#endif
		error = lkl_kernel_projection_ops->release(opaque, context->id);
		if (error)
			panic("LKL incompatible projector release failed: %d", error);
		error = -EINVAL;
		goto out;
	}
#endif
	list_add_tail(&projector->link, &context->projectors);
	projector = NULL;
out:
	mutex_unlock(&context->projection_lock);
	kvfree(pending);
	kfree(projector);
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
	int error = lkl_cpu_get();

	if (error < 0)
		return error;
	error = lkl_ext_user_attach_vmspace_task_cpu_held(
		lkl_ext_user_task_struct_unbound(handle), opaque, true);
	lkl_cpu_put();
	return error;
}

int lkl_ext_user_flush_projection_cpu_held(struct lkl_external_task *handle)
{
	struct task_struct *task = lkl_ext_user_task_struct(handle);

	return task ? lkl_ext_user_flush_mm(task->mm, false) : -EPERM;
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
	struct lkl_ext_mm *context;

	if (!task || !lkl_ext_user_mm_managed(task->mm))
		return 0;
	context = task->mm->context.ext_user;
	return context->pending_count || context->revoke_all;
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
	int error = lkl_cpu_get();

	if (error < 0)
		return error;
	list_for_each_entry(context, &lkl_kernel_mms, all_mms) {
		if (context->id == mm_id && mmget_not_zero(context->mm)) {
			mm = context->mm;
			break;
		}
	}
	if (!mm) {
		lkl_cpu_put();
		return 0; /* Final notifier release already removed the vmspace. */
	}
	mutex_lock(&context->projection_lock);
	list_for_each_entry(projector, &context->projectors, link) {
		if (projector->opaque != opaque)
			continue;
		error = lkl_kernel_projection_ops->release(opaque, context->id);
		if (unlikely(error))
			panic("LKL projector detach failed: %d", error);
		list_del(&projector->link);
#ifdef CONFIG_LKL_EXT_USER_THP
		/* An incapable member can leave; reevaluate the surviving set. */
		context->native_2m_capable = !list_empty(&context->projectors);
		if (context->native_2m_capable) {
			struct lkl_kernel_projector *member;

			list_for_each_entry(member, &context->projectors, link)
				context->native_2m_capable &= member->map2m_capable;
		}
#endif
		kfree(projector);
		break;
	}
	mutex_unlock(&context->projection_lock);
	mmput(mm);
	lkl_cpu_put();
	return 0;
}


int lkl_ext_user_prepare_unmap(struct mm_struct *mm, unsigned long start,
	unsigned long end)
{
	return lkl_ext_user_flush_mm(mm, false);
}

int lkl_ext_user_inval_profile_snapshot(struct lkl_ext_user_inval_profile *out)
{
	if (!out)
		return -EINVAL;
	*out = lkl_kernel_inval_profile;
	return 0;
}

#include "mm_fault.inc"
