/*
 * external_tasks.c: external files and console.
 * Part of external_tasks.c, #included by it in place (one translation unit);
 * not compiled on its own.
 */

static int external_file_enter_common(bool completing_mapping, bool *cpu_acquired)
{
	struct lkl_task_binding *binding = current_binding();
	struct task_struct *task;
	bool borrowed = cpu_acquired && binding && binding->tid_copy;
	int error = 0;
	int ret;

	if (cpu_acquired)
		*cpu_acquired = !borrowed;
	if (!borrowed) {
#ifdef CONFIG_LKL_SMP
		ret = lkl_external_syscall_cpu_get();
#else
		ret = lkl_cpu_get();
#endif
		if (ret < 0)
			return ret;
	}
	task = completing_mapping && binding ? binding->task :
		lkl_external_syscall_task(false, &error);
	if (!task) {
		if (!borrowed)
			lkl_cpu_put();
		return error;
	}
	binding = current_binding();
#ifdef CONFIG_LKL_SMP
	if (READ_ONCE(external_mode) &&
#else
	if (external_mode &&
#endif
	    (!binding || !binding->external ||
	     (binding->external->state != LKL_EXT_LIVE &&
	      binding->external->state != LKL_EXT_INIT &&
	      !(borrowed && binding->external->state == LKL_EXT_EXITING)))) {
		if (!borrowed)
			lkl_cpu_put();
		return -EPERM;
	}
	if (!borrowed)
		switch_to_host_task(task);
	return 0;
}

static int external_file_enter(void)
{
	return external_file_enter_common(false, NULL);
}

static void external_file_leave(void)
{
	lkl_cpu_put();
}

#ifdef CONFIG_LKL_SMP
#define external_file_index_lock() xa_lock(&external_file_refs)
#define external_file_index_unlock() xa_unlock(&external_file_refs)
#endif

static struct lkl_external_file_ref *find_external_file(u64 id)
{
	if (!id || id > U32_MAX)
		return NULL;
	return xa_load(&external_file_refs, (unsigned long)id);
}

#ifdef CONFIG_LKL_SMP
static struct lkl_external_file_ref *external_file_get_ref(u64 id)
{
	struct lkl_external_file_ref *ref;

	external_file_index_lock();
	ref = find_external_file(id);
	if (ref)
		refcount_inc(&ref->users);
	external_file_index_unlock();
	return ref;
}
#endif

static int external_file_info(struct file *file,
			      struct lkl_external_file_info *info)
{
	struct kstat stat;
	int ret;

	if (d_can_lookup(file->f_path.dentry)) {
		memset(info, 0, sizeof(*info));
		return 0;
	}
	if (file->f_mode & FMODE_PATH)
		return -EBADF;
	if ((file->f_mode & (FMODE_READ | FMODE_CAN_READ)) !=
	    (FMODE_READ | FMODE_CAN_READ))
		return -EACCES;
	if (!S_ISREG(file_inode(file)->i_mode))
		return -ENODEV;
	ret = vfs_getattr(&file->f_path, &stat,
			  STATX_TYPE | STATX_SIZE | STATX_INO, 0);
	if (ret)
		return ret;
	if (!S_ISREG(stat.mode))
		return -ENODEV;
	if (stat.size < 0)
		return -EOVERFLOW;
	memset(info, 0, sizeof(*info));
	info->size = stat.size;
	info->device = stat.dev;
	info->inode = stat.ino;
	/*
	 * Querying i_version marks it observed before any private snapshot is
	 * copied. A later data or metadata mutation therefore advances the
	 * generation before another source can reuse this identity.
	 */
	info->content_generation =
		((u64)file_inode(file)->i_generation << 32) ^
		inode_query_iversion(file_inode(file));
	info->maximum_permissions =
		LKL_EXTERNAL_FILE_PERMISSION_READ |
		LKL_EXTERNAL_FILE_PERMISSION_WRITE;
	/*
	 * The qualified profile has CONFIG_SECURITY=n. Private copied mappings
	 * may be made executable unless the retained file's mount is noexec.
	 * This is deliberately not a claim of general LSM or VMA coherence.
	 */
	if (!path_noexec(&file->f_path))
		info->maximum_permissions |= LKL_EXTERNAL_FILE_PERMISSION_EXECUTE;
	return 0;
}

static int install_external_file(struct file *file, bool executable,
				 struct lkl_external_file_info *info, u64 *id)
{
	struct lkl_external_file_info metadata;
	struct lkl_external_file_ref *reference;
	u32 allocated;
	int ret;

	ret = external_file_info(file, &metadata);
	if (ret)
		return ret;
	reference = kzalloc(sizeof(*reference), GFP_KERNEL);
	if (!reference)
		return -ENOMEM;
	reference->references = 1;
#ifdef CONFIG_LKL_SMP
	refcount_set(&reference->users, 1);
#endif
	reference->file = file;
	reference->executable = executable;
	ret = xa_alloc_cyclic(&external_file_refs, &allocated, reference,
			     XA_LIMIT(1, U32_MAX), &external_file_next_id,
			     GFP_KERNEL);
	if (ret < 0) {
		kfree(reference);
		return ret;
	}
	*info = metadata;
	*id = allocated;
	return 0;
}

static void external_file_put(struct file *file)
{
	fput(file);
	/*
	 * Unlike lkl_syscall(), these direct entry points do not pass through
	 * run_syscall().  External tasks retain PF_KTHREAD, so a final fput()
	 * uses the delayed-fput list rather than task work.  Drain both paths
	 * before a caller unmounts or halts.
	 */
	task_work_run();
	flush_delayed_fput();
}

#ifdef CONFIG_LKL_SMP
static void external_file_destroy_ref(struct lkl_external_file_ref *ref)
{
	struct file *file = ref->file;

	if (ref->executable)
		allow_write_access(file);
	kfree(ref);
	external_file_put(file);
}

static void external_file_put_ref(struct lkl_external_file_ref *ref)
{
	if (ref && refcount_dec_and_test(&ref->users))
		external_file_destroy_ref(ref);
}
#endif

/*
 * A blocking read of a console file (stdin ring) sleeps here instead of returning EAGAIN.  The core raises the console irq
 * when input (or a hangup) arrives (arch/lkl/kernel/console.c lkl_tty_interrupt -> lkl_external_console_input_wake()).
 */
static DECLARE_WAIT_QUEUE_HEAD(external_console_wq);
static atomic_t external_console_gen = ATOMIC_INIT(0);

void lkl_external_console_input_wake(void)
{
	atomic_inc(&external_console_gen);
	wake_up_all(&external_console_wq);
}

static ssize_t external_console_read_iter(struct kiocb *iocb,
					  struct iov_iter *to)
{
	struct lkl_external_console *console = iocb->ki_filp->private_data;
	char buffer[LKL_EXTERNAL_CONSOLE_TRANSFER];
	size_t total = 0;
	long error = 0;

	while (iov_iter_count(to)) {
		unsigned long length = min_t(size_t, iov_iter_count(to),
						 sizeof(buffer));
		int seen = atomic_read(&external_console_gen);
		long result = console->ops.read(console->cookie, buffer, length);
		size_t copied;

		if (result == -EAGAIN && !total &&
		    !(iocb->ki_filp->f_flags & O_NONBLOCK) && !(iocb->ki_flags & IOCB_NOWAIT)) {
			int wait = wait_event_interruptible(external_console_wq,
				atomic_read(&external_console_gen) != seen);

			if (wait) {
				error = wait;
				break;
			}
			continue;
		}
		if (result < 0) {
			error = result;
			break;
		}
		if ((unsigned long)result > length) {
			error = -EIO;
			break;
		}
		if (!result)
			break;
		copied = copy_to_iter(buffer, (size_t)result, to);
		total += copied;
		if (copied != (size_t)result) {
			error = -EFAULT;
			break;
		}
		if ((unsigned long)result < length)
			break;
	}
	iocb->ki_pos += total;
	return total ? total : error;
}

static ssize_t external_console_write_iter(struct kiocb *iocb,
					   struct iov_iter *from)
{
	struct lkl_external_console *console = iocb->ki_filp->private_data;
	char buffer[LKL_EXTERNAL_CONSOLE_TRANSFER];
	size_t total = 0;
	long error = 0;

	while (iov_iter_count(from)) {
		unsigned long length = min_t(size_t, iov_iter_count(from),
						 sizeof(buffer));
		size_t copied = copy_from_iter(buffer, length, from);
		long result;

		if (!copied) {
			error = -EFAULT;
			break;
		}
		result = console->ops.write(console->cookie, buffer, copied);
		if (result < 0) {
			error = result;
			break;
		}
		if ((unsigned long)result > copied) {
			error = -EIO;
			break;
		}
		total += (size_t)result;
		if ((size_t)result != copied || copied != length)
			break;
	}
	iocb->ki_pos += total;
	return total ? total : error;
}

static int external_console_release(struct inode *inode, struct file *file)
{
	kfree(file->private_data);
	return 0;
}

static const struct file_operations external_console_fops = {
	.read_iter = external_console_read_iter,
	.write_iter = external_console_write_iter,
	.release = external_console_release,
};

/*
 * Consume file and install it at fd. get_unused_fd_flags() covers the normal
 * low-descriptor case; f_dupfd() reserves exactly fd when lower holes exist.
 */
static int external_console_install_file(unsigned int fd, struct file *file)
{
	int reserved, installed;

	reserved = get_unused_fd_flags(0);
	if (reserved < 0) {
		external_file_put(file);
		return reserved;
	}
	if (reserved == fd) {
		fd_install(fd, file);
		return 0;
	}
	put_unused_fd(reserved);
	if (reserved > fd) {
		external_file_put(file);
		return -EBUSY;
	}

	installed = f_dupfd(fd, file, 0);
	if (installed < 0) {
		external_file_put(file);
		return installed;
	}
	if (installed != fd) {
		close_fd(installed);
		external_file_put(file);
		return -EBUSY;
	}
	external_file_put(file);
	return 0;
}

int lkl_external_console_install(unsigned int fd,
				 const struct lkl_external_console_ops *ops,
				 u64 cookie, int flags)
{
	struct lkl_external_console *console;
	struct file *occupied, *file;
	int access = flags & O_ACCMODE;
	int ret;

	if (!ops || flags & ~O_ACCMODE || access == O_ACCMODE ||
	    (access != O_WRONLY && !ops->read) ||
	    (access != O_RDONLY && !ops->write))
		return -EINVAL;
	ret = external_file_enter();
	if (ret)
		return ret;

	occupied = fget_raw(fd);
	if (occupied) {
		external_file_put(occupied);
		ret = -EBUSY;
		goto out;
	}
	console = kzalloc(sizeof(*console), GFP_KERNEL);
	if (!console) {
		ret = -ENOMEM;
		goto out;
	}
	console->ops = *ops;
	console->cookie = cookie;
	file = anon_inode_getfile("[lkl-external-console]",
				  &external_console_fops, console, flags);
	if (IS_ERR(file)) {
		ret = PTR_ERR(file);
		kfree(console);
		goto out;
	}
	ret = external_console_install_file(fd, file);
out:
	external_file_leave();
	return ret;
}

int lkl_external_file_pin(int fd, u64 *id,
			  struct lkl_external_file_info *info)
{
	struct file *file;
	int ret;

	if (fd < 0 || !id || !info)
		return -EINVAL;
	ret = external_file_enter();
	if (ret)
		return ret;
	file = fget_raw(fd);
	if (!file) {
		ret = -EBADF;
		goto out;
	}
	ret = install_external_file(file, false, info, id);
	if (ret)
		external_file_put(file);
out:
	external_file_leave();
	return ret;
}

int lkl_external_file_open(const char *path, u32 flags, u64 *id,
			   struct lkl_external_file_info *info)
{
	struct file *file;
	int ret;

	if (!path || !id || !info ||
	    flags & ~LKL_EXTERNAL_FILE_OPEN_EXECUTABLE)
		return -EINVAL;
	ret = external_file_enter();
	if (ret)
		return ret;
	file = flags & LKL_EXTERNAL_FILE_OPEN_EXECUTABLE ?
		open_exec(path) : filp_open(path, O_RDONLY | O_LARGEFILE, 0);
	if (IS_ERR(file)) {
		ret = PTR_ERR(file);
		goto out;
	}
	/* open_exec() already denied writes (do_open_execat, upstream 3b832035387f); the reference keeps that one denial and
	 * external_file_release_locked() drops it.  A second deny_write_access() here leaked i_writecount: ETXTBSY for ever. */
	ret = install_external_file(file,
				    flags & LKL_EXTERNAL_FILE_OPEN_EXECUTABLE,
				    info, id);
	if (ret) {
		if (flags & LKL_EXTERNAL_FILE_OPEN_EXECUTABLE)
			allow_write_access(file);
		external_file_put(file);
	}
out:
	external_file_leave();
	return ret;
}

int lkl_external_file_retain(u64 id)
{
	struct lkl_external_file_ref *reference;
	int ret;

	ret = external_file_enter();
	if (ret)
		return ret;
#ifdef CONFIG_LKL_SMP
	external_file_index_lock();
#endif
	reference = find_external_file(id);
	if (!reference)
		ret = -EBADF;
	else if (reference->references == (unsigned int)-1)
		ret = -EOVERFLOW;
	else {
		reference->references++;
		ret = 0;
	}
#ifdef CONFIG_LKL_SMP
	external_file_index_unlock();
#endif
	external_file_leave();
	return ret;
}

s64 lkl_external_file_pread(u64 id, u64 offset, void *buffer, size_t count)
{
	struct lkl_external_file_ref *reference;
	loff_t position;
	s64 ret;

	if ((!buffer && count) || offset > S64_MAX || count > S64_MAX ||
	    offset > S64_MAX - count)
		return -EINVAL;
	ret = external_file_enter();
	if (ret)
		return ret;
#ifdef CONFIG_LKL_SMP
	reference = external_file_get_ref(id);
#else
	reference = find_external_file(id);
#endif
	if (!reference) {
		ret = -EBADF;
		goto out;
	}
	position = offset;
	ret = kernel_read(reference->file, buffer, count, &position);
#ifdef CONFIG_LKL_SMP
	external_file_put_ref(reference);
#endif
out:
	external_file_leave();
	return ret;
}

/*
 * Mediated workers transfer through supervisor-owned bounce storage.  Direct
 * I/O must therefore use a kernel iterator: passing that storage through the
 * syscall entry path asks get_user_pages() to pin it in the bound guest mm.
 */
static s64 external_file_kernel_read(struct file *file, void *buffer,
				     size_t count, loff_t *position)
{
	unsigned long page;
	s64 ret;

	if (count > PAGE_SIZE)
		return -EINVAL;
	if (!count)
		return kernel_read(file, buffer, 0, position);
	page = __get_free_page(GFP_KERNEL);
	if (!page)
		return -ENOMEM;
	ret = kernel_read(file, (void *)page, count, position);
	if (ret > 0)
		memcpy(buffer, (void *)page, ret);
	free_page(page);
	return ret;
}

s64 lkl_external_file_read(int fd, void *buffer, size_t count)
{
	struct fd descriptor;
	struct file *file;
	loff_t position;
	s64 ret;

	if (fd < 0 || (!buffer && count) || count > S64_MAX)
		return -EINVAL;
	ret = external_file_enter();
	if (ret)
		return ret;
	descriptor = fdget_pos(fd);
	file = fd_file(descriptor);
	if (!file) {
		ret = -EBADF;
		goto out;
	}
	position = file->f_pos;
	ret = external_file_kernel_read(file, buffer, count, &position);
	if (ret >= 0)
		file->f_pos = position;
	fdput_pos(descriptor);
out:
	external_file_leave();
	return ret;
}

s64 lkl_external_file_pread_fd(int fd, u64 offset, void *buffer, size_t count)
{
	struct file *file;
	loff_t position;
	s64 ret;

	if (fd < 0 || (!buffer && count) || offset > S64_MAX ||
	    count > S64_MAX || offset > S64_MAX - count)
		return -EINVAL;
	ret = external_file_enter();
	if (ret)
		return ret;
	file = fget_raw(fd);
	if (!file) {
		ret = -EBADF;
		goto out;
	}
	position = offset;
	ret = external_file_kernel_read(file, buffer, count, &position);
	external_file_put(file);
out:
	external_file_leave();
	return ret;
}

static int external_file_release_locked(u64 id)
{
	struct lkl_external_file_ref *reference;
#ifdef CONFIG_LKL_SMP
	int ret;

	external_file_index_lock();
	reference = find_external_file(id);
	if (!reference) {
		ret = -EBADF;
		goto unlock;
	}
	if (--reference->references == 0) {
		__xa_erase(&external_file_refs, (unsigned long)id);
		external_file_index_unlock();
		external_file_put_ref(reference);
		return 0;
	}
	ret = 0;
unlock:
	external_file_index_unlock();
#else
	struct file *file = NULL;
	int ret;

	reference = find_external_file(id);
	if (!reference) {
		ret = -EBADF;
		goto out;
	}
	if (--reference->references == 0) {
		xa_erase(&external_file_refs, (unsigned long)id);
		file = reference->file;
		if (reference->executable)
			allow_write_access(file);
		kfree(reference);
	}
	ret = 0;
	if (file)
		external_file_put(file);
out:
#endif
	return ret;
}

int lkl_external_file_release(u64 id)
{
	int ret = external_file_enter();

	if (ret)
		return ret;
	ret = external_file_release_locked(id);
	external_file_leave();
	return ret;
}

#ifdef CONFIG_LKL_SMP
struct task_struct *lkl_host_bound_task(void)
{
	struct lkl_task_binding *binding = current_binding();
	struct task_struct *task = binding ? binding->task : NULL;

	return task && !READ_ONCE(task->exit_state) ? task : NULL;
}

/*
 * What an exited endpoint's host thread still does to its handle (the EXIT
 * lifecycle record, notifier and binding teardown) is private to the owner
 * or under the registry lock, and never sleeps: no task context is needed.
 */
bool lkl_host_exit_tail(void)
{
	struct lkl_task_binding *binding = current_binding();

	if (!binding || !binding->external || !binding->task ||
	    !READ_ONCE(binding->task->exit_state))
		return false;
	/* lkl_cpu_get() asks once per outer acquisition, which then borrows. */
	__atomic_fetch_add(&control_exit_tails, 1, __ATOMIC_RELAXED);
	return true;
}

bool lkl_host_is_control_task(const struct task_struct *task)
{
	return task && task == READ_ONCE(control_host);
}

bool lkl_host_control_owned(void)
{
	lkl_thread_t owner = READ_ONCE(control_host_owner);

	return owner && owner == lkl_ops->thread_self();
}

int lkl_host_control_lock(bool nowait, unsigned long site,
			  struct task_struct **task)
{
	u64 start = 0;
	unsigned int i;

	*task = NULL;
	if (!smp_load_acquire(&external_mode) || lkl_host_bound_task() ||
	    lkl_host_control_owned())
		return 0;

	if (!lkl_smp_ops.mutex_trylock(control_host_lock)) {
		if (nowait)
			return -EBUSY;
		start = lkl_cpu_acct_tsc();
		lkl_ops->mutex_lock(control_host_lock);
	}
	WRITE_ONCE(control_host_owner, lkl_ops->thread_self());
	/* Assign the site while this reservation owns the mutex. The final
	 * slot folds rare callers once all named sites have been used. */
	for (i = 0; i < LKL_CONTROL_ACCT_MAX_SITES - 1; i++)
		if (control_acct.site[i].pc == site ||
		    !control_acct.site[i].pc)
			break;
	if (i < LKL_CONTROL_ACCT_MAX_SITES - 1)
		control_acct.site[i].pc = site;
	control_acct.hold_slot = i;
	control_acct.hold_start_tsc = lkl_cpu_acct_tsc();
	control_acct.body_start_tsc = 0;
	control_acct.locks++;
	if (start) {
		u64 waited = control_acct.hold_start_tsc - start;

		control_acct.contended++;
		control_acct.wait_tsc += waited;
		if (waited > control_acct.wait_max_tsc)
			control_acct.wait_max_tsc = waited;
		control_acct.site[i].waits++;
		control_acct.site[i].wait_tsc += waited;
		if (waited > control_acct.site[i].wait_max_tsc)
			control_acct.site[i].wait_max_tsc = waited;
	}
	*task = READ_ONCE(control_host);
	return 0;
}

void lkl_host_control_acct_enter(void)
{
	u64 now = lkl_cpu_acct_tsc();
	u64 acquire = now - control_acct.hold_start_tsc;
	unsigned int i = control_acct.hold_slot;

	control_acct.body_start_tsc = now;
	control_acct.site[i].acquire_tsc += acquire;
	if (acquire > control_acct.site[i].acquire_max_tsc)
		control_acct.site[i].acquire_max_tsc = acquire;
}

void lkl_host_control_unlock(void)
{
	u64 held = lkl_cpu_acct_tsc() - control_acct.hold_start_tsc;
	unsigned int i = control_acct.hold_slot;

	control_acct.site[i].holds++;
	control_acct.site[i].tsc += held;
	if (held > control_acct.site[i].max_tsc)
		control_acct.site[i].max_tsc = held;
	if (control_acct.body_start_tsc) {
		u64 body = held - (control_acct.body_start_tsc -
				   control_acct.hold_start_tsc);

		if (body > control_acct.site[i].body_max_tsc)
			control_acct.site[i].body_max_tsc = body;
	}
	WRITE_ONCE(control_host_owner, 0);
	lkl_ops->mutex_unlock(control_host_lock);
}

/*
 * totals: reservations, contended ones, their wait cycles and longest wait,
 * exit tails that borrowed instead. sites[i]: acquirer pc (0 in the overflow
 * slot), holds, held cycles, longest hold, waits, wait cycles, longest wait,
 * token/task acquisition cycles, longest acquisition, longest body.
 */
unsigned int lkl_host_control_acct_snapshot(u64 totals[5],
					    u64 (*sites)[LKL_CONTROL_ACCT_SITE_COLS],
					    unsigned int max)
{
	unsigned int i;

	totals[0] = READ_ONCE(control_acct.locks);
	totals[1] = READ_ONCE(control_acct.contended);
	totals[2] = READ_ONCE(control_acct.wait_tsc);
	totals[3] = READ_ONCE(control_acct.wait_max_tsc);
	totals[4] = __atomic_load_n(&control_exit_tails, __ATOMIC_RELAXED);
	if (max > LKL_CONTROL_ACCT_MAX_SITES)
		max = LKL_CONTROL_ACCT_MAX_SITES;
	for (i = 0; i < max; i++) {
		sites[i][0] = READ_ONCE(control_acct.site[i].pc);
		sites[i][1] = READ_ONCE(control_acct.site[i].holds);
		sites[i][2] = READ_ONCE(control_acct.site[i].tsc);
		sites[i][3] = READ_ONCE(control_acct.site[i].max_tsc);
		sites[i][4] = READ_ONCE(control_acct.site[i].waits);
		sites[i][5] = READ_ONCE(control_acct.site[i].wait_tsc);
		sites[i][6] = READ_ONCE(control_acct.site[i].wait_max_tsc);
		sites[i][7] = READ_ONCE(control_acct.site[i].acquire_tsc);
		sites[i][8] = READ_ONCE(control_acct.site[i].acquire_max_tsc);
		sites[i][9] = READ_ONCE(control_acct.site[i].body_max_tsc);
	}
	return max;
}

int lkl_host_control_begin(void)
{
	struct task_struct *task = lkl_host_bound_task();
	int ret;

	if (!task && !smp_load_acquire(&external_mode))
		return -ENODEV;
	/* Callers may sleep in Linux, also on an exited endpoint's thread. */
	ret = external_cpu_got(lkl_cpu_get_task(
		(unsigned long)__builtin_return_address(0)));

	if (ret < 0)
		return ret;
	/* A nested get does not perform the outer entry's private bind. */
	if (task && current != task)
		switch_to_host_task(task);
	return 0;
}

void lkl_host_control_end(void)
{
	/* Outermost put releases the automatic control reservation, if any. */
	lkl_cpu_put();
}
#endif

/*
 * Release from the native management thread (the halt host, which has no external task binding): the owner's pre-halt hook has to
 * drop the service's pin on the original root before PID 1's PREPARE_HALT, which refuses while any external file reference is held.
 */
int lkl_external_file_release_halt(u64 id)
{
#ifdef CONFIG_LKL_SMP
	int ret;

	ret = lkl_cpu_get();
#else
	int ret = lkl_cpu_get();

#endif
	if (ret < 0)
		return ret;
	if (!current_binding() || current_binding()->task != halt_host) {
		lkl_cpu_put();
		return -EPERM;
	}
	switch_to_host_task(halt_host);
	ret = external_file_release_locked(id);
	lkl_cpu_put();
	return ret;
}

int lkl_external_file_chdir(u64 id)
{
	struct lkl_external_file_ref *reference;
	struct file *file;
	int ret;

	ret = external_file_enter();
	if (ret)
		return ret;
#ifdef CONFIG_LKL_SMP
	reference = external_file_get_ref(id);
#else
	reference = find_external_file(id);
#endif
	if (!reference) {
		ret = -EBADF;
		goto out;
	}
	file = reference->file;
	if (!d_can_lookup(file->f_path.dentry)) {
		ret = -ENOTDIR;
		goto out;
	}
	ret = file_permission(file, MAY_EXEC | MAY_CHDIR);
	if (!ret)
		set_fs_pwd(current->fs, &file->f_path);
out:
#ifdef CONFIG_LKL_SMP
	external_file_put_ref(reference);
#endif
	external_file_leave();
	return ret;
}
