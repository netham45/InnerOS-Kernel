/*
 * external_tasks.c: seccomp, futex, tid/robust list, proc image, exec, clone, commit, exit, wait.
 * Part of external_tasks.c, #included by it in place (one translation unit);
 * not compiled on its own.
 */

int lkl_external_task_seccomp(s32 number, const u64 arguments[6],
			      u64 instruction_pointer, s64 *result_out)
{
	struct lkl_task_binding *binding;
	struct lkl_external_task *handle;
	struct seccomp_data data = {};
	int ret;

	if (!arguments || !result_out)
		return -EINVAL;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	binding = current_binding();
	handle = binding ? binding->external : NULL;
	ret = handle ? require_bound(handle) : -EPERM;
	if (ret)
		goto out;
	switch_to_host_task(handle->task);
	if (current->seccomp.mode == SECCOMP_MODE_DISABLED) {
		ret = 0;
		goto out;
	}
	handle->syscall_active = true;
	handle->syscall_number = number;
	memcpy(handle->syscall_arguments, arguments,
	       sizeof(handle->syscall_arguments));
	handle->syscall_result = -ENOSYS;
	data.nr = number;
	data.arch = AUDIT_ARCH_X86_64;
	data.instruction_pointer = instruction_pointer;
	memcpy(data.args, arguments, sizeof(data.args));
	ret = __secure_computing(&data);
	if (ret) {
		*result_out = handle->syscall_result;
		ret = 1;
	}
	handle->syscall_active = false;
out:
	lkl_cpu_put();
	return ret;
}

#ifdef CONFIG_FUTEX
static int external_futex_wake(const union futex_key *key, int count, u32 bitset)
{
	struct futex_hash_bucket *bucket = futex_hash((union futex_key *)key);
	struct futex_q *waiter, *next;
	DEFINE_WAKE_Q(wake_queue);
	int result = 0;

	if (!futex_hb_waiters_pending(bucket))
		return 0;
	spin_lock(&bucket->lock);
	plist_for_each_entry_safe(waiter, next, &bucket->chain, list) {
		if (!futex_match(&waiter->key, (union futex_key *)key) ||
		    !(waiter->bitset & bitset))
			continue;
		waiter->wake(&wake_queue, waiter);
		if (++result >= count)
			break;
	}
	spin_unlock(&bucket->lock);
	wake_up_q(&wake_queue);
	return result;
}

static int external_futex_wait(const union futex_key *key, u64 address,
			      u32 expected, u32 bitset,
			      struct hrtimer_sleeper *timeout,
			      const struct lkl_external_futex_ops *ops, u64 cookie)
{
	struct futex_q waiter = futex_q_init;
	struct futex_hash_bucket *bucket;
	u32 actual;
	int result;

	waiter.key = *key;
	waiter.bitset = bitset;
	for (;;) {
		bucket = futex_q_lock(&waiter);
		/*
		 * Read the native worker's actual word under the Linux hash-bucket
		 * lock, before queueing. A supervisor mirror or stack copy cannot
		 * supply this atomic compare-and-queue invariant.
		 */
		result = ops->read_word(cookie, address, &actual);
		if (result || actual != expected) {
			futex_q_unlock(bucket);
			return result ? result : -EAGAIN;
		}
		futex_wait_queue(bucket, &waiter, timeout);
		if (!futex_unqueue(&waiter))
			return 0;
		if (timeout && !timeout->task)
			return -ETIMEDOUT;
		if (signal_pending(current))
			return -EINTR;
	}
}
#endif

int lkl_external_task_futex(struct lkl_external_task *handle, u64 address,
			    int operation, u32 value,
			    const struct lkl_external_futex_timeout *timeout,
			    u32 bitset, const struct lkl_external_futex_ops *ops,
			    u64 cookie)
{
#ifdef CONFIG_FUTEX
	union futex_key key = FUTEX_KEY_INIT;
	struct hrtimer_sleeper timer, *sleeper = NULL;
	struct timespec64 duration;
	ktime_t deadline;
	unsigned int flags = FLAGS_SIZE_32;
	int command = operation & FUTEX_CMD_MASK;
	int result = validate_handle(handle);
	bool waiting;

	if (result)
		return result;
	if (!(operation & FUTEX_PRIVATE_FLAG))
		return -EOPNOTSUPP;
	waiting = command == FUTEX_WAIT || command == FUTEX_WAIT_BITSET;
	if (!waiting && command != FUTEX_WAKE && command != FUTEX_WAKE_BITSET)
		return -ENOSYS;
	if ((operation & FUTEX_CLOCK_REALTIME) && command != FUTEX_WAIT_BITSET)
		return -ENOSYS;
	if (address & (sizeof(u32) - 1))
		return -EINVAL;
	if (command == FUTEX_WAIT || command == FUTEX_WAKE)
		bitset = FUTEX_BITSET_MATCH_ANY;
	if (!bitset || (waiting && (!ops || !ops->read_word)))
		return -EINVAL;
	if (operation & FUTEX_CLOCK_REALTIME)
		flags |= FLAGS_CLOCKRT;
	if (waiting && timeout) {
		duration.tv_sec = timeout->seconds;
		duration.tv_nsec = timeout->nanoseconds;
		if (!timespec64_valid(&duration))
			return -EINVAL;
		deadline = timespec64_to_ktime(duration);
	}
	result = external_cpu_get();
	if (result < 0)
		return result;
	result = require_bound(handle);
	if (result)
		goto out;
	if (handle->state != LKL_EXT_LIVE && handle->state != LKL_EXT_INIT) {
		result = -ESRCH;
		goto out;
	}
	switch_to_host_task(handle->task);
	if (waiting && timeout && command == FUTEX_WAIT)
		deadline = ktime_add_safe(ktime_get(), deadline);
	/*
	 * This private key is Linux's logical external-mm identity plus its
	 * guest virtual address. Neither component is dereferenced as an mm
	 * or supervisor user pointer. FreeBSD still owns the worker mappings.
	 */
	key.both.ptr = (u64)(unsigned long)handle->futex_domain;
	key.both.word = (unsigned long)address & PAGE_MASK;
	key.both.offset = address & ~PAGE_MASK;
	if (!waiting) {
		result = external_futex_wake(&key, (int)value, bitset);
		goto out;
	}
	if (timeout)
		sleeper = futex_setup_timer(&deadline, &timer, flags,
					    current->timer_slack_ns);
	result = external_futex_wait(&key, address, value, bitset, sleeper,
				      ops, cookie);
	if (sleeper) {
		hrtimer_cancel(&sleeper->timer);
		destroy_hrtimer_on_stack(&sleeper->timer);
	}
out:
	lkl_cpu_put();
	return result;
#else
	return -ENOSYS;
#endif
}

/*
 * Mirror mm_release's guest clear-TID operation using the external address
 * space identity, never the supervisor mm or a cast guest pointer.
 */
/* SETTID/CLEARTID callbacks already own the CPU. Their canonical page leases
 * may sleep; nesting lkl_cpu_get would prevent the scheduler changing owner.
 * Preserve the outer current task as well as its CPU ownership. */
static int external_write_tid(struct lkl_external_task *handle,
			      const struct lkl_external_tid_ops *ops, u64 cookie,
			      int child_memory, u64 address, u32 value)
{
	struct task_struct *task = child_memory ? handle->task :
		handle->task->real_parent;
	struct lkl_task_binding *binding = current_binding();
	bool previous = binding && binding->tid_copy;
	int ret;

	if (task && lkl_ext_user_mm_managed(task->mm))
		return lkl_ext_user_write_task(task, (unsigned long)address,
					       &value, sizeof(value));
	if (binding)
		binding->tid_copy = true;
	ret = ops->write_word(cookie, child_memory, address, value);
	if (binding)
		binding->tid_copy = previous;
	return ret;
}

static void external_clear_tid(struct lkl_external_task *handle)
{
	if (handle->clear_tid_address &&
	    refcount_read(&handle->futex_domain->references) > 1) {
#ifdef CONFIG_FUTEX
		union futex_key key = FUTEX_KEY_INIT;
#endif
		external_write_tid(handle, &handle->tid_ops, handle->tid_cookie,
				   1, handle->clear_tid_address, 0);
#ifdef CONFIG_FUTEX
		key.both.ptr = (u64)(unsigned long)handle->futex_domain;
		key.both.word = handle->clear_tid_address & PAGE_MASK;
		key.both.offset = handle->clear_tid_address & ~PAGE_MASK;
		external_futex_wake(&key, 1, FUTEX_BITSET_MATCH_ANY);
#endif
	}
	handle->clear_tid_address = 0;
}

int lkl_external_task_clone_tid(struct lkl_external_task *handle,
				u64 parent_address, u64 child_address,
				const struct lkl_external_tid_ops *ops, u64 cookie)
{
	struct lkl_task_binding *binding;
	int ret = validate_handle(handle);

	if (ret || !ops || !ops->write_word)
		return ret ? ret : -EINVAL;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	binding = current_binding();
	if (!binding || !binding->external ||
	    require_bound(binding->external) ||
	    ((handle->clone_flags & CLONE_THREAD) ?
	     !same_thread_group(handle->task, binding->task) :
	     handle->task->real_parent != binding->task)) {
		ret = -EPERM;
		goto out;
	}
	if (handle->state != LKL_EXT_PREPARED || handle->tid_registered) {
		ret = -EINVAL;
		goto out;
	}
	switch_to_host_task(binding->task);
	handle->tid_ops = *ops;
	handle->tid_cookie = cookie;
	handle->child_tid_address = child_address;
	if (handle->clone_flags & CLONE_CHILD_CLEARTID)
		handle->clear_tid_address = child_address;
	handle->tid_registered = true;
	if (handle->clone_flags & CLONE_PARENT_SETTID)
		external_write_tid(handle, ops, cookie, 0, parent_address,
				   task_pid_vnr(handle->task));
	ret = 0;
out:
	lkl_cpu_put();
	return ret;
}

int lkl_external_task_set_tid_address(struct lkl_external_task *handle,
				      u64 address,
				      const struct lkl_external_tid_ops *ops,
				      u64 cookie)
{
	int ret = validate_handle(handle);

	if (ret || (address && (!ops || !ops->write_word)))
		return ret ? ret : -EINVAL;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(handle);
	if (ret)
		goto out;
	if (handle->state != LKL_EXT_LIVE && handle->state != LKL_EXT_INIT) {
		ret = -ESRCH;
		goto out;
	}
	switch_to_host_task(handle->task);
	handle->clear_tid_address = address;
	if (ops)
		handle->tid_ops = *ops;
	handle->tid_cookie = cookie;
	ret = task_pid_vnr(current);
out:
	lkl_cpu_put();
	return ret;
}

int lkl_external_task_set_robust_list(struct lkl_external_task *handle,
				      u64 head, u64 length)
{
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(handle);
	if (!ret && handle->state != LKL_EXT_LIVE &&
	    handle->state != LKL_EXT_INIT)
		ret = -ESRCH;
	if (!ret && length != sizeof(struct robust_list_head))
		ret = -EINVAL;
	if (!ret) {
		switch_to_host_task(handle->task);
		handle->robust_list = head;
		handle->robust_list_length = length;
	}
	lkl_cpu_put();
	return ret;
}

int lkl_external_task_get_robust_list(struct lkl_external_task *handle,
				      int pid, u64 *head, u64 *length)
{
	struct lkl_external_task *target = NULL, *candidate;
	int ret = validate_handle(handle);

	if (ret || !head || !length || pid < 0)
		return ret ? ret : -EINVAL;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(handle);
	if (ret)
		goto out;
	switch_to_host_task(handle->task);
#ifdef CONFIG_LKL_SMP
	external_registry_read_lock();
	if (!pid)
		target = handle;
	else
		for_each_external_handle(candidate)
			if (READ_ONCE(candidate->state) == LKL_EXT_LIVE &&
			    task_pid_vnr(candidate->task) == pid) {
				target = candidate;
				break;
			}
	if (!target) {
		ret = -ESRCH;
		goto out_registry;
	}
	if (!same_thread_group(handle->task, target->task)) {
		ret = -EPERM;
		goto out_registry;
	}
	*head = READ_ONCE(target->robust_list);
	*length = READ_ONCE(target->robust_list_length);
	ret = 0;
out_registry:
	external_registry_read_unlock();
#else
	if (!pid)
		target = handle;
	else
		list_for_each_entry(candidate, &external_tasks, list)
			if (candidate->state == LKL_EXT_LIVE &&
			    task_pid_vnr(candidate->task) == pid) {
				target = candidate;
				break;
			}
	if (!target) {
		ret = -ESRCH;
		goto out;
	}
	if (!same_thread_group(handle->task, target->task)) {
		ret = -EPERM;
		goto out;
	}
	*head = target->robust_list;
	*length = target->robust_list_length;
	ret = 0;
#endif
out:
	lkl_cpu_put();
	return ret;
}

int lkl_external_task_exit_prepare(struct lkl_external_task *handle)
{
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(handle);
	if (!ret && handle->state != LKL_EXT_LIVE &&
	    handle->state != LKL_EXT_INIT)
		ret = -ESRCH;
	if (!ret) {
		switch_to_host_task(handle->task);
		external_clear_tid(handle);
		handle->robust_list = 0;
		handle->robust_list_length = 0;
	}
	lkl_cpu_put();
	return ret;
}

int lkl_external_task_exit_group(struct lkl_external_task *handle, int status)
{
	struct signal_struct *signal;
	struct sighand_struct *sighand;
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(handle);
	if (!ret && handle->state != LKL_EXT_LIVE &&
	    handle->state != LKL_EXT_INIT)
		ret = -ESRCH;
	if (ret)
		goto out;
	switch_to_host_task(handle->task);
	signal = current->signal;
	sighand = current->sighand;
	spin_lock_irq(&sighand->siglock);
	if (!(signal->flags & SIGNAL_GROUP_EXIT) && !signal->group_exec_task) {
		signal->group_exit_code = status;
		signal->flags = SIGNAL_GROUP_EXIT;
		zap_other_threads(current);
	}
	spin_unlock_irq(&sighand->siglock);
out:
	lkl_cpu_put();
	return ret;
}

/* Called only inside LKL; the returned reference belongs to the caller. */
bool lkl_external_task_exe_file(struct task_struct *task, struct file **file)
{
	struct lkl_external_task *handle;
#ifdef CONFIG_LKL_SMP
	unsigned long flags;
	bool found = false;

	external_registry_lock_irqsave(flags);
	list_for_each_entry(handle, &external_tasks, list) {
		if (handle->task != task)
			continue;
		*file = handle->executable ? get_file(handle->executable) : NULL;
		found = true;
		break;
	}
	external_registry_unlock_irqrestore(flags);
	return found;
#else

	list_for_each_entry(handle, &external_tasks, list) {
		if (handle->task != task)
			continue;
		*file = handle->executable ? get_file(handle->executable) : NULL;
		return true;
	}
	return false;
#endif
}

int lkl_external_task_exec(struct lkl_external_task *handle, u64 executable_id,
			   const char *name,
			   struct lkl_external_exec_result *exec_result)
{
#ifdef CONFIG_LKL_SMP
	struct lkl_external_file_ref *reference = NULL;
#else
	struct lkl_external_file_ref *reference;
#endif
	struct lkl_external_futex_domain *domain = NULL;
	struct files_struct *files = NULL, *old_files;
	struct linux_binprm bprm = {};
	struct file *old_executable;
	struct lkl_external_exec_result committed;
	int ret = validate_handle(handle);

	if (ret || !name || !exec_result)
		return ret ? ret : -EINVAL;
	if (IS_ENABLED(CONFIG_SECURITY))
		return -EOPNOTSUPP;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(handle);
	if (ret)
		goto out;
	switch_to_host_task(handle->task);
	if (handle->state != LKL_EXT_LIVE && handle->state != LKL_EXT_INIT) {
		ret = -ESRCH;
		goto out;
	}
	/* Native de-thread/ptrace, shared-sighand and namespace exec are unqualified. */
	if (!thread_group_empty(current) || current->ptrace ||
	    refcount_read(&current->sighand->count) != 1 ||
	    current->nsproxy->pid_ns_for_children != task_active_pid_ns(current)) {
		ret = -EOPNOTSUPP;
		goto out;
	}
#ifdef CONFIG_LKL_SMP
	reference = external_file_get_ref(executable_id);
#else
	reference = find_external_file(executable_id);
#endif
	if (!reference || !reference->executable) {
		ret = -EBADF;
		goto out;
	}
	bprm.file = reference->file;
	bprm.filename = name;
	if (path_noexec(&bprm.file->f_path)) {
		ret = -EACCES;
		goto out;
	}
	ret = inode_permission(file_mnt_idmap(bprm.file),
			       file_inode(bprm.file), MAY_EXEC);
	if (ret)
		goto out;
	ret = mutex_lock_interruptible(&current->signal->cred_guard_mutex);
	if (ret)
		goto out;
	ret = down_write_killable(&current->signal->exec_update_lock);
	if (ret)
		goto out_guard;
	bprm.cred = prepare_exec_creds();
	if (!bprm.cred) {
		ret = -ENOMEM;
		goto out_update;
	}
	if (task_no_new_privs(current))
		bprm.unsafe |= LSM_UNSAFE_NO_NEW_PRIVS;
	if (current->fs->users > 1)
		bprm.unsafe |= LSM_UNSAFE_SHARE;
	ret = security_bprm_creds_for_exec(&bprm);
	if (!ret)
		ret = bprm_creds_from_file(&bprm);
	if (ret)
		goto out_creds;
	ret = set_cred_ucounts(bprm.cred);
	if (ret)
		goto out_creds;
	domain = kzalloc(sizeof(*domain), GFP_KERNEL);
	if (!domain) {
		ret = -ENOMEM;
		goto out_creds;
	}
	refcount_set(&domain->references, 1);
	if (atomic_read(&current->files->count) != 1) {
		files = dup_fd(current->files, NULL);
		if (IS_ERR(files)) {
			ret = PTR_ERR(files);
			files = NULL;
			goto out_domain;
		}
	}
	ret = deny_write_access(bprm.file);
	if (ret)
		goto out_files;

	/* No fallible preparation remains. Preserve the real Linux PID/fs. */
	if (bprm.secureexec) {
		current->pdeath_signal = 0;
		task_lock(current->group_leader);
		if (current->signal->rlim[RLIMIT_STACK].rlim_cur > _STK_LIM)
			current->signal->rlim[RLIMIT_STACK].rlim_cur = _STK_LIM;
		task_unlock(current->group_leader);
	}
#ifdef CONFIG_LKL_SMP
	old_executable = external_swap_executable(handle, get_file(bprm.file));
#else
	old_executable = handle->executable;
	handle->executable = get_file(bprm.file);
#endif
	if (files) {
		task_lock(current);
		old_files = current->files;
		current->files = files;
		task_unlock(current);
		put_files_struct(old_files);
	}
	do_close_on_exec(current->files);
	external_clear_tid(handle);
	if (refcount_dec_and_test(&handle->futex_domain->references))
		kfree(handle->futex_domain);
	handle->futex_domain = domain;
	handle->child_tid_address = 0;
	memset(&handle->tid_ops, 0, sizeof(handle->tid_ops));
	handle->tid_cookie = 0;
	handle->robust_list = 0;
	handle->robust_list_length = 0;
	futex_exec_release(current);
	rseq_execve(current);
	user_events_execve(current);
#ifdef CONFIG_POSIX_TIMERS
	spin_lock_irq(&current->sighand->siglock);
	posix_cpu_timers_exit(current);
	spin_unlock_irq(&current->sighand->siglock);
	exit_itimers(current);
	flush_itimer_signals();
#endif
	flush_signal_handlers(current, 0);
	sas_ss_reset(current);
	current->flags &= ~(PF_RANDOMIZE | PF_FORKNOEXEC |
			    PF_NOFREEZE | PF_NO_SETAFFINITY);
	current->personality &= ~bprm.per_clear;
	clear_syscall_work_syscall_user_dispatch(current);
	current->exit_signal = SIGCHLD;
	WRITE_ONCE(current->self_exec_id, current->self_exec_id + 1);
	__set_task_comm(current, kbasename(name), true);
	security_bprm_committing_creds(&bprm);
	commit_creds(bprm.cred);
	bprm.cred = NULL;
	security_bprm_committed_creds(&bprm);
	committed.uid = from_kuid_munged(current_user_ns(), current_uid());
	committed.euid = from_kuid_munged(current_user_ns(), current_euid());
	committed.gid = from_kgid_munged(current_user_ns(), current_gid());
	committed.egid = from_kgid_munged(current_user_ns(), current_egid());
	committed.secure = bprm.secureexec;
	committed.reserved = 0;
	*exec_result = committed;
	if (old_executable) {
		allow_write_access(old_executable);
		external_file_put(old_executable);
	}
	handle->exec_detach_pending = handle->vfork_parent != NULL;
	ret = 0;
	goto out_update;
out_files:
	if (files)
		put_files_struct(files);
out_domain:
	kfree(domain);
out_creds:
	abort_creds(bprm.cred);
out_update:
	up_write(&current->signal->exec_update_lock);
out_guard:
	mutex_unlock(&current->signal->cred_guard_mutex);
out:
#ifdef CONFIG_LKL_SMP
	external_file_put_ref(reference);
#endif
	lkl_cpu_put();
	return ret;
}

int lkl_external_task_clone(struct lkl_external_task *parent, u64 flags,
			    int exit_signal, const char *name,
			    struct lkl_external_task **task_out)
{
	struct kernel_clone_args args = {
		/*
		 * Only the supervisor's internal LKL mm is shared. Caller flags
		 * still govern the guest external-mm identity and Linux fs/ns
		 * state. In particular, leave NEWNS and FS intact: copy_process
		 * rejects their combination, then copies fs before namespaces.
		 * FreeBSD owns the separate worker address spaces.
		 */
		.flags = (flags & ~(LKL_EXT_CLONE_TID | CLONE_VFORK)) | CLONE_VM,
		.exit_signal = exit_signal,
		.fn = host_task_stub,
	};
	struct lkl_external_task *handle = NULL;
	struct task_struct *task;
	pid_t pid;
	unsigned long altstack_pointer = 0;
	size_t altstack_size = 0;
	unsigned int altstack_flags = 0;
	struct lkl_external_futex_domain *domain;
	struct lkl_external_vfork *vfork = NULL;
	int ret = validate_handle(parent);

	if (ret || !task_out)
		return ret ? ret : -EINVAL;
	if (((flags & CLONE_SIGHAND) && !(flags & CLONE_VM)) ||
	    ((flags & CLONE_THREAD) && !(flags & CLONE_SIGHAND)) ||
	    ((flags & (CLONE_NEWNS | CLONE_NEWUSER)) && (flags & CLONE_FS)) ||
	    ((flags & CLONE_THREAD) && (flags & (CLONE_NEWUSER | CLONE_NEWPID))) ||
	    ((flags & CLONE_PIDFD) && (flags & CLONE_DETACHED)) ||
	    ((flags & CLONE_SIGHAND) && (flags & CLONE_CLEAR_SIGHAND)))
		return -EINVAL;
	if (exit_signal < 0 || exit_signal > _NSIG)
		return -EINVAL;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(parent);
	if (ret)
		goto out;
	switch_to_host_task(parent->task);
	if (parent->state != LKL_EXT_LIVE && parent->state != LKL_EXT_INIT) {
		ret = -ESRCH;
		goto out;
	}
	if ((flags & CLONE_PARENT) &&
	    (current->signal->flags & SIGNAL_UNKILLABLE)) {
		ret = -EINVAL;
		goto out;
	}
	if ((flags & ~LKL_EXT_CLONE_ALLOWED) ||
	    ((flags & CLONE_VFORK) && !(flags & CLONE_VM))) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (parent->vfork_child || parent->exec_detach_pending) {
		ret = -EBUSY;
		goto out;
	}
	if (!(flags & CLONE_VM) || (flags & CLONE_VFORK)) {
		altstack_pointer = parent->task->sas_ss_sp;
		altstack_size = parent->task->sas_ss_size;
		altstack_flags = parent->task->sas_ss_flags;
	}
	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle) {
		ret = -ENOMEM;
		goto out;
	}
	ret = lkl_task_stack_get(&handle->stack);
	if (ret)
		goto out_free_handle;
	if (flags & CLONE_VM) {
		domain = parent->futex_domain;
		refcount_inc(&domain->references);
	} else {
		domain = kzalloc(sizeof(*domain), GFP_KERNEL);
		if (!domain) {
			ret = -ENOMEM;
			goto out_free_handle;
		}
		refcount_set(&domain->references, 1);
	}
	if (flags & CLONE_VFORK) {
		vfork = kzalloc(sizeof(*vfork), GFP_KERNEL);
		if (!vfork) {
			ret = -ENOMEM;
			goto out_free_domain;
		}
		init_completion(&vfork->done);
		refcount_set(&vfork->references, 2);
	}
	args.name = name;
	pid = kernel_clone(&args);
	if (pid < 0) {
		ret = pid;
		goto out_free_domain;
	}
	task = find_get_task(pid);
	if (!task) {
		ret = -ESRCH;
		goto out_free_domain;
	}
	if (!(flags & CLONE_VM) || (flags & CLONE_VFORK)) {
		task->sas_ss_sp = altstack_pointer;
		task->sas_ss_size = altstack_size;
		task->sas_ss_flags = altstack_flags;
	}
	init_handle(handle, task, parent->task, LKL_EXT_PREPARED, domain);
	handle->clone_flags = flags;
	if (vfork) {
#ifdef CONFIG_LKL_SMP
		unsigned long irqflags;

#endif
		vfork->parent = get_task_struct(parent->task);
		vfork->child = get_task_struct(task);
		handle->vfork_parent = vfork;
#ifdef CONFIG_LKL_SMP
		external_registry_lock_irqsave(irqflags);
#endif
		parent->vfork_child = vfork;
#ifdef CONFIG_LKL_SMP
		external_registry_unlock_irqrestore(irqflags);
#endif
	}
	if (parent->executable) {
		/* The parent's live executable already denies writes. */
		WARN_ON_ONCE(deny_write_access(parent->executable));
#ifdef CONFIG_LKL_SMP
		external_swap_executable(handle, get_file(parent->executable));
#else
		handle->executable = get_file(parent->executable);
#endif
	}
	put_task_struct(task);
	/* Initialize the host-task scheduler endpoint, then return to parent. */
	switch_to_host_task(handle->task);
	switch_to_host_task(parent->task);
	*task_out = handle;
	ret = 0;
	goto out;
out_free_domain:
	kfree(vfork);
	if (refcount_dec_and_test(&domain->references))
		kfree(domain);
out_free_handle:
	lkl_task_stack_put(handle->stack);
	kfree(handle);
out:
	lkl_cpu_put();
	return ret;
}

int lkl_external_task_commit_cpu_held(struct lkl_external_task *handle)
{
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	if (handle->state != LKL_EXT_PREPARED ||
	    ((handle->clone_flags & LKL_EXT_CLONE_TID) &&
	     !handle->tid_registered))
		ret = -EINVAL;
	else {
		if (handle->clone_flags & CLONE_CHILD_SETTID) {
			/* The child's OWN tid, as the child sees it (Linux: put_user(task_pid_vnr(current), child_tidptr) in the child).  The global
			 * number is wrong for every process in a pid namespace (flatpak, bwrap, Steam's runtime): glibc caches it as the thread's tid,
			 * so a raw clone(CLONE_CHILD_SETTID) child (Chromium's zygote, Firefox's sandbox launcher) later passes a tid its own gettid()
			 * denies, and the browsers' seccomp SIGSYS handlers kill it at the first sched_getparam. */
			ret = external_write_tid(handle, &handle->tid_ops,
						 handle->tid_cookie, 1,
						 handle->child_tid_address,
						 task_pid_nr_ns(handle->task,
								task_active_pid_ns(handle->task)));
			if (!ret)
				handle->task->set_child_tid = NULL;
		} else {
			ret = 0;
		}
		if (!ret) {
			handle->state = LKL_EXT_LIVE;

		}
	}
	return ret;
}

int lkl_external_task_commit(struct lkl_external_task *handle)
{
#ifdef CONFIG_LKL_SMP
	int ret = lkl_host_control_begin();
#else
	int ret = external_cpu_get();
#endif

	if (ret < 0)
		return ret;
	ret = lkl_external_task_commit_cpu_held(handle);
#ifdef CONFIG_LKL_SMP
	lkl_host_control_end();
#else
	lkl_cpu_put();
#endif
	return ret;
}

static void external_do_exit(void)
{
	do_exit(current->exit_code);
}

static void external_do_group_exit(void)
{
	do_group_exit(current->exit_code);
}

static int exit_commit_locked_mode(struct lkl_external_task *handle, int status,
				   bool allow_prepared,
				   struct lkl_task_binding *exit_binding,
				   bool *cpu_held, bool group_exit)
{
	struct thread_info *ti;
	struct lkl_task_binding *binding;
	int ret;
	bool ext_user;

#ifdef CONFIG_LKL_SMP
	{
		unsigned long flags;

		external_registry_lock_irqsave(flags);
		if (handle->owner && !exit_binding)
			ret = -EBUSY;
		else if (handle->state != LKL_EXT_LIVE &&
			 !(allow_prepared && handle->state == LKL_EXT_PREPARED))
			ret = -EINVAL;
		else {
			WRITE_ONCE(handle->state, LKL_EXT_EXITING);
			ret = 0;
		}
		external_registry_unlock_irqrestore(flags);
		if (ret)
			return ret;
	}
#else
	if (handle->owner && !exit_binding)
		return -EBUSY;
	if (handle->state != LKL_EXT_LIVE &&
	    !(allow_prepared && handle->state == LKL_EXT_PREPARED))
		return -EINVAL;
#endif
	ext_user = handle->ext_user;
	ext_user = ext_user || (handle->task->mm &&
				handle->task->mm->context.ext_user);
	if (ext_user) {
		handle->task->thread.ext_user_task = handle;
		handle->task->thread.ext_user_active = true;
	}
	switch_to_host_task(handle->task);
	external_clear_tid(handle);
#ifndef CONFIG_LKL_SMP
	handle->state = LKL_EXT_EXITING;
#endif
	/* Shared CLEARTID copies need the exiting task's bound lease context
	 * until their aliases and pins are gone. Consume it before do_exit. */
	if (exit_binding) {
#ifdef CONFIG_LKL_SMP
		unsigned long flags;
		bool embedded = exit_binding == &handle->ext_user_binding;

#endif
		lkl_ops->tls_set(task_key, NULL);
#ifdef CONFIG_LKL_SMP
		external_registry_lock_irqsave(flags);
		WRITE_ONCE(handle->owner, 0);
		external_registry_unlock_irqrestore(flags);
		if (!embedded)
#else
		handle->owner = 0;
		if (exit_binding != &handle->ext_user_binding)
#endif
			kfree(exit_binding);
	}
	if (refcount_dec_and_test(&handle->futex_domain->references))
		kfree(handle->futex_domain);
	handle->futex_domain = NULL;
	external_vfork_release(handle);
#ifdef CONFIG_LKL_SMP
	{
		struct file *exe = external_swap_executable(handle, NULL);

		if (exe) {
			allow_write_access(exe);
			external_file_put(exe);
		}
	}
#else
	if (handle->executable) {
		allow_write_access(handle->executable);
		external_file_put(handle->executable);
		handle->executable = NULL;
	}
#endif
	if (current->signal->flags & SIGNAL_GROUP_EXIT)
		status = current->signal->group_exit_code;
	current->exit_code = status;
	ti = current_thread_info();
	set_ti_thread_flag(ti, TIF_EXIT_JB);
	lkl_ops->jmp_buf_set(&ti->sched_jb, group_exit ?
			     external_do_group_exit : external_do_exit);
	/* do_exit scheduled another task and handed CPU ownership away before
	 * returning through the jump buffer. Reacquire before touching state,
	 * waiting/reaping or letting the caller release the CPU. */
	*cpu_held = false;
	ret = lkl_cpu_get();
	if (ext_user) {
		handle->task->thread.ext_user_active = false;
		handle->task->thread.ext_user_task = NULL;
	}
	if (ret < 0)
		return -ESHUTDOWN;
	*cpu_held = true;
	binding = current_binding();
	/* host0 is externally owned PID 1, not an unbound recovery context. */
	if (binding)
		switch_to_host_task(binding->task);
#ifdef CONFIG_LKL_SMP
	if (!allow_prepared)
		WRITE_ONCE(handle->state, LKL_EXT_EXITED);
#else
	handle->state = LKL_EXT_EXITED;
#endif
	return 0;
}

/* Preserve exit_commit's ordinary do_exit path, including vfork cleanup. */
static int exit_commit_locked(struct lkl_external_task *handle, int status,
			      bool allow_prepared,
			      struct lkl_task_binding *exit_binding, bool *cpu_held)
{
	return exit_commit_locked_mode(handle, status, allow_prepared,
				       exit_binding, cpu_held, false);
}

int lkl_external_task_exit_commit(struct lkl_external_task *handle, int status)
{
	int ret = validate_handle(handle);
	bool cpu_held = true;
	struct lkl_task_binding *binding = NULL;

	if (ret)
		return ret;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	if (handle->owner) {
		ret = require_bound(handle);
		if (ret || handle->state != LKL_EXT_LIVE) {
			lkl_cpu_put();
			return ret ? ret : -EINVAL;
		}
		binding = current_binding();
	}
	ret = exit_commit_locked(handle, status, false, binding, &cpu_held);
	if (cpu_held)
		lkl_cpu_put();
	return ret;
}

int lkl_external_task_group_exit_commit(struct lkl_external_task *handle,
					int status)
{
	int ret = validate_handle(handle);
	bool cpu_held = true;
	struct lkl_task_binding *binding;

	if (ret)
		return ret;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(handle);
	if (ret || handle->state != LKL_EXT_LIVE) {
		lkl_cpu_put();
		return ret ? ret : -EINVAL;
	}
	binding = current_binding();
	ret = exit_commit_locked_mode(handle, status, false, binding,
				      &cpu_held, true);
	if (cpu_held)
		lkl_cpu_put();
	return ret;
}

#ifdef CONFIG_LKL_SMP
static int wait_locked(struct lkl_external_task *child, struct task_struct *task,
		       int options, int *status)
{
	long ret;
	unsigned long flags;

	if (options & ~LKL_EXT_WAIT_NOHANG)
		return -EINVAL;
	ret = kernel_wait4(task_pid_nr(task), status,
			   options & LKL_EXT_WAIT_NOHANG ? WNOHANG : 0, NULL);
	if (ret > 0) {
		external_registry_lock_irqsave(flags);
		if (handle_registered_locked(child) && child->task == task &&
		    child->state != LKL_EXT_EXITING)
			WRITE_ONCE(child->state, LKL_EXT_REAPED);
		external_registry_unlock_irqrestore(flags);
	}
	return ret;
}
#else
static int wait_locked(struct lkl_external_task *child, int options, int *status)
{
	long ret;

	if (options & ~LKL_EXT_WAIT_NOHANG)
		return -EINVAL;
	ret = kernel_wait4(task_pid_nr(child->task), status,
			   options & LKL_EXT_WAIT_NOHANG ? WNOHANG : 0, NULL);
	if (ret > 0)
		child->state = LKL_EXT_REAPED;
	return ret;
}
#endif

int lkl_external_task_wait(struct lkl_external_task *parent,
			   struct lkl_external_task *child, int options,
			   int *status)
{
#ifdef CONFIG_LKL_SMP
	struct task_struct *task;
	int ret = validate_handle(parent);

	if (ret)
		return ret;
	if (!child || !status)
		return ret ? ret : -EINVAL;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(parent);
	if (!ret)
		switch_to_host_task(parent->task);
	task = ret ? NULL : external_snapshot_task(child);
	if (!ret && !task)
		ret = -ESRCH;
	if (!ret && rcu_access_pointer(task->real_parent) != parent->task)
		ret = -ECHILD;
	if (!ret)
		ret = wait_locked(child, task, options, status);
	if (task)
		external_snapshot_task_put(task);
#else
	int ret = validate_handle(parent);

	if (ret)
		return ret;
	ret = validate_handle(child);
	if (ret || !status)
		return ret ? ret : -EINVAL;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = require_bound(parent);
	if (!ret)
		switch_to_host_task(parent->task);
	if (!ret && child->task->real_parent != parent->task)
		ret = -ECHILD;
	if (!ret)
		ret = wait_locked(child, options, status);
#endif
	lkl_cpu_put();
	return ret;
}

static void external_wait_result(struct lkl_external_wait_result *result,
				 const struct waitid_info *info,
				 const struct rusage *usage)
{
	kernel_siginfo_t siginfo = {};
	struct siginfo user_info;

	siginfo.si_signo = SIGCHLD;
	siginfo.si_code = info->cause;
	siginfo.si_pid = info->pid;
	siginfo.si_uid = info->uid;
	siginfo.si_status = info->status;
	/* waitid does not define SIGCHLD delivery's si_utime/si_stime fields. */
	copy_siginfo_to_external(&user_info, &siginfo);
	BUILD_BUG_ON(sizeof(user_info) != LKL_EXT_SIGINFO_SIZE);
	memcpy(result->linux_siginfo, &user_info, sizeof(user_info));
	result->info.signo = SIGCHLD;
	result->info.code = info->cause;
	result->info.pid = info->pid;
	result->info.uid = info->uid;
	result->info.status = info->status;
	switch (info->cause) {
	case CLD_EXITED:
		result->wait_status = info->status << 8;
		break;
	case CLD_DUMPED:
		result->wait_status = info->status | 0x80;
		break;
	case CLD_KILLED:
		result->wait_status = info->status;
		break;
	case CLD_STOPPED:
	case CLD_TRAPPED:
		result->wait_status = (info->status << 8) | 0x7f;
		break;
	case CLD_CONTINUED:
		result->wait_status = 0xffff;
		break;
	}
	result->rusage[0] = usage->ru_utime.tv_sec;
	result->rusage[1] = usage->ru_utime.tv_usec;
	result->rusage[2] = usage->ru_stime.tv_sec;
	result->rusage[3] = usage->ru_stime.tv_usec;
	result->rusage[4] = usage->ru_maxrss;
	result->rusage[5] = usage->ru_ixrss;
	result->rusage[6] = usage->ru_idrss;
	result->rusage[7] = usage->ru_isrss;
	result->rusage[8] = usage->ru_minflt;
	result->rusage[9] = usage->ru_majflt;
	result->rusage[10] = usage->ru_nswap;
	result->rusage[11] = usage->ru_inblock;
	result->rusage[12] = usage->ru_oublock;
	result->rusage[13] = usage->ru_msgsnd;
	result->rusage[14] = usage->ru_msgrcv;
	result->rusage[15] = usage->ru_nsignals;
	result->rusage[16] = usage->ru_nvcsw;
	result->rusage[17] = usage->ru_nivcsw;
}

static int external_waitid_cpu_held(struct lkl_external_task *parent,
				    int which, int id, int options,
				    struct lkl_external_wait_result *result)
{
	struct wait_opts wait = {};
	struct waitid_info info = {};
	struct rusage usage = {};
	struct lkl_external_task *child;
	int ret = validate_handle(parent);

	if (ret || !result)
		return ret ? ret : -EINVAL;
	memset(result, 0, sizeof(*result));
	ret = require_bound(parent);
	if (ret)
		return ret;
	switch_to_host_task(parent->task);
	ret = kernel_waitid_prepare(&wait, which, id, &info,
				    options | WNOHANG, &usage);
	if (ret)
		return ret;
	/* Real Linux selection, including reparented children and process groups. */
	ret = __do_wait(&wait);
	put_pid(wait.wo_pid);
	if (ret > 0) {
		external_wait_result(result, &info, &usage);
		if (!(options & WNOWAIT)) {
#ifdef CONFIG_LKL_SMP
			unsigned long flags;

			external_registry_lock_irqsave(flags);
#endif
			list_for_each_entry(child, &external_tasks, list) {
				if (READ_ONCE(child->task->exit_state) == EXIT_DEAD &&
				    child->state == LKL_EXT_EXITED)
#ifdef CONFIG_LKL_SMP
					WRITE_ONCE(child->state, LKL_EXT_REAPED);
#else
					child->state = LKL_EXT_REAPED;
#endif
			}
#ifdef CONFIG_LKL_SMP
			external_registry_unlock_irqrestore(flags);
#endif
		}
	}
	return ret;
}

int lkl_external_task_waitid(struct lkl_external_task *parent,
			     int which, int id, int options,
			     struct lkl_external_wait_result *result)
{
	int ret = validate_handle(parent);

	if (ret || !result)
		return ret ? ret : -EINVAL;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	ret = external_waitid_cpu_held(parent, which, id, options, result);
	lkl_cpu_put();
	return ret;
}

int lkl_external_task_wait4(struct lkl_external_task *parent,
			    int pid, int options,
			    struct lkl_external_wait_result *result)
{
	int which, id;

	if (options & ~(WNOHANG | WUNTRACED | WCONTINUED |
			__WNOTHREAD | __WCLONE | __WALL))
		return -EINVAL;
	if (pid == INT_MIN)
		return -ESRCH;
	if (pid == -1) {
		which = P_ALL;
		id = 0;
	} else if (pid <= 0) {
		which = P_PGID;
		id = -pid;
	} else {
		which = P_PID;
		id = pid;
	}
	return lkl_external_task_waitid(parent, which, id,
					options | WEXITED, result);
}

int lkl_external_task_cancel_wait(struct lkl_external_task *handle)
{
#ifdef CONFIG_LKL_SMP
	struct task_struct *task = NULL;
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
	/* The owner is suspended in an external syscall.  Waking the Linux task
	 * lets do_wait() remove its wait-queue entry before the host dispatch is
	 * completed as cancelled.  No guest register image may be resumed. */
	if (!READ_ONCE(handle->task->thread.ext_user_active) ||
	    READ_ONCE(handle->task->thread.ext_user_task) != handle ||
	    !READ_ONCE(handle->task->thread.ext_user_is_syscall)) {
		ret = -EAGAIN;
		goto out_unlock;
	}
	WRITE_ONCE(handle->wait_cancel_pending, true);
	task = handle->task;
	get_task_struct(task);
	ret = 0;
out_unlock:
	external_registry_unlock_irqrestore(flags);
	if (task) {
		wake_up_process(task);
		external_snapshot_task_put(task);
	}
#else
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	/* The owner is suspended in an external syscall.  Waking the Linux task
	 * lets do_wait() remove its wait-queue entry before the host dispatch is
	 * completed as cancelled.  No guest register image may be resumed. */
	if (!handle->task->thread.ext_user_active ||
	    handle->task->thread.ext_user_task != handle ||
	    !handle->task->thread.ext_user_is_syscall) {
		ret = -EAGAIN;
		goto out;
	}
	WRITE_ONCE(handle->wait_cancel_pending, true);
	wake_up_process(handle->task);
	ret = 0;
out:
#endif
	lkl_cpu_put();
	return ret;
}

bool lkl_external_task_wait_cancel_pending(void)
{
	struct lkl_external_task *handle = current->thread.ext_user_task;

	return current->thread.ext_user_active && handle &&
		READ_ONCE(handle->wait_cancel_pending);
}

bool lkl_external_task_finish_wait_cancel(struct lkl_external_task *handle)
{
	if (validate_handle(handle) || require_bound(handle) ||
	    !READ_ONCE(handle->wait_cancel_pending))
		return false;
	WRITE_ONCE(handle->wait_cancel_pending, false);
	return true;
}

int lkl_external_task_rollback(struct lkl_external_task *handle)
{
	struct lkl_task_binding *binding;
	struct lkl_external_task *parent_handle;
	int status, ret = validate_handle(handle);
	bool cpu_held = true;

	if (ret)
		return ret;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	binding = current_binding();
	parent_handle = binding ? binding->external : NULL;
	if (!parent_handle || handle->parent != parent_handle->task) {
		ret = -EPERM;
		goto out;
	}
	if (handle->state != LKL_EXT_PREPARED || handle->owner) {
		ret = -EINVAL;
		goto out;
	}
	/* Failed native preparation is not a guest child-exit notification. */
	if (handle->task->exit_signal != -1)
		handle->task->exit_signal = 0;
	ret = exit_commit_locked(handle, 0, true, NULL, &cpu_held);
	if (ret)
		goto out;
	switch_to_host_task(parent_handle->task);
	if (handle->task->exit_signal != -1) {
		ret = kernel_wait4(task_pid_nr(handle->task), &status, __WALL, NULL);
		if (ret < 0)
			goto out;
#ifdef CONFIG_LKL_SMP
	}
	external_vfork_put(external_vfork_take_child(parent_handle, handle->task));
#else
	} else {
		handle->state = LKL_EXT_REAPED;
	}
	if (parent_handle->vfork_child &&
	    parent_handle->vfork_child->child == handle->task) {
		external_vfork_put(parent_handle->vfork_child);
		parent_handle->vfork_child = NULL;
	}
#endif
	free_handle(handle);
	ret = 0;
out:
	if (cpu_held)
		lkl_cpu_put();
	return ret;
}

int lkl_external_task_release(struct lkl_external_task *handle)
{
#ifdef CONFIG_LKL_SMP
	unsigned long flags;
	int ret;

	if (!handle)
		return -EINVAL;
	ret = lkl_host_control_begin();
	if (ret < 0)
		return ret;
	external_registry_lock_irqsave(flags);
	if (!handle_registered_locked(handle)) {
		ret = -ESRCH;
		goto out_unlock;
	}
	ret = validate_handle(handle);
	if (ret)
		goto out_unlock;

	if (handle->owner || handle->state == LKL_EXT_INIT ||
	    handle->state == LKL_EXT_HALTING) {
		ret = -EBUSY;
		goto out_unlock;
	}
	/* A group signal can exit a sibling without running its external EXIT
	 * lifecycle. The task's EXIT_DEAD state, not that unused lifecycle, is
	 * the authority for reclaiming its retained external handle. */
	if ((handle->state == LKL_EXT_EXITED || handle->state == LKL_EXT_LIVE) &&
	    READ_ONCE(handle->task->exit_state) == EXIT_DEAD)
		handle->state = LKL_EXT_REAPED;
	if (handle->state != LKL_EXT_REAPED) {
		ret = -EBUSY;
		goto out_unlock;
	}
	unlink_handle_locked(handle);
	external_registry_unlock_irqrestore(flags);
	destroy_handle(handle);
	ret = 0;
	goto out;
out_unlock:
	external_registry_unlock_irqrestore(flags);
out:
	lkl_host_control_end();
#else
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;

	if (handle->owner || handle->state == LKL_EXT_INIT ||
	    handle->state == LKL_EXT_HALTING) {
		ret = -EBUSY;
		goto out;
	}
	/* A group signal can exit a sibling without running its external EXIT
	 * lifecycle. The task's EXIT_DEAD state, not that unused lifecycle, is
	 * the authority for reclaiming its retained external handle. */
	if ((handle->state == LKL_EXT_EXITED || handle->state == LKL_EXT_LIVE) &&
	    READ_ONCE(handle->task->exit_state) == EXIT_DEAD)
		handle->state = LKL_EXT_REAPED;
	if (handle->state != LKL_EXT_REAPED) {
		ret = -EBUSY;
		goto out;
	}
	free_handle(handle);
	ret = 0;
out:
	lkl_cpu_put();
#endif
	return ret;
}

int lkl_external_task_set_signal_notifier(struct lkl_external_task *handle,
					  lkl_external_signal_notifier notifier,
					  void *opaque)
{
#ifdef CONFIG_LKL_SMP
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
		goto out;
	}
	ret = validate_handle(handle);
	if (ret)
		goto out;
	handle->notifier_opaque = opaque;
	WRITE_ONCE(handle->notifier, notifier);
out:
	external_registry_unlock_irqrestore(flags);
	lkl_cpu_put();
	return ret;
#else
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = external_cpu_get();
	if (ret < 0)
		return ret;
	handle->notifier_opaque = opaque;
	WRITE_ONCE(handle->notifier, notifier);
	lkl_cpu_put();
	return 0;
#endif
}
