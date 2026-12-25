/*
 * external_reap.inc: services the in-kernel core (CONFIG_LKL_HOST_FREEBSD_KERNEL) needs from the external task
 * layer: the Linux comm of a task, and a notification when Linux reaps an external task (release_task), so the
 * core can release the retained handle of a task whose reaper was another Linux process.
 * Part of external_tasks.c, #included by it in place (one translation unit); not compiled on its own.
 */

typedef void (*lkl_external_reap_notifier)(void *cookie,
					   struct lkl_external_task *handle);
#ifndef CONFIG_LKL_SMP
/* Both written and read only with the LKL CPU lease held (release_thread runs in Linux kernel code). */
#endif
static lkl_external_reap_notifier external_reap_notifier;
static void *external_reap_cookie;

int lkl_external_task_set_reap_notifier(lkl_external_reap_notifier notifier,
					void *cookie)
{
#ifdef CONFIG_LKL_SMP
	unsigned long flags;
	int ret;

	/*
	 * Bootstrap has no control task or token. host0_lock serializes the
	 * publication of external_mode, so registration before that publication
	 * needs no Linux spinlock (nor an IRQ save on an unowned CPU).
	 */
	lkl_ops->mutex_lock(host0_lock);
	if (!READ_ONCE(external_mode)) {
		external_reap_cookie = cookie;
		external_reap_notifier = notifier;
		lkl_ops->mutex_unlock(host0_lock);
		return 0;
	}
	lkl_ops->mutex_unlock(host0_lock);
	ret = lkl_host_control_begin();
	if (ret < 0)
		return ret;
	/* Drain callbacks before replacing their function or cookie. */
	lkl_ops->mutex_lock(external_reap_lock);
	external_registry_lock_irqsave(flags);
	external_reap_cookie = cookie;
	external_reap_notifier = notifier;
	external_registry_unlock_irqrestore(flags);
	lkl_ops->mutex_unlock(external_reap_lock);
	lkl_host_control_end();
#else
	int ret = lkl_cpu_get();

	if (ret < 0)
		return ret;
	external_reap_cookie = cookie;
	external_reap_notifier = notifier;
	lkl_cpu_put();
#endif
	return 0;
}

/*
 * Called by release_task() for every reaped task (the generic weak hook), after the task left the process tree and
 * with the CPU lease held.  The notifier only queues the handle: it must not call back into the kernel.  The handle
 * is still valid (it holds a task reference until lkl_external_task_release()).
 */
void release_thread(struct task_struct *dead_task)
{
#ifdef CONFIG_LKL_SMP
	lkl_external_reap_notifier notifier;
	void *cookie;
	struct lkl_external_task *handle;
	struct lkl_external_task *found = NULL;
	unsigned long flags;

	if (!smp_load_acquire(&external_mode))
		return;
	lkl_ops->mutex_lock(external_reap_lock);
	external_registry_lock_irqsave(flags);
	notifier = external_reap_notifier;
	cookie = external_reap_cookie;
	if (!notifier)
		goto unlock_registry;
	list_for_each_entry(handle, &external_tasks, list) {
		if (handle->task == dead_task) {
			found = handle;
			break;
		}
	}
unlock_registry:
	external_registry_unlock_irqrestore(flags);
	if (found)
		notifier(cookie, found);
	lkl_ops->mutex_unlock(external_reap_lock);
#else
	lkl_external_reap_notifier notifier = external_reap_notifier;
	struct lkl_external_task *handle;

	if (!notifier)
		return;
	list_for_each_entry(handle, &external_tasks, list) {
		if (handle->task == dead_task) {
			notifier(external_reap_cookie, handle);
			return;
		}
	}
#endif
}

#ifdef CONFIG_LKL_SMP
/*
 * Snapshot the executable relative to the task's root. The task and file
 * references keep both objects alive while VFS builds the path.
 */
int lkl_external_task_get_exe_path(struct lkl_external_task *handle, char *buf, unsigned int len)
{
	struct task_struct *task;
	struct file *exe;
	struct path root = { };
	char tmp[256];
	const char *p = NULL;
	size_t n;
	int ret;
	struct name_snapshot name;
	bool name_pinned = false;

	if (!handle)
		return -EINVAL;
	if (!buf || len < 2)
		return -EINVAL;
	ret = lkl_host_control_begin();
	if (ret < 0)
		return ret;
	task = external_snapshot_task(handle);
	if (!task) {
		lkl_host_control_end();
		return -ESRCH;
	}
	exe = get_task_exe_file(task);
	if (!exe) {
		external_snapshot_task_put(task);
		lkl_host_control_end();
		buf[0] = '\0';
		return 0;
	}
	/* Relative to the TASK's root (a guest chrooted into the image sees /bin/true, not /root/usr/bin/true), like /proc/PID/exe seen from
	 * inside; unreachable from that root (a deleted or moved-out file) falls back to the global path. */
	task_lock(task);
	if (task->fs)
		get_fs_root(task->fs, &root);
	task_unlock(task);
	if (root.mnt) {
		p = __d_path(&exe->f_path, &root, tmp, sizeof(tmp));
		path_put(&root);
	}
	if (!p || IS_ERR(p))
		p = file_path(exe, tmp, sizeof(tmp));
	if (IS_ERR(p)) {
		take_dentry_name_snapshot(&name, exe->f_path.dentry);
		p = name.name.name;
		name_pinned = true;
	}
	n = strnlen(p, len - 1);
	memcpy(buf, p, n);
	buf[n] = '\0';
	if (name_pinned)
		release_dentry_name_snapshot(&name);
	external_file_put(exe);
	external_snapshot_task_put(task);
	lkl_host_control_end();
	return (int)n;
}
#else
/* The executable of the task's current image: d_path of mm->exe_file (set by the exec that just completed), read under the lease; no
 * user memory is touched.  Returns the length of the NUL terminated string stored in buf (truncated to len-1), 0 when the task has no
 * exe_file (kernel thread), or -errno. */
int lkl_external_task_get_exe_path(struct lkl_external_task *handle, char *buf, unsigned int len)
{
	struct file *exe;
	struct path root = { };
	char tmp[256];
	const char *p = NULL;
	size_t n;
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	if (!buf || len < 2)
		return -EINVAL;
	ret = lkl_cpu_get();
	if (ret < 0)
		return ret;
	exe = get_task_exe_file(handle->task);
	if (!exe) {
		lkl_cpu_put();
		buf[0] = '\0';
		return 0;
	}
	/* Relative to the TASK's root (a guest chrooted into the image sees /bin/true, not /root/usr/bin/true), like /proc/PID/exe seen from
	 * inside; unreachable from that root (a deleted or moved-out file) falls back to the global path. */
	task_lock(handle->task);
	if (handle->task->fs)
		get_fs_root(handle->task->fs, &root);
	task_unlock(handle->task);
	if (root.mnt) {
		p = __d_path(&exe->f_path, &root, tmp, sizeof(tmp));
		path_put(&root);
	}
	if (!p || IS_ERR(p))
		p = file_path(exe, tmp, sizeof(tmp));
	if (IS_ERR(p))						/* longer than the scratch: the final component still identifies the program */
		p = exe->f_path.dentry->d_name.name;
	n = strnlen(p, len - 1);
	memcpy(buf, p, n);
	buf[n] = '\0';
	fput(exe);
	lkl_cpu_put();
	return (int)n;
}
#endif

int lkl_external_task_get_comm(struct lkl_external_task *handle, char comm[16])
{
#ifdef CONFIG_LKL_SMP
	struct task_struct *task;
	int ret;

	if (!handle)
		return -EINVAL;
	if (!comm)
		return -EINVAL;
	ret = lkl_cpu_get();
	if (ret < 0)
		return ret;
	task = external_snapshot_task(handle);
	if (!task) {
		lkl_cpu_put();
		return -ESRCH;
	}
	__get_task_comm(comm, TASK_COMM_LEN, task);
	external_snapshot_task_put(task);
#else
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	if (!comm)
		return -EINVAL;
	ret = lkl_cpu_get();
	if (ret < 0)
		return ret;
	__get_task_comm(comm, TASK_COMM_LEN, handle->task);
#endif
	lkl_cpu_put();
	return 0;
}

/*
 * Mark a task as a kernel thread (PF_KTHREAD) for the rest of its life.  The core's process launcher is a child of PID 1 that
 * only ever runs clone on behalf of SPAWN; to userspace it must look like what it is, not like a process to manage: systemd
 * (shutdown killall, `is_kernel_thread()` = stat flags & PF_KTHREAD) never signals or waits for kernel threads, whereas a
 * fake user task that cannot run would hold PID 1's shutdown for the full SIGTERM and SIGKILL timeouts.  Its children are
 * ordinary user tasks (copy_process clears PF_KTHREAD).
 */
int lkl_external_task_set_kthread(struct lkl_external_task *handle)
{
#ifdef CONFIG_LKL_SMP
	struct task_struct *task;
	int ret;

	if (!handle)
		return -EINVAL;
	ret = lkl_cpu_get();
	if (ret < 0)
		return ret;
	task = external_snapshot_task(handle);
	if (!task) {
		lkl_cpu_put();
		return -ESRCH;
	}
	/* This operation is on the launcher itself, before its first exec. */
	WRITE_ONCE(task->flags, READ_ONCE(task->flags) | PF_KTHREAD);
	external_snapshot_task_put(task);
	lkl_task_stack_put(lkl_external_task_take_stack(handle));	/* it never runs user code */
#else
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = lkl_cpu_get();
	if (ret < 0)
		return ret;
	handle->task->flags |= PF_KTHREAD;
	lkl_task_stack_put(lkl_external_task_take_stack(handle));
#endif
	lkl_cpu_put();
	return 0;
}

/* Credentials and sharing identities of a task, for the core's SNAPSHOT (plan: LKL_SNAP_TASKS). */
struct lkl_external_task_ids {
	u32 uid, euid, gid, egid;
	u64 mm_id;
	u64 files_id, fs_id;
	u64 root_sb_id;
	u64 utime_ns, stime_ns;		/* task->utime / task->stime (ns): user time is charged from the native thread's statclock ticks */
};

#ifdef CONFIG_LKL_SMP
static int external_task_get_ids(struct lkl_external_task *handle, u64 generation,
				 struct lkl_external_task_ids *ids)
{
	struct task_struct *task;
	const struct cred *cred;
	struct fs_struct *fs;
	int ret;

	if (!handle || !ids)
		return -EINVAL;
	ret = lkl_cpu_get();
	if (ret < 0)
		return ret;
	task = external_snapshot_task_gen(handle, generation);
	if (!task) {
		lkl_cpu_put();
		return -ESRCH;
	}
	memset(ids, 0, sizeof(*ids));
	rcu_read_lock();
	cred = __task_cred(task);
	ids->uid = from_kuid(&init_user_ns, cred->uid);
	ids->euid = from_kuid(&init_user_ns, cred->euid);
	ids->gid = from_kgid(&init_user_ns, cred->gid);
	ids->egid = from_kgid(&init_user_ns, cred->egid);
	rcu_read_unlock();
	ids->utime_ns = READ_ONCE(task->utime);
	ids->stime_ns = READ_ONCE(task->stime);
	task_lock(task);
	if (task->mm)
		ids->mm_id = lkl_ext_user_mm_identity_cpu_held(task->mm);
	ids->files_id = (u64)(unsigned long)task->files;
	fs = task->fs;
	if (fs) {
		ids->fs_id = (u64)(unsigned long)fs;
		spin_lock(&fs->lock);
		if (fs->root.dentry)
			ids->root_sb_id = (u64)(unsigned long)fs->root.dentry->d_sb;
		spin_unlock(&fs->lock);
	}
	task_unlock(task);
	external_snapshot_task_put(task);
	lkl_cpu_put();
	return 0;
}

int lkl_external_task_get_ids(struct lkl_external_task *handle,
			      struct lkl_external_task_ids *ids)
{
	return external_task_get_ids(handle, 0, ids);
}

int lkl_external_task_get_ids_checked(struct lkl_external_task *handle, u64 generation,
				      struct lkl_external_task_ids *ids)
{
	return generation ? external_task_get_ids(handle, generation, ids) : -ESRCH;
}
#else
int lkl_external_task_get_ids(struct lkl_external_task *handle,
			      struct lkl_external_task_ids *ids)
{
	struct task_struct *task;
	const struct cred *cred;
	struct fs_struct *fs;
	struct path root = {};
	int ret;

	if (!handle || !ids)
		return -EINVAL;
	ret = lkl_cpu_get();
	if (ret < 0)
		return ret;
	if (!handle_registered_cpu_held(handle) || validate_handle(handle)) {	/* released since the caller looked (see handle_registered_cpu_held) */
		lkl_cpu_put();
		return -ESRCH;
	}
	task = handle->task;
	memset(ids, 0, sizeof(*ids));
	rcu_read_lock();
	cred = __task_cred(task);
	ids->uid = from_kuid(&init_user_ns, cred->uid);
	ids->euid = from_kuid(&init_user_ns, cred->euid);
	ids->gid = from_kgid(&init_user_ns, cred->gid);
	ids->egid = from_kgid(&init_user_ns, cred->egid);
	rcu_read_unlock();
	if (task->mm)
		ids->mm_id = lkl_ext_user_mm_identity_cpu_held(task->mm);
	ids->files_id = (u64)(unsigned long)READ_ONCE(task->files);
	ids->utime_ns = READ_ONCE(task->utime);
	ids->stime_ns = READ_ONCE(task->stime);
	task_lock(task);
	fs = task->fs;
	if (fs) {
		ids->fs_id = (u64)(unsigned long)fs;
		spin_lock(&fs->lock);
		root = fs->root;
		path_get(&root);
		spin_unlock(&fs->lock);
	}
	task_unlock(task);
	if (root.dentry) {
		ids->root_sb_id = (u64)(unsigned long)root.dentry->d_sb;
		path_put(&root);
	}
	lkl_cpu_put();
	return 0;
}
#endif

/*
 * Orphans: the FreeBSD thread bound to a Linux task died (kill -9 from FreeBSD while the task was at the user boundary).
 * The Linux task's kernel stack is clean (the task is idle in user mode), only its host owner is gone.  The core's lkl-orphan
 * kthread adopts it: bind the task to the calling thread regardless of the dead owner, queue SIGKILL, run exit-to-user work
 * until Linux reports EXIT.  The caller guarantees that the owner thread no longer exists.
 */
int lkl_external_task_adopt_orphan(struct lkl_external_task *handle)
{
#ifdef CONFIG_LKL_SMP
	int ret;

	if (!handle)
		return -EINVAL;
	ret = lkl_cpu_get();
	if (ret < 0)
		return ret;
	/* The bind checks the orphan's mm after reserving the handle. */
	ret = external_task_bind_cpu_held(handle, NULL, true);
#else
	int ret = validate_handle(handle);

	if (ret)
		return ret;
	ret = lkl_cpu_get();
	if (ret < 0)
		return ret;
	/* handle->ext_user is only set for forked handles; an exec'd task is an ext_user task through its mm context. */
	if (!handle->ext_user &&
	    !(handle->task->mm && handle->task->mm->context.ext_user)) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	/* The previous owner is a dead host thread: nobody can unbind for it. */
	if (handle->owner && handle->owner != lkl_ops->thread_self())
		handle->owner = 0;
	ret = external_task_bind_cpu_held(handle, NULL);
out:
#endif
	lkl_cpu_put();
	return ret;
}

/* Live Linux user tasks: every non-kernel-thread task in the tasklist (zombies count until released). */
u32 lkl_external_count_user_tasks(void)
{
	struct task_struct *g, *t;
	u32 n = 0;

#ifdef CONFIG_LKL_SMP
	/* The census walks the tasklist under RCU; no sleepable task context
	 * or scheduler pass is needed while it holds a token. */
	if (lkl_cpu_get_borrowed() < 0)
#else
	if (lkl_cpu_get() < 0)
#endif
		return 0;
	rcu_read_lock();
	for_each_process_thread(g, t) {
#ifdef CONFIG_LKL_SMP
		if (!(READ_ONCE(t->flags) & (PF_KTHREAD | PF_IDLE)))
#else
		if (!(t->flags & (PF_KTHREAD | PF_IDLE)))
#endif
			n++;
	}
	rcu_read_unlock();
	lkl_cpu_put();
	return n;
}

