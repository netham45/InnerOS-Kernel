/*
 * external_tasks.c: task handles, vfork, bind/unbind, fused syscall, syscall accessors.
 * Part of external_tasks.c, #included by it in place (one translation unit);
 * not compiled on its own.
 */

static int validate_handle(struct lkl_external_task *handle)
{
	if (!handle || handle->magic != LKL_EXT_MAGIC || !handle->task)
		return -EINVAL;
	return 0;
}

#ifdef CONFIG_LKL_SMP
/*
 * Compare addresses without dereferencing candidates. Snapshot callers
 * that only hold a core endpoint reference must also match its generation,
 * since a registered address may have been recycled.
 */
static bool handle_registered_locked(const struct lkl_external_task *handle)
{
	const struct lkl_external_task *h;

	hash_for_each_possible(external_handle_index, h, registry_node,
			       (unsigned long)handle)
		if (h == handle)
			return true;
	return false;
}

static struct task_struct *external_snapshot_task_gen(struct lkl_external_task *handle,
						      u64 generation)
{
	struct task_struct *task = NULL;
	unsigned long flags;

	if (!handle)
		return NULL;
	external_registry_lock_irqsave(flags);
	if (!handle_registered_locked(handle) || validate_handle(handle))
		goto unlock;
	if (generation && handle->registry_generation != generation)
		goto unlock;
	task = handle->task;
	get_task_struct(task);
unlock:
	external_registry_unlock_irqrestore(flags);
	return task;
}

static struct task_struct *external_snapshot_task(struct lkl_external_task *handle)
{
	return external_snapshot_task_gen(handle, 0);
}

/* Only the creator of an unpublished endpoint may sample the handle directly. */
u64 lkl_external_task_handle_generation(struct lkl_external_task *handle)
{
	return READ_ONCE(handle->registry_generation);
}

struct task_struct *lkl_ext_user_get_prepared_task(struct lkl_external_task *handle)
{
	struct task_struct *task = NULL;
	unsigned long flags;

	external_registry_lock_irqsave(flags);
	if (handle_registered_locked(handle) && !validate_handle(handle) &&
	    READ_ONCE(handle->state) == LKL_EXT_PREPARED && !handle->owner)
		task = get_task_struct(handle->task);
	external_registry_unlock_irqrestore(flags);
	return task;
}

static void external_snapshot_task_put(struct task_struct *task)
{
	put_task_struct(task);
}

static bool external_only_handle(struct lkl_external_task *handle)
{
	unsigned long flags;
	bool only;

	external_registry_lock_irqsave(flags);
	only = list_is_singular(&external_tasks) &&
		external_tasks.next == &handle->list;
	external_registry_unlock_irqrestore(flags);
	return only;
}

static struct file *external_swap_executable(struct lkl_external_task *handle,
					     struct file *exe)
{
	struct file *old;
	unsigned long flags;

	external_registry_lock_irqsave(flags);
	old = handle->executable;
	handle->executable = exe;
	external_registry_unlock_irqrestore(flags);
	return old;
}
#else
/*
 * Lease held.  True iff `handle` is a live registered handle.  For readers that are NOT the owner of the task (the core's SNAPSHOT tasks,
 * a control-plane thread): the core endpoint they hold a reference on does not pin this structure - the core's reap path releases the handle
 * (free_handle: list_del + kfree + put_task_struct, all under the lease) while the endpoint object lives on with its old `handle` pointer.
 * validate_handle() before the lease is a read of freed memory, and after the lease handle->task may be gone.  A pointer comparison against
 * the registry never dereferences the candidate, so it is safe for a stale pointer; a recycled address names another live handle (the answer
 * is then that task's, never a crash).  Owner-thread callers do not need it: a bound handle (handle->owner) is not releasable.
 */
static bool handle_registered_cpu_held(const struct lkl_external_task *handle)
{
	const struct lkl_external_task *h;

	list_for_each_entry(h, &external_tasks, list)
		if (h == handle)
			return true;
	return false;
}
#endif

void lkl_cpu_fatal_snapshot(struct lkl_cpu_fatal_state *out,
			    unsigned long dead_owner)
{
	struct lkl_external_task *handle = NULL;
	struct task_struct *task;
	struct thread_info *ti;
	unsigned int i;

	if (!out)
		return;

	lkl_cpu_lease_snapshot(&out->lease);
	out->version = LKL_CPU_FATAL_STATE_VERSION;
	out->valid = 0;
	out->thread_info = 0;
	out->task = 0;
	out->reserved_context = 0;
	out->ti_flags = 0;
	out->ti_tid = 0;
	out->ti_preempt_count = 0;
	out->pid = 0;
	out->tgid = 0;
	out->task_state = 0;
	out->exit_state = 0;
	out->external_active = 0;
	out->external_binding = LKL_CPU_FATAL_BINDING_MISSING;
	out->external_task = 0;
	out->external_syscall_active = 0;
	out->syscall_number = -1;
	out->reserved = 0;
	for (i = 0; i < ARRAY_SIZE(out->syscall_arguments); i++)
		out->syscall_arguments[i] = 0;
	out->regs_ip = 0;
	out->regs_sp = 0;
	out->regs_ax = 0;
	out->regs_orig_ax = 0;
	for (i = 0; i < sizeof(out->comm); i++)
		out->comm[i] = 0;

#ifdef CONFIG_LKL_SMP
	ti = NULL;
	for (i = 0; dead_owner && i < lkl_ncpus(); i++) {
		if (lkl_cpu_owner(i) != dead_owner)
			continue;
		task = lkl_sched_token_current(i);
		if (task)
			ti = task_thread_info(task);
		break;
	}
	if (i == lkl_ncpus() || !dead_owner)
		return;
	if (ti && (READ_ONCE(ti->tid) != dead_owner ||
		   lkl_cpu_owner(i) != dead_owner))
		ti = NULL;
	out->valid |= LKL_CPU_FATAL_VALID_LEASE_MATCH;
#else
	if (!dead_owner || !out->lease.count ||
	    out->lease.owner != dead_owner)
		return;
	out->valid |= LKL_CPU_FATAL_VALID_LEASE_MATCH;

	ti = READ_ONCE(_current_thread_info);
#endif
	if (!ti)
		return;
	out->valid |= LKL_CPU_FATAL_VALID_THREAD_INFO;
	out->thread_info = (unsigned long)ti;
	out->reserved_context = 0;
	out->ti_flags = READ_ONCE(ti->flags);
	out->ti_preempt_count = READ_ONCE(ti->preempt_count);
	out->ti_tid = READ_ONCE(ti->tid);

	task = READ_ONCE(ti->task);
	if (!task)
		return;
	out->valid |= LKL_CPU_FATAL_VALID_TASK | LKL_CPU_FATAL_VALID_REGS;
	out->task = (unsigned long)task;
	out->pid = READ_ONCE(task->pid);
	out->tgid = READ_ONCE(task->tgid);
	out->task_state = READ_ONCE(task->__state);
	out->exit_state = READ_ONCE(task->exit_state);
	for (i = 0; i < sizeof(out->comm); i++)
		out->comm[i] = READ_ONCE(task->comm[i]);
	out->comm[sizeof(out->comm) - 1] = 0;
	out->regs_ip = READ_ONCE(task->thread.regs.ip);
	out->regs_sp = READ_ONCE(task->thread.regs.sp);
	out->regs_ax = READ_ONCE(task->thread.regs.ax);
	out->regs_orig_ax = READ_ONCE(task->thread.regs.orig_ax);

	out->external_active = READ_ONCE(task->thread.ext_user_active);
	handle = READ_ONCE(task->thread.ext_user_task);
	out->external_task = (unsigned long)handle;
	if (!out->external_active && !handle)
		return;
	if (!out->external_active || !handle) {
		out->external_binding = LKL_CPU_FATAL_BINDING_INVALID;
		return;
	}
	if (READ_ONCE(handle->magic) != LKL_EXT_MAGIC ||
	    READ_ONCE(handle->task) != task) {
		out->external_binding = LKL_CPU_FATAL_BINDING_INVALID;
		return;
	}

	out->valid |= LKL_CPU_FATAL_VALID_EXTERNAL;
	out->external_binding = LKL_CPU_FATAL_BINDING_VALID;
	out->external_syscall_active = READ_ONCE(handle->syscall_active);
	if (!out->external_syscall_active)
		return;
	out->valid |= LKL_CPU_FATAL_VALID_SYSCALL;
	out->syscall_number = READ_ONCE(handle->syscall_number);
	for (i = 0; i < ARRAY_SIZE(out->syscall_arguments); i++)
		out->syscall_arguments[i] =
			READ_ONCE(handle->syscall_arguments[i]);
}

static int require_bound(struct lkl_external_task *handle)
{
	struct lkl_task_binding *binding = current_binding();

	if (!binding || binding->external != handle ||
	    handle->owner != lkl_ops->thread_self())
		return -EPERM;
	if (binding->mapping_transaction)
		return -EBUSY;
	return 0;
}

s64 lkl_external_task_alarm(unsigned int seconds)
{
	struct lkl_task_binding *binding;
	struct lkl_external_task *handle;
	s64 ret;

	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	binding = current_binding();
	if (!binding || !binding->external) {
		ret = -EPERM;
		goto out;
	}
	handle = binding->external;
	ret = validate_handle(handle);
	if (ret)
		goto out;
	ret = require_bound(handle);
	if (ret)
		goto out;
	if (handle->state != LKL_EXT_LIVE && handle->state != LKL_EXT_INIT) {
		ret = -ESRCH;
		goto out;
	}
#if BITS_PER_LONG < 64
	/* Preserve x86-64's u32 input contract without the 32-bit alarm clamp. */
	if (seconds > INT_MAX) {
		ret = -EOVERFLOW;
		goto out;
	}
#endif
	switch_to_host_task(handle->task);
#ifdef CONFIG_POSIX_TIMERS
	/* Keep nanosecond old-state rounding inside the atomic kernel operation. */
	ret = lkl_task_alarm(seconds);
#else
	ret = -ENOSYS;
#endif
out:
	lkl_cpu_put();
	return ret;
}

static void init_handle(struct lkl_external_task *handle,
			struct task_struct *task, struct task_struct *parent,
			enum lkl_external_task_state state,
			struct lkl_external_futex_domain *domain)
{
#ifdef CONFIG_LKL_SMP
	unsigned long flags;

#endif
	handle->magic = LKL_EXT_MAGIC;
	handle->state = state;
	handle->task = get_task_struct(task);
	handle->parent = parent ? get_task_struct(parent) : NULL;
	handle->futex_domain = domain;
	INIT_LIST_HEAD(&handle->list);
#ifdef CONFIG_LKL_SMP
	external_registry_lock_irqsave(flags);
	handle->registry_generation = ++external_handle_generation;
	if (unlikely(!handle->registry_generation))
		handle->registry_generation = ++external_handle_generation;
	/* The scheduler may queue a PI change while the native owner runs
	 * without a CPU token.  Its worker carries only this checked identity,
	 * never a native thread pointer which could outlive the endpoint. */
	WRITE_ONCE(task->thread.host_priority_handle, handle);
	WRITE_ONCE(task->thread.host_priority_generation,
		   handle->registry_generation);
	hash_add(external_handle_index, &handle->registry_node, (unsigned long)handle);
	list_add_tail_rcu(&handle->list, &external_tasks);
	external_registry_unlock_irqrestore(flags);
#else
	list_add_tail(&handle->list, &external_tasks);
#endif
}

static struct lkl_external_task *alloc_handle(struct task_struct *task,
					       struct task_struct *parent,
					       enum lkl_external_task_state state)
{
	struct lkl_external_task *handle;
	struct lkl_external_futex_domain *domain;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return NULL;
	domain = kzalloc(sizeof(*domain), GFP_KERNEL);
	if (!domain || lkl_task_stack_get(&handle->stack)) {
		kfree(domain);
		kfree(handle);
		return NULL;
	}
	refcount_set(&domain->references, 1);
	init_handle(handle, task, parent, state, domain);
	return handle;
}

struct task_struct *lkl_ext_user_task_struct(struct lkl_external_task *handle)
{
	if (validate_handle(handle) || require_bound(handle))
		return NULL;
	return handle->task;
}

int lkl_ext_user_bound_mm(struct mm_struct **mm)
{
	struct lkl_task_binding *binding = current_binding();
	int error;

	*mm = NULL;
	if (!binding || !binding->external)
		return 0;
	error = require_bound(binding->external);
	if (error)
		return error;
	*mm = binding->task->mm;
	return 0;
}

struct task_struct *lkl_ext_user_task_struct_unbound(
	struct lkl_external_task *handle)
{
	if (validate_handle(handle))
		return NULL;
	return handle->task;
}
struct completion *lkl_ext_user_prepare_vfork(struct task_struct *task)
{
	struct lkl_external_task *parent;

	if (!task || !current->thread.ext_user_active)
		return NULL;
	parent = current->thread.ext_user_task;
	if (validate_handle(parent) || require_bound(parent) ||
	    parent->ext_user_vfork_pending)
		return NULL;
	init_completion(&parent->ext_user_vfork_done);
	parent->ext_user_vfork_pending = true;
	parent->ext_user_vfork_child = get_task_struct(task);
	return &parent->ext_user_vfork_done;
}

int lkl_ext_user_vfork_complete_cpu_held(struct lkl_external_task *handle)
{
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = require_bound(handle);
	if (ret)
		return ret;
	if (!handle->ext_user_vfork_pending)
		return -EINVAL;
	if (!completion_done(&handle->ext_user_vfork_done))
		return -EAGAIN;
	handle->ext_user_vfork_pending = false;
	if (handle->ext_user_vfork_child) {
		put_task_struct(handle->ext_user_vfork_child);
		handle->ext_user_vfork_child = NULL;
	}
	return 0;
}

/*
 * The CLONE_VFORK parent of an ext_user fork does not sleep inside the clone syscall (kernel_clone defers the wait,
 * lkl_ext_user_prepare_vfork); the host must hold the parent's user code until the child's exec or exit has run the stock
 * complete_vfork_done().  This sleeps (killable, with the CPU lease released by the scheduler) until then and consumes the
 * pending state.  0, -EINVAL (no vfork pending), -EINTR (fatal signal: the caller resumes the parent, which dies).
 */
int lkl_ext_user_vfork_wait(struct lkl_external_task *handle)
{
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(handle);
	if (ret)
		goto out;
	if (!handle->ext_user_vfork_pending) {
		ret = -EINVAL;
		goto out;
	}
	switch_to_host_task(handle->task);
	if (wait_for_completion_killable(&handle->ext_user_vfork_done)) {
		/* As wait_for_vfork_done(): the child must not complete a completion the parent is about to free. */
		struct task_struct *child = handle->ext_user_vfork_child;

		if (child) {
			task_lock(child);
			child->vfork_done = NULL;
			task_unlock(child);
			put_task_struct(child);
			handle->ext_user_vfork_child = NULL;
		}
		handle->ext_user_vfork_pending = false;
		ret = -EINTR;
		goto out;
	}
	/* complete_vfork_done() uses complete(): the wait above consumed the single count, so completion_done() is false now and
	 * lkl_ext_user_vfork_complete_cpu_held() would answer -EAGAIN forever.  The wait IS the completion: consume the state. */
	handle->ext_user_vfork_pending = false;
	if (handle->ext_user_vfork_child) {
		put_task_struct(handle->ext_user_vfork_child);
		handle->ext_user_vfork_child = NULL;
	}
	ret = 0;
out:
	lkl_cpu_put();
	return ret;
}

int lkl_ext_user_vfork_complete(struct lkl_external_task *handle)
{
	int ret;

	if (!handle)
		return -EINVAL;
	ret = lkl_cpu_get();
	if (ret < 0)
		return ret;
	ret = lkl_ext_user_vfork_complete_cpu_held(handle);
	lkl_cpu_put();
	return ret;
}



int lkl_ext_user_adopt_task(struct lkl_external_task *parent,
			    struct task_struct *task, u64 clone_flags,
			    struct lkl_external_task **child_out)
{
	struct lkl_external_futex_domain *domain;
	struct lkl_external_task *child;
	int ret;

	if (!task || !child_out)
		return -EINVAL;
	ret = validate_handle(parent);
	if (ret)
		return ret;
	ret = require_bound(parent);
	if (ret)
		return ret;
	child = kzalloc(sizeof(*child), GFP_KERNEL);
	if (!child)
		return -ENOMEM;
	if (lkl_task_stack_get(&child->stack)) {
		kfree(child);
		return -ENOMEM;
	}
	if (clone_flags & CLONE_VM) {
		domain = parent->futex_domain;
		refcount_inc(&domain->references);
	} else {
		domain = kzalloc(sizeof(*domain), GFP_KERNEL);
		if (!domain) {
			lkl_task_stack_put(child->stack);
			kfree(child);
			return -ENOMEM;
		}
		refcount_set(&domain->references, 1);
	}
	init_handle(child, task, parent->task, LKL_EXT_PREPARED, domain);
	/*
	 * Commit CHILD_SETTID through the authoritative child mm before the
	 * deferred native child starts. schedule_tail() is used for every LKL
	 * host-task switch, so leaving set_child_tid armed would replay the store
	 * after exec into an unrelated mapping at the same virtual address.
	 */
	child->clone_flags = clone_flags & ~LKL_EXT_CLONE_TID;
	if (clone_flags & CLONE_CHILD_SETTID) {
		child->clone_flags |= CLONE_CHILD_SETTID;
		child->child_tid_address =
			(u64)(unsigned long)task->set_child_tid;
		child->tid_registered = true;
	}
	child->ext_user = true;

	*child_out = child;
	return 0;
}

int lkl_ext_user_task_exited(struct lkl_external_task *handle)
{
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = require_bound(handle);
	if (ret)
		return ret;
	if (handle->state != LKL_EXT_LIVE && handle->state != LKL_EXT_INIT &&
	    handle->state != LKL_EXT_EXITING)
		return -EINVAL;
	handle->state = LKL_EXT_EXITED;
	return 0;
}
static void external_vfork_put(struct lkl_external_vfork *vfork)
{
	if (vfork && refcount_dec_and_test(&vfork->references)) {
		put_task_struct(vfork->parent);
		put_task_struct(vfork->child);
		kfree(vfork);
	}
}

#ifdef CONFIG_LKL_SMP
/* A null child takes any pending vfork. */
static struct lkl_external_vfork *
external_vfork_take_child(struct lkl_external_task *handle,
			  const struct task_struct *child)
{
	struct lkl_external_vfork *vfork;
	unsigned long flags;

	external_registry_lock_irqsave(flags);
	vfork = handle->vfork_child;
	if (vfork && (!child || vfork->child == child))
		handle->vfork_child = NULL;
	else
		vfork = NULL;
	external_registry_unlock_irqrestore(flags);
	return vfork;
}
#endif

static void external_vfork_release(struct lkl_external_task *handle)
{
	struct lkl_external_vfork *vfork = handle->vfork_parent;

	if (!vfork)
		return;
	handle->vfork_parent = NULL;
	complete_all(&vfork->done);
	external_vfork_put(vfork);
}

int lkl_external_task_vfork_wait(struct lkl_external_task *handle)
{
	struct lkl_external_vfork *vfork;
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(handle);
	if (ret)
		goto out;
	switch_to_host_task(handle->task);
	vfork = handle->vfork_child;
	if (!vfork) {
		ret = -EINVAL;
		goto out;
	}
	/* Sleep the actual Linux parent. Fatal interruption still returns the
	 * child PID, as kernel_clone does; deliver signals before native resume. */
	ret = wait_for_completion_killable(&vfork->done);
	if (!ret || ret == -ERESTARTSYS)
#ifdef CONFIG_LKL_SMP
		ret = READ_ONCE(vfork->cancelled) ? -ECANCELED : task_pid_nr(vfork->child);
	external_vfork_put(external_vfork_take_child(handle, NULL));
#else
		ret = vfork->cancelled ? -ECANCELED : task_pid_nr(vfork->child);
	handle->vfork_child = NULL;
	external_vfork_put(vfork);
#endif
out:
	lkl_cpu_put();
	return ret;
}

int lkl_external_task_vfork_cancel(struct lkl_external_task *handle)
{
#ifdef CONFIG_LKL_SMP
	struct lkl_external_vfork *vfork = NULL;
	unsigned long flags;
	int ret;

	if (!handle)
		return -EINVAL;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	external_registry_lock_irqsave(flags);
	if (!handle_registered_locked(handle)) {
		ret = -ESRCH;
		goto out_unlock;
	}
	ret = validate_handle(handle);
	if (!ret && handle->vfork_child) {
		vfork = handle->vfork_child;
		WRITE_ONCE(vfork->cancelled, true);
		refcount_inc(&vfork->references);
	}
out_unlock:
	external_registry_unlock_irqrestore(flags);
	if (vfork) {
		complete_all(&vfork->done);
		external_vfork_put(vfork);
	}
	lkl_cpu_put();
	return ret;
#else
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	if (handle->vfork_child) {
		handle->vfork_child->cancelled = true;
		complete_all(&handle->vfork_child->done);
	}
	lkl_cpu_put();
	return 0;
#endif
}

int lkl_external_task_exec_detach(struct lkl_external_task *handle)
{
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(handle);
	if (!ret && handle->vfork_parent && !handle->exec_detach_pending)
		ret = -EINVAL;
	if (!ret) {
		handle->exec_detach_pending = false;
		external_vfork_release(handle);
	}
	lkl_cpu_put();
	return ret;
}

/* The references a lockless registry reader can still be using. */
static void free_handle_memory(struct lkl_external_task *handle)
{
	if (handle->parent)
		put_task_struct(handle->parent);
	put_task_struct(handle->task);
	if (handle->futex_domain &&
	    refcount_dec_and_test(&handle->futex_domain->references))
		kfree(handle->futex_domain);
	kfree(handle->mapping_storage);
	lkl_task_stack_put(handle->stack);
	handle->magic = 0;
	kfree(handle);
}

#ifdef CONFIG_LKL_SMP
static void unlink_handle_locked(struct lkl_external_task *handle)
{
	hash_del(&handle->registry_node);
	list_del_rcu(&handle->list);
}

static void free_handle_rcu(struct rcu_head *rcu)
{
	free_handle_memory(container_of(rcu, struct lkl_external_task, rcu));
}

static void destroy_handle(struct lkl_external_task *handle)
{
	/* The notifier uses the address as an opaque key after lookup. */
	lkl_ops->mutex_lock(external_reap_lock);
	lkl_ops->mutex_unlock(external_reap_lock);
#else
static void free_handle(struct lkl_external_task *handle)
{
	list_del(&handle->list);
#endif
	if (handle->ext_user_vfork_child) {		/* freed while a deferred vfork was still pending: the child must not see a stale completion */
		struct task_struct *vchild = handle->ext_user_vfork_child;

		task_lock(vchild);
		vchild->vfork_done = NULL;
		task_unlock(vchild);
		put_task_struct(vchild);
		handle->ext_user_vfork_child = NULL;
	}
	external_vfork_release(handle);
	external_vfork_put(handle->vfork_child);
	if (handle->executable) {
		allow_write_access(handle->executable);
		external_file_put(handle->executable);
	}
#ifdef CONFIG_LKL_SMP
	/* The native endpoint is already reaped; RCU readers may still retain
	 * its task_struct, but no longer hold its native thread budget. */
	lkl_thread_cap_release(handle->task);
	/*
	 * RCU walks of the registry may still read the handle and its task.
	 * Never sleep a grace period here: a release holds the one control
	 * task, and every bind, attach and reap would queue behind it.
	 */
	call_rcu(&handle->rcu, free_handle_rcu);
#else
	free_handle_memory(handle);
#endif
}

#ifdef CONFIG_LKL_SMP
static void free_handle(struct lkl_external_task *handle)
{
	unsigned long flags;

	external_registry_lock_irqsave(flags);
	unlink_handle_locked(handle);
	external_registry_unlock_irqrestore(flags);
	destroy_handle(handle);
}
#endif

int lkl_external_task_claim_init(struct lkl_external_task **task_out)
{
	struct lkl_external_task *handle;
	struct lkl_task_binding *binding;
#ifdef CONFIG_LKL_SMP
	struct task_struct *task;
#endif
	int ret;

	if (!task_out)
		return -EINVAL;
#ifdef CONFIG_LKL_SMP
	if (smp_load_acquire(&external_mode))
		return -EALREADY;
	if (!host0_lock || current_binding())
		return -EBUSY;

	lkl_ops->mutex_lock(host0_lock);
	if (READ_ONCE(external_mode)) {
		lkl_ops->mutex_unlock(host0_lock);
		return -EALREADY;
	}
	ret = external_cpu_get();
	if (ret < 0) {
		lkl_ops->mutex_unlock(host0_lock);
		return ret;
	}
#else
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	if (external_mode) {
		ret = -EALREADY;
		goto out;
	}
#endif
	if (!task_key || current_binding()) {
		ret = -EBUSY;
		goto out;
	}

	switch_to_host_task(host0);
	handle = alloc_handle(host0, NULL, LKL_EXT_INIT);
	binding = kzalloc(sizeof(*binding), GFP_KERNEL);
	if (!handle || !binding) {
		if (handle)
			free_handle(handle);
		kfree(binding);
		ret = -ENOMEM;
		goto out;
	}
	/*
	 * Reserve and initialize a private kernel management endpoint before PID 1
	 * can acquire an application mm, image root, descriptors or pending
	 * signals.  PF_KTHREAD keeps the endpoint out of userspace shutdown signal
	 * and wait sweeps; a late clone could inherit PID 1's terminal state.
	 */
#ifdef CONFIG_LKL_SMP
	/*
	 * The shared control task is not the private HALT task handed
	 * to PID 1. Stage it once in case the next allocation fails.
	 */
	if (!control_host) {
		ret = create_host_task(&task, true, 0, true);
		if (ret) {
			free_handle(handle);
			kfree(binding);
			goto out;
		}
		switch_to_host_task(task);
		switch_to_host_task(host0);
		control_host = task;
	}
#endif
#ifdef CONFIG_LKL_SMP
	ret = create_host_task(&task, true, 0, true);
#else
	ret = create_host_task(&halt_host, true, 0, true);
#endif
	if (ret) {
		free_handle(handle);
		kfree(binding);
		goto out;
	}
#ifdef CONFIG_LKL_SMP
	switch_to_host_task(task);
#else
	switch_to_host_task(halt_host);
#endif
	switch_to_host_task(host0);
#ifdef CONFIG_LKL_SMP
	WRITE_ONCE(halt_host, task);
#endif

#ifdef CONFIG_LKL_SMP
	write_lock_irq(&tasklist_lock);
#endif
	init_pid_ns.child_reaper = host0;
#ifdef CONFIG_LKL_SMP
	write_unlock_irq(&tasklist_lock);
#endif
	kernel_sigaction(SIGCHLD, SIG_DFL);
#ifdef CONFIG_LKL_SMP
	WRITE_ONCE(handle->owner, lkl_ops->thread_self());
#else
	handle->owner = lkl_ops->thread_self();
#endif
	binding->task = host0;
	binding->external = handle;
	lkl_ops->tls_set(task_key, binding);
#ifdef CONFIG_LKL_SMP
	smp_store_release(&external_mode, true);
	lkl_sched_start_native_load();
#else
	external_mode = true;
#endif
	*task_out = handle;
	ret = 0;
out:
#ifdef CONFIG_LKL_SMP
	if (ret < 0)
		lkl_sched_park(host0);
	lkl_ops->mutex_unlock(host0_lock);
#endif
	lkl_cpu_put();
	return ret;
}

static int external_task_bind_cpu_held(
	struct lkl_external_task *handle,
#ifdef CONFIG_LKL_SMP
	struct lkl_external_task_bind_diagnostic *diagnostic, bool orphan)
#else
	struct lkl_external_task_bind_diagnostic *diagnostic)
#endif
{
	struct lkl_task_binding *binding;
	lkl_thread_t caller = lkl_ops->thread_self();
#ifdef CONFIG_LKL_SMP
	unsigned long flags;
	lkl_thread_t previous_owner;
#endif
	int ret;

	if (diagnostic)
		*diagnostic = (struct lkl_external_task_bind_diagnostic) {
			.handle = (unsigned long)handle,
			.caller_thread = caller,
			.state = -1,
		};
	if (!handle) {
		if (diagnostic)
			diagnostic->reason = LKL_EXTERNAL_BIND_NULL_HANDLE;
		return -EINVAL;
	}
#ifdef CONFIG_LKL_SMP
	external_registry_lock_irqsave(flags);
	if (!handle_registered_locked(handle)) {
		external_registry_unlock_irqrestore(flags);
		if (diagnostic)
			diagnostic->reason = LKL_EXTERNAL_BIND_BAD_MAGIC;
		return -ESRCH;
	}
#endif
	if (diagnostic)
		diagnostic->magic = handle->magic;
	if (handle->magic != LKL_EXT_MAGIC) {
		if (diagnostic)
			diagnostic->reason = LKL_EXTERNAL_BIND_BAD_MAGIC;
#ifdef CONFIG_LKL_SMP
		external_registry_unlock_irqrestore(flags);
#endif
		return -EINVAL;
	}
	if (diagnostic)
		diagnostic->task_present = handle->task != NULL;
	if (!handle->task) {
		if (diagnostic)
			diagnostic->reason = LKL_EXTERNAL_BIND_NULL_TASK;
#ifdef CONFIG_LKL_SMP
		external_registry_unlock_irqrestore(flags);
#endif
		return -EINVAL;
	}
	if (diagnostic) {
		diagnostic->state = handle->state;
		diagnostic->owner_thread = handle->owner;
		diagnostic->task_exit_state = READ_ONCE(handle->task->exit_state);
	}

	binding = current_binding();
	if (diagnostic && binding)
		diagnostic->caller_bound_handle = (unsigned long)binding->external;
#ifdef CONFIG_LKL_SMP
	if (!READ_ONCE(external_mode)) {
#else
	if (!external_mode) {
#endif
		ret = -EBUSY;
		if (diagnostic)
			diagnostic->reason = LKL_EXTERNAL_BIND_EXTERNAL_MODE;
		goto out;
	}
	if (binding) {
		ret = -EBUSY;
		if (diagnostic)
			diagnostic->reason = LKL_EXTERNAL_BIND_CALLER_BOUND;
		goto out;
	}
#ifdef CONFIG_LKL_SMP
	previous_owner = handle->owner;
	if (previous_owner && !orphan) {
#else
	if (handle->owner) {
#endif
		ret = -EBUSY;
		if (diagnostic)
			diagnostic->reason = LKL_EXTERNAL_BIND_HANDLE_OWNED;
		goto out;
	}
	if (handle->state != LKL_EXT_LIVE && handle->state != LKL_EXT_INIT &&
	    !(handle->state == LKL_EXT_PREPARED && handle->ext_user)) {
		ret = handle->state == LKL_EXT_EXITED ||
		      handle->state == LKL_EXT_REAPED ? -ESRCH : -EBUSY;
		if (diagnostic)
			diagnostic->reason = LKL_EXTERNAL_BIND_HANDLE_STATE;
		goto out;
	}
	if (READ_ONCE(handle->task->exit_state)) {
		ret = -ESRCH;
		if (diagnostic)
			diagnostic->reason = LKL_EXTERNAL_BIND_TASK_EXITED;
		goto out;
	}
#ifdef CONFIG_LKL_SMP
	/* Reserve before dropping the lock: allocation and binding can sleep. */
	WRITE_ONCE(handle->owner, caller);
	external_registry_unlock_irqrestore(flags);
	if (orphan && !handle->ext_user) {
		bool managed;

		task_lock(handle->task);
		managed = handle->task->mm && handle->task->mm->context.ext_user;
		task_unlock(handle->task);
		if (!managed) {
			ret = -EOPNOTSUPP;
			goto undo_owner;
		}
	}
	binding = &handle->ext_user_binding;
	memset(binding, 0, sizeof(*binding));
#else
	if (handle->ext_user) {
		binding = &handle->ext_user_binding;
		memset(binding, 0, sizeof(*binding));
	} else {
		binding = kzalloc(sizeof(*binding), GFP_KERNEL);
		if (!binding) {
			ret = -ENOMEM;
			if (diagnostic)
				diagnostic->reason = LKL_EXTERNAL_BIND_ALLOC;
			goto out;
		}
	}
	handle->owner = caller;
#endif
	binding->task = handle->task;
	binding->external = handle;
	lkl_ops->tls_set(task_key, binding);
	/* A forked/cloned task inherits the parent's affinity mask (dup_task_struct copies it) but its native thread is created from the core's kproc with the
	 * kproc's cpuset: confine it now, or getaffinity reports a mask the thread does not obey. */
#ifndef CONFIG_LKL_SMP
	if (READ_ONCE(handle->task->thread.vcpu_mask))
		(void)lkl_vcpu_apply_affinity(handle->task, handle->task->thread.vcpu_mask & lkl_vcpu_all_mask());
#endif
	/*
	 * A TASK_NEW child runs schedule_tail() during this first switch.
	 * Its CHILD_SETTID store already targets the authoritative Linux mm.
	 */
	handle->task->thread.ext_user_task = handle;
	handle->task->thread.ext_user_active = true;
	switch_to_host_task(handle->task);
#ifdef CONFIG_LKL_SMP
	if (READ_ONCE(handle->task->thread.vcpu_mask))
		(void)lkl_vcpu_apply_affinity(handle->task, handle->task->thread.vcpu_mask & lkl_vcpu_all_mask());
#endif
	handle->task->thread.ext_user_active = false;
	handle->task->thread.ext_user_task = NULL;
#ifdef CONFIG_LKL_SMP
	/* A queued PI change may have preceded endpoint publication: apply
	 * the child's own class now, before its first native user return. */
	lkl_sched_host_priority_apply(handle->task);
	if (diagnostic) {
		diagnostic->state = READ_ONCE(handle->state);
		diagnostic->owner_thread = caller;
		diagnostic->task_exit_state = READ_ONCE(handle->task->exit_state);
	}
	return 0;

undo_owner:
	external_registry_lock_irqsave(flags);
	WRITE_ONCE(handle->owner, previous_owner);
#else
	ret = 0;
#endif
out:
	if (diagnostic) {
		diagnostic->state = handle->state;
		diagnostic->owner_thread = handle->owner;
		diagnostic->task_exit_state = READ_ONCE(handle->task->exit_state);
	}
#ifdef CONFIG_LKL_SMP
	external_registry_unlock_irqrestore(flags);
#endif
	return ret;
}

static int external_task_bind(
	struct lkl_external_task *handle,
	struct lkl_external_task_bind_diagnostic *diagnostic,
	bool wait_for_cpu)
{
#ifdef CONFIG_LKL_SMP
	/*
	 * This native thread is about to bind its own endpoint.  Until that
	 * scheduler switch completes it can run on the idle carrier; no Linux
	 * work here needs the global control task.  In particular, waiting for
	 * the child to be scheduled must not reserve control for other hosts.
	 */
	int ret = wait_for_cpu ? external_cpu_got(lkl_cpu_get_borrowed()) :
				lkl_cpu_try_get_borrowed();

	if (!wait_for_cpu && ret == 0)
		ret = -EAGAIN;
#else
	int ret = wait_for_cpu ? external_cpu_get() : external_cpu_try_get();
#endif

	if (ret < 0) {
		if (diagnostic)
			*diagnostic = (struct lkl_external_task_bind_diagnostic) {
				.handle = (unsigned long)handle,
				.caller_thread = lkl_ops->thread_self(),
				.state = -1,
				.reason = LKL_EXTERNAL_BIND_CPU,
			};
		return ret;
	}
#ifdef CONFIG_LKL_SMP
	ret = external_task_bind_cpu_held(handle, diagnostic, false);
#else
	ret = external_task_bind_cpu_held(handle, diagnostic);
#endif
	lkl_cpu_put();
	return ret;
}

int lkl_external_task_bind(struct lkl_external_task *handle)
{
	return external_task_bind(handle, NULL, true);
}

int lkl_external_task_try_bind(struct lkl_external_task *handle)
{
	return external_task_bind(handle, NULL, false);
}

int lkl_external_task_bind_diagnostic(
	struct lkl_external_task *handle,
	struct lkl_external_task_bind_diagnostic *diagnostic)
{
	if (!diagnostic)
		return -EINVAL;
	return external_task_bind(handle, diagnostic, true);
}


static int external_task_unbind_cpu_held(struct lkl_external_task *handle)
{
	struct lkl_task_binding *binding;
#ifdef CONFIG_LKL_SMP
	unsigned long flags;
	bool embedded;
#endif
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	binding = current_binding();
	if (!binding || binding->external != handle ||
	    handle->owner != lkl_ops->thread_self()) {
		ret = -EPERM;
		goto out;
	}
	if (binding->mapping_transaction) {
		ret = -EBUSY;
		goto out;
	}
	lkl_ops->tls_set(task_key, NULL);
#ifdef CONFIG_LKL_SMP
	embedded = binding == &handle->ext_user_binding;
	external_registry_lock_irqsave(flags);
	WRITE_ONCE(handle->owner, 0);
	external_registry_unlock_irqrestore(flags);
	if (!embedded)
#else
	handle->owner = 0;
	if (binding != &handle->ext_user_binding)
#endif
		kfree(binding);
	ret = 0;
out:
	return ret;
}

int lkl_external_task_unbind(struct lkl_external_task *handle)
{
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = external_task_unbind_cpu_held(handle);
	lkl_cpu_put();
	return ret;
}

/* No nested CPU holds: a blocking guest syscall may yield this sole lease. */
long lkl_ext_user_syscall_fused(struct lkl_external_task *handle,
			       struct lkl_ext_user_regs *regs,
			       const struct lkl_ext_user_xstate *xstate_in,
			       struct lkl_ext_user_xstate *xstate_out,
			       struct lkl_ext_user_signal_events *signals,
			       int *projection_pending, int *bind_result)
{
	long action;
	int ret;
	u64 enter, acquired, released = 0;

	if (!handle || !regs || !xstate_in || !xstate_out || !signals ||
	    !projection_pending || !bind_result)
		return -EINVAL;
	*projection_pending = 0;
	*bind_result = 0;
#ifndef CONFIG_LKL_SMP
	ret = validate_handle(handle);
	if (ret)
		return ret;
#endif
	enter = lkl_cpu_acct_tsc();
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	lkl_cpu_acct_hint(LKL_CPU_ACCT_HOLD_SYSCALL);
	acquired = lkl_cpu_acct_acquired_tsc();
	if (lkl_cpu_acct_route_nr(regs->rax))
		lkl_cpu_acct_ph_add_aux(LKL_CPU_ACCT_PH_RT_LEASE_WAIT,
					acquired - enter, 0, regs->rax);
#ifdef CONFIG_LKL_SMP
	ret = external_task_bind_cpu_held(handle, NULL, false);
#else
	ret = external_task_bind_cpu_held(handle, NULL);
#endif
	if (ret) {
		*bind_result = ret;
		action = ret;
#ifdef CONFIG_LKL_SMP
		goto out_cpu;
#else
		goto out;
#endif
	}
	action = lkl_ext_user_stop_cpu_held(handle, regs, NULL, xstate_in,
					     xstate_out, signals);
	if (action == LKL_EXT_USER_RESUME) {
		ret = lkl_ext_user_projection_pending(handle);
		if (ret < 0)
			action = ret;
		else
			*projection_pending = ret;
	}
#ifndef CONFIG_LKL_SMP
	ret = external_task_unbind_cpu_held(handle);
	if (ret && action >= 0)
		action = ret;
#endif
	released = lkl_cpu_acct_tsc();
	lkl_cpu_acct_steps_commit(handle->acct_step, released);
#ifndef CONFIG_LKL_SMP
out:
	if (!released)
		released = lkl_cpu_acct_tsc();
#endif
	handle->acct_stamps.enter_tsc = enter;
	handle->acct_stamps.acquired_tsc = acquired;
	handle->acct_stamps.released_tsc = released;
#ifdef CONFIG_LKL_SMP
	ret = external_task_unbind_cpu_held(handle);
	if (ret && action >= 0)
		action = ret;
out_cpu:
#endif
	lkl_cpu_put();
	return action;
}

struct lkl_ext_acct_stamps *lkl_external_task_acct_slot(
	struct lkl_external_task *handle)
{
	if (!handle || handle->magic != LKL_EXT_MAGIC)
		return NULL;
	return &handle->acct_stamps;
}

/*
 * LEASE-FREE (plain loads/stores only; see docs/KERNEL_LKL_KPI.md): where is this task's current entry?  1 = waiting in lkl_cpu_get(), 2 = holds the lease and binds
 * (switch_to_host_task), 3 = in the body (it may sleep inside Linux with the lease released), 4 = the last entry is over / never entered, 0 = unknown handle.  *since = the tsc
 * the phase started.  Written by the task's own host thread (begin/end of the entry), read by the core's endpoint probe (ps5: ept stuck).
 */
void lkl_external_task_phase_set(struct lkl_external_task *handle, u32 phase, u64 tsc)
{
	if (!handle || READ_ONCE(handle->magic) != LKL_EXT_MAGIC)
		return;
	WRITE_ONCE(handle->ept_phase_tsc, tsc);
	WRITE_ONCE(handle->ept_phase, phase);
}

int lkl_external_task_phase(struct lkl_external_task *handle, u64 *since)
{
	if (!handle || READ_ONCE(handle->magic) != LKL_EXT_MAGIC)
		return 0;
	if (since)
		*since = READ_ONCE(handle->ept_phase_tsc);
	return READ_ONCE(handle->ept_phase) ?: 4;
}

void lkl_sclat_save(struct lkl_external_task *handle, const u64 *step, bool sclat)
{
	unsigned int i;

	for (i = 0; i < LKL_CPU_ACCT_STEP_STAMPS; i++)
		handle->sclat_step[i] = step[i];
	handle->sclat_is = sclat;
	WRITE_ONCE(handle->sclat_valid, false);
	handle->sclat_saved = true;
}

void lkl_sclat_done(struct lkl_external_task *handle, u64 held_ns)
{
	if (!handle->sclat_saved)
		return;
	handle->sclat_saved = false;
	handle->sclat_held_ns = held_ns;
	WRITE_ONCE(handle->sclat_valid, true);
}

int lkl_external_task_sclat_get(struct lkl_external_task *handle, u64 *out)
{
	unsigned int i;

	if (!handle || !out || handle->magic != LKL_EXT_MAGIC || !READ_ONCE(handle->sclat_valid))
		return 0;
	for (i = 0; i < LKL_CPU_ACCT_STEP_STAMPS; i++)
		out[i] = handle->sclat_step[i];
	out[6] = handle->sclat_held_ns;
	out[7] = handle->sclat_is;
	WRITE_ONCE(handle->sclat_valid, false);
	return 1;
}

#ifdef CONFIG_LKL_PROFILING
u64 *lkl_external_task_acct_steps_slot(struct lkl_external_task *handle)
{
	if (!handle || handle->magic != LKL_EXT_MAGIC)
		return NULL;
	return handle->acct_step;
}

struct lkl_sysprof_pending *lkl_external_task_sysprof_slot(struct lkl_external_task *handle)
{
	if (!handle || handle->magic != LKL_EXT_MAGIC)
		return NULL;
	return &handle->sysprof;
}
#endif

/*
 * TSC stamps of the last fused syscall or fault/resume entry made through
 * the handle: entry of the host call, lease held, lease about to be
 * released.  The caller reads them after that entry returned; nothing else
 * writes them in between.
 */
#ifdef CONFIG_LKL_SMP
static struct {
	u64 user;
	u64 nice;
} lkl_native_cpustat[LKL_VCPU_MAX];

void lkl_cputime_native_cpu(unsigned int cpu, u64 *user, u64 *nice)
{
	*user += __atomic_load_n(&lkl_native_cpustat[cpu].user, __ATOMIC_RELAXED);
	*nice += __atomic_load_n(&lkl_native_cpustat[cpu].nice, __ATOMIC_RELAXED);
}
#endif

/* The host notes both charges without a Linux CPU lease. The task charge
 * is drained at the next guest entry or sample.
 */
void lkl_external_task_note_user_ns(struct lkl_external_task *handle, u64 ns, unsigned int cpu)
{
	if (!handle || !ns)
		return;
#ifdef CONFIG_LKL_SMP
	/* Independent of the token that later accounts this delta to the task. */
	__atomic_fetch_add(task_nice(handle->task) > 0 ?
			   &lkl_native_cpustat[cpu].nice : &lkl_native_cpustat[cpu].user,
			   ns, __ATOMIC_RELAXED);
#endif
	__atomic_fetch_add(&handle->user_ns_pending, ns, __ATOMIC_RELAXED);
}

u64 lkl_external_task_take_user_ns(struct lkl_external_task *handle)
{
	return handle ? __atomic_exchange_n(&handle->user_ns_pending, 0, __ATOMIC_RELAXED) : 0;
}

/* Lease-free: the calling endpoint's own task, between its entries (the core's wait recorder, `ps5: wrec m vmig=`). */
unsigned int lkl_external_task_vcpu(struct lkl_external_task *handle)
{
	return handle && READ_ONCE(handle->magic) == LKL_EXT_MAGIC ? task_cpu(handle->task) : 0;
}

/*
 * ---- raw time fast path admission (core/vec/vec_fast.c) ----------------------------------------------------
 *
 * Runs on the endpoint's own thread while its task is in user mode (not bound, no lease, no scheduler involvement).  Everything
 * read here is either written only by the task itself (nsproxy, seccomp mode on self) or a flag word other CPUs set atomically
 * (thread_info flags); a concurrent writer is ordered before or after the syscall, and fast_recheck (after the clock was read)
 * is the point where that order is decided.  Conservative by construction: any flag that makes the ordinary entry do something
 * extra refuses.  The mirror of core/include/lkl_vdso_abi.h is asserted here against the real vvar structures.
 */
#ifdef CONFIG_GENERIC_ENTRY
#error "raw time fast path: syscall user dispatch (SUD) is active with GENERIC_ENTRY; fast_task_quiet must refuse when it is enabled"
#endif

static bool lkl_fast_task_quiet(struct lkl_external_task *handle, struct task_struct *task)
{
	const unsigned long work = _TIF_SYSCALL_TRACE | _TIF_SECCOMP | _TIF_SYSCALL_TRACEPOINT | _TIF_SIGPENDING |
				   _TIF_NOTIFY_SIGNAL | _TIF_NOTIFY_RESUME | _TIF_NEED_RESCHED | _TIF_RESTORE_SIGMASK;

	if (READ_ONCE(handle->state) != LKL_EXT_LIVE)
		return false;
	if (READ_ONCE(task->exit_state) || (READ_ONCE(task->flags) & PF_EXITING))
		return false;
	if (READ_ONCE(task_thread_info(task)->flags) & work)
		return false;
	if (READ_ONCE(task->ptrace) || READ_ONCE(task->seccomp.mode) != SECCOMP_MODE_DISABLED)
		return false;
#ifdef CONFIG_AUDITSYSCALL		/* task_struct.audit_context exists only with syscall auditing (CONFIG_AUDIT alone has none) */
	if (READ_ONCE(task->audit_context))
		return false;
#endif
	if (READ_ONCE(task->jobctl) & JOBCTL_PENDING_MASK)
		return false;
	if (READ_ONCE(task->task_works) || READ_ONCE(task->thread.lifecycle_pending))
		return false;
	if (READ_ONCE(handle->signal_stopped) || READ_ONCE(handle->wait_cancel_pending))
		return false;
	return true;
}

int lkl_external_task_fast_bind(struct lkl_external_task *handle, struct lkl_fast_bind *out)
{
	struct task_struct *task;
	struct nsproxy *nsp;
	const struct vdso_data *real;

	BUILD_BUG_ON(sizeof(struct vdso_data) != 272);
	BUILD_BUG_ON(offsetof(struct vdso_data, clock_mode) != 4 || offsetof(struct vdso_data, cycle_last) != 8 ||
		     offsetof(struct vdso_data, mask) != 16 || offsetof(struct vdso_data, mult) != 24 ||
		     offsetof(struct vdso_data, shift) != 28 || offsetof(struct vdso_data, basetime) != 32 ||
		     offsetof(struct vdso_data, tz_minuteswest) != 224 || offsetof(struct vdso_data, hrtimer_res) != 232 ||
		     offsetof(struct vdso_data, arch_data) != 240 ||
		     offsetof(struct arch_vdso_data, tsc_mult) != 16 || offsetof(struct arch_vdso_data, cpu) != 24 ||
		     VDSO_BASES != 12 || CS_BASES != 2 || VDSO_CLOCKMODE_LKL_TSC != 1 || VDSO_CLOCKMODE_TIMENS != 0x7fffffff);
	if (!handle || !out || validate_handle(handle))
		return -EINVAL;
	task = handle->task;
	if (!lkl_fast_task_quiet(handle, task))
		return -EAGAIN;
	real = READ_ONCE(lkl_vdso_data);
	nsp = READ_ONCE(task->nsproxy);
	if (!real || !nsp)
		return -EAGAIN;
	out->real = real;
	out->vd = real;
#ifdef CONFIG_TIME_NS
	{
		/* find_timens_vvar_page(): the page a task of a non-initial time namespace sees at vvar page 0. */
		struct time_namespace *tns = READ_ONCE(nsp->time_ns);
		struct page *page = tns ? READ_ONCE(tns->vvar_page) : NULL;

		if (page)
			out->vd = arch_get_vdso_data(page_address(page));
	}
#endif
	out->low_res_nsec = LOW_RES_NSEC;
	out->pad = 0;
	return 0;
}

int lkl_external_task_fast_recheck(struct lkl_external_task *handle)
{
	if (!handle || validate_handle(handle) || !lkl_fast_task_quiet(handle, handle->task))
		return -EAGAIN;
	return 0;
}

/*
 * ---- identity fast path (core/vec/vec_fast.c, protocol: ident_gate.h) ------------------------------------------------------------
 *
 * lkl_external_task_fast_ident(): the whole attempt for one identity syscall, lease-free, on the endpoint's own thread.  Order:
 * quiet (policy / return work, the same predicate as the time table) -> no uncharged native user time (the ordinary entry charges
 * it into utime/sum_exec_runtime before returning; a hit must not defer that) -> gate load + snapshot read (THE linearization point,
 * ident_gate.h) -> quiet again.  Every refusal leaves everything untouched; the refused task is marked `want` so its next final lease
 * release publishes a fresh snapshot.
 */
void lkl_external_ident_enable(int on)
{
#ifndef CONFIG_LKL_SMP
	WRITE_ONCE(lkl_ident_on, on != 0);
#endif
}

int lkl_external_task_fast_ident(struct lkl_external_task *handle, u32 nr, u64 *ret)
{
#ifdef CONFIG_LKL_SMP
	return LKL_FAST_IDENT_POLICY;
#else
	unsigned int val;
	int idx = lkl_ident_index(nr), r;

	if (idx < 0 || !handle || validate_handle(handle) || !READ_ONCE(lkl_ident_on))
		return LKL_FAST_IDENT_POLICY;
	if (!lkl_fast_task_quiet(handle, handle->task))
		return LKL_FAST_IDENT_POLICY;
	if (READ_ONCE(handle->user_ns_pending)) {
		WRITE_ONCE(handle->ident.want, 1);	/* the refusal's own entry charges it; publish then */
		return LKL_FAST_IDENT_ACCT;
	}
	r = lkl_ident_read(&lkl_ident_gate, &handle->ident, idx, &val);
	if (r != LKL_IDENT_OK)
		return r == LKL_IDENT_BUSY ? LKL_FAST_IDENT_BUSY : LKL_FAST_IDENT_STALE;
	if (!lkl_fast_task_quiet(handle, handle->task))
		return LKL_FAST_IDENT_POLICY;
	*ret = val;
	return LKL_FAST_IDENT_OK;
#endif
}

/* Keep off-token call chains out of instrumented builds unless qualified. */
#if defined(CONFIG_FUTEX) && defined(CONFIG_MMU) && !defined(CONFIG_FAIL_FUTEX) && \
    !defined(CONFIG_KASAN) && !defined(CONFIG_KCSAN) && !defined(CONFIG_KCOV) && \
    !defined(CONFIG_UBSAN) && !defined(CONFIG_FUNCTION_TRACER) && !defined(CONFIG_GCOV_KERNEL)
#define LKL_FUTEX_FAST_SUPPORTED 1
extern bool lkl_futex_waiters_zero(struct mm_struct *mm, unsigned long uaddr);
static int lkl_futex_fast_on;

static bool lkl_fast_futex_accounting_due(struct lkl_external_task *handle,
					  struct task_struct *task)
{
	if (READ_ONCE(handle->user_ns_pending))
		return true;
#ifdef CONFIG_LKL_SMP
	return lkl_native_time_due(task);
#else
	return false;
#endif
}
#endif

/* BOOT validation and shutdown can call these before/after Linux owns a CPU. */
int notrace __no_profile __no_kcsan __no_sanitize_coverage
lkl_external_futex_fast_supported(void)
{
	return IS_ENABLED(LKL_FUTEX_FAST_SUPPORTED);
}

void notrace __no_profile __no_kcsan __no_sanitize_coverage
lkl_external_futex_fast_enable(int on)
{
#ifdef LKL_FUTEX_FAST_SUPPORTED
	WRITE_ONCE(lkl_futex_fast_on, on != 0);
#endif
}

#ifdef LKL_FUTEX_FAST_SUPPORTED
/*
 * The gates both lease-free futex answers share (a wake of an empty bucket, and the -EAGAIN of a wait whose word the caller reads itself): the knob, the bound owner, native/Linux quiet, no
 * uncharged native time, an aligned word inside the guest address limit and a task with an mm.  @probe: also require that the word's hash bucket has no waiter (the wake).
 */
static int lkl_fast_futex_leaf(struct lkl_external_task *handle, unsigned long uaddr, bool probe)
{
	struct task_struct *task;
	struct mm_struct *mm;

	/*
	 * Match native TLS before reading through the candidate. Only the
	 * bound owner keeps the live task, its stack and its current mm pinned.
	 */
	if (!READ_ONCE(lkl_futex_fast_on) || !handle || require_bound(handle) ||
	    validate_handle(handle))
		return LKL_FAST_FUTEX_POLICY;
	task = handle->task;
	if (!lkl_fast_task_quiet(handle, task))
		return LKL_FAST_FUTEX_POLICY;
	if (lkl_fast_futex_accounting_due(handle, task))
		return LKL_FAST_FUTEX_ACCT;
	if ((uaddr & (sizeof(u32) - 1)) ||
	    !lkl_ext_user_addr_limit_ok(uaddr, sizeof(u32), lkl_ext_user_task_size_of(task)))
		return LKL_FAST_FUTEX_ARGS;
	mm = READ_ONCE(task->mm);	/* exec/exit may change it between attempts */
	if (!mm)
		return LKL_FAST_FUTEX_POLICY;
	if (probe && !lkl_futex_waiters_zero(mm, uaddr))
		return LKL_FAST_FUTEX_NONEMPTY;
	if (!lkl_fast_task_quiet(handle, task))
		return LKL_FAST_FUTEX_POLICY;
	if (lkl_fast_futex_accounting_due(handle, task))
		return LKL_FAST_FUTEX_ACCT;
	return LKL_FAST_FUTEX_OK;
}
#endif

int lkl_external_task_fast_futex_wake(struct lkl_external_task *handle, unsigned long uaddr, u64 *ret)
{
#ifdef LKL_FUTEX_FAST_SUPPORTED
	int rc = lkl_fast_futex_leaf(handle, uaddr, true);

	if (rc == LKL_FAST_FUTEX_OK)
		*ret = 0;
	return rc;
#else
	return LKL_FAST_FUTEX_POLICY;
#endif
}

/*
 * The admission of a lease-free private FUTEX_WAIT / FUTEX_WAIT_BITSET without timeout: the same gates as the wake, no bucket probe.  The caller (core/vec/vec_fast.c) then reads the word with
 * the task's own copyin and answers -EAGAIN when it differs from the expected value, which is exactly what futex_wait_setup() answers after queueing: nothing is queued, nothing sleeps, no
 * wake can be lost (a wake after the change finds no waiter and the caller is told the word already changed).  Equal words, faults, timeouts and every other case take the ordinary entry.
 */
int lkl_external_task_fast_futex_wait(struct lkl_external_task *handle, unsigned long uaddr)
{
#ifdef LKL_FUTEX_FAST_SUPPORTED
	return lkl_fast_futex_leaf(handle, uaddr, false);
#else
	return LKL_FAST_FUTEX_POLICY;
#endif
}

/*
 * The admission of a lease-free sched_yield (core/vec/vec_fast.c fast_yield answers 0): the futex tables' gates (knob, bound owner, native/Linux quiet, no uncharged native time) and, SMP only,
 * a task that is not SCHED_DEADLINE (yield_task_dl sleeps to the next period even when alone) for which a lease get would take a free CPU slot whose runqueue has nothing runnable but the idle
 * carrier (lkl_cpu_slot_free_quiet): the entry this call replaces would bind there as the only runnable task, where do_sched_yield() changes nothing (yield_task_fair / requeue_task_rt return,
 * schedule() picks the same task) and the call returns 0.  Parked endpoints are not on a runqueue in SMP.  A task becoming runnable right after the read is ordered after the call.  BUSY = no such slot
 * (every token held or a kernel context runnable): the ordinary entry waits for a token and yields to whatever is runnable there.
 */
int lkl_external_task_fast_yield(struct lkl_external_task *handle)
{
#if defined(LKL_FUTEX_FAST_SUPPORTED) && defined(CONFIG_LKL_SMP)
	struct task_struct *task;

	if (!READ_ONCE(lkl_futex_fast_on) || !handle || require_bound(handle) ||
	    validate_handle(handle))
		return LKL_FAST_FUTEX_POLICY;
	task = handle->task;
	if (!lkl_fast_task_quiet(handle, task))
		return LKL_FAST_FUTEX_POLICY;
	if (lkl_fast_futex_accounting_due(handle, task))
		return LKL_FAST_FUTEX_ACCT;
	if (READ_ONCE(task->policy) == SCHED_DEADLINE)
		return LKL_FAST_FUTEX_POLICY;
	if (!lkl_cpu_slot_free_quiet())
		return LKL_FAST_FUTEX_BUSY;
	if (!lkl_fast_task_quiet(handle, task))
		return LKL_FAST_FUTEX_POLICY;
	if (lkl_fast_futex_accounting_due(handle, task))
		return LKL_FAST_FUTEX_ACCT;
	return LKL_FAST_FUTEX_OK;
#else
	return LKL_FAST_FUTEX_POLICY;
#endif
}

/* Called under the lease by lkl_ext_user_end_cpu_held (task == current): ask for a publication at the final release if the task wants one. */
void lkl_external_ident_note_end(struct lkl_external_task *handle, struct task_struct *task)
{
#ifndef CONFIG_LKL_SMP
	if (task == current && READ_ONCE(lkl_ident_on) && READ_ONCE(handle->ident.want))
		task->thread.ident_handle = handle;
	else
		task->thread.ident_handle = NULL;
#endif
}

void lkl_external_ident_note_begin(struct task_struct *task)
{
#ifndef CONFIG_LKL_SMP
	task->thread.ident_handle = NULL;
#endif
}

/* The final release of a lease hold that opened an interval (cpu_lease.inc, under cpu.lock, after all Linux code of the hold). */
void lkl_ident_publish_final(void)
{
#ifndef CONFIG_LKL_SMP
	struct lkl_external_task *handle = current->thread.ident_handle;
	u32 v[LKL_IDENT_N];

	if (!handle)
		return;
	current->thread.ident_handle = NULL;
	if (handle->task != current || current->exit_state || (current->flags & PF_EXITING))
		return;
	if (!lkl_ext_ident_compute(v))
		return;
	lkl_ident_publish(&handle->ident, lkl_ident_gate_stamp(&lkl_ident_gate), v);
#endif
}

/*
 * The stack of the thread that will run the task: once, for the one that creates
 * the thread and so holds the handle.  Needs no lease.  NULL: already taken.
 */
struct lkl_task_stack *lkl_external_task_take_stack(struct lkl_external_task *handle)
{
	return __atomic_exchange_n(&handle->stack, NULL, __ATOMIC_ACQ_REL);
}

int lkl_external_task_acct_stamps(struct lkl_external_task *handle,
				  struct lkl_ext_acct_stamps *out)
{
	if (!out || !handle || handle->magic != LKL_EXT_MAGIC)
		return -EINVAL;
	*out = handle->acct_stamps;
	return 0;
}

int lkl_sched_profile_snapshot(struct lkl_sched_profile *profile)
{
	if (!profile)
		return -EINVAL;
	if (!lkl_ops->sched_profile_snapshot ||
	    lkl_ops->sched_profile_snapshot(profile))
		return -EOPNOTSUPP;
	return 0;
}

#ifdef CONFIG_LKL_SMP
static int external_task_get_identity(struct lkl_external_task *handle, u64 generation,
				      struct lkl_external_task_identity *identity)
{
	struct task_struct *task = NULL;
	unsigned long flags;
	int ret;

	if (!handle || !identity)
		return -EINVAL;
	/* The registry check prevents address reuse, and RCU keeps a removed
	 * handle's task reference alive until the identity copy completes. No
	 * final put_task_struct or sleepable task context is needed here. */
	ret = external_cpu_got(lkl_cpu_get_borrowed());
	if (ret < 0)
		return ret;
	rcu_read_lock();
	external_registry_lock_irqsave(flags);
	if (handle_registered_locked(handle) && !validate_handle(handle) &&
	    (!generation || handle->registry_generation == generation))
		task = handle->task;
	external_registry_unlock_irqrestore(flags);
	if (!task) {
		ret = -ESRCH;
		goto out;
	}
	identity->pid = task_tgid_nr(task);
	identity->tid = task_pid_nr(task);
	identity->parent_pid = task_ppid_nr(task);
	identity->thread_group_id = task_tgid_nr(task);
	identity->ns_pid = task_tgid_nr_ns(task, task_active_pid_ns(task));
	if (identity->ns_pid <= 0)
		identity->ns_pid = identity->pid;
	ret = 0;
out:
	rcu_read_unlock();
	lkl_cpu_put();
	return ret;
}

int lkl_external_task_get_identity(struct lkl_external_task *handle,
				   struct lkl_external_task_identity *identity)
{
	return external_task_get_identity(handle, 0, identity);
}

int lkl_external_task_get_identity_checked(struct lkl_external_task *handle,
					    u64 generation,
					    struct lkl_external_task_identity *identity)
{
	return generation ? external_task_get_identity(handle, generation, identity) : -ESRCH;
}
#else
int lkl_external_task_get_identity(struct lkl_external_task *handle,
				   struct lkl_external_task_identity *identity)
{
	int ret;

	if (!handle || !identity)
		return -EINVAL;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	if (!handle_registered_cpu_held(handle) || validate_handle(handle)) {	/* released since the caller looked: -ESRCH, never a use after free */
		lkl_cpu_put();
		return -ESRCH;
	}
	identity->pid = task_tgid_nr(handle->task);
	identity->tid = task_pid_nr(handle->task);
	identity->parent_pid = task_ppid_nr(handle->task);
	identity->thread_group_id = task_tgid_nr(handle->task);
	identity->ns_pid = task_tgid_nr_ns(handle->task,
					   task_active_pid_ns(handle->task));
	if (identity->ns_pid <= 0)
		identity->ns_pid = identity->pid;
	lkl_cpu_put();
	return 0;
}
#endif

static struct lkl_external_task *active_syscall(void)
{
	struct lkl_task_binding *binding = current_binding();

	if (!binding || !binding->external || !binding->external->syscall_active)
		return NULL;
	return binding->external;
}

long lkl_external_syscall_get_nr(void)
{
	struct lkl_external_task *handle = active_syscall();

	if (!handle)
		return -1;
	/*
	 * Strict mode's fixed allow-list is compiled with LKL's asm-generic
	 * numbers. Filters receive the original x86-64 number through the
	 * explicit seccomp_data passed below.
	 */
	if (current->seccomp.mode == SECCOMP_MODE_STRICT) {
		switch (handle->syscall_number) {
		case 0:
			return __NR_read;
		case 1:
			return __NR_write;
		case 15:
			return __NR_rt_sigreturn;
		case 60:
			return __NR_exit;
		}
	}
	return handle->syscall_number;
}

long lkl_external_syscall_get_result(void)
{
	struct lkl_external_task *handle = active_syscall();

	return handle ? handle->syscall_result : -ENOSYS;
}

void lkl_external_syscall_set_result(long error, long value)
{
	struct lkl_external_task *handle = active_syscall();

	if (handle)
		handle->syscall_result = error ? error : value;
}

void lkl_external_syscall_get_arguments(unsigned long arguments[6])
{
	struct lkl_external_task *handle = active_syscall();
	unsigned int index;

	if (!handle) {
		memset(arguments, 0, sizeof(unsigned long) * 6);
		return;
	}
	for (index = 0; index < 6; index++)
		arguments[index] = handle->syscall_arguments[index];
}
